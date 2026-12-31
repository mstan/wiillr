/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "wiillr/gx.h"
#include "gcnllr/native_display.h"
#include "debug/cost_ring.h"
#include "wiillr/pointer.h"
#include "wiillr/remote_input.h"
#include "wiillr/fs.h"
#include "wiillr/host_session.h"
#include "wiillr/gx_output.h"
#include "wiillr/keyboard.h"
#if WIILLR_VISUAL_REMIX
#include "wiillr/remix.h"
#endif
#include "memory/reservation.h"
#include "cpu/native_code.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif
/* Optional product hooks own game-specific render and input integration. */
#include "gcnllr/native_output.h"
static void* wii_gx_extension(WiiGx* g,const char* name){
    if(!g->library)return NULL;
#ifdef _WIN32
    return (void*)GetProcAddress((HMODULE)g->library,name);
#else
    return dlsym(g->library,name);
#endif
}
bool wii_gx_output_totals(WiiGx* g,u64* frame,u64* staging,u64* layers) {
    const GcWiiNativeOutputTotals read=(GcWiiNativeOutputTotals)wii_gx_extension(g,"gc_wii_native_output_totals");
    if(!read)return false;
    read(frame,staging,layers);
    return true;
}
#ifdef WIILLR_GX_POLICY
#include WIILLR_GX_POLICY
#else
static void product_gx_bind(WiiGx* g){(void)g;}
static const char* product_gx_caption(const WiiGx* g){(void)g;return "Wii";}
static bool product_gx_sideways(const WiiGx* g){(void)g;return false;}
static bool product_gx_widescreen(const WiiGx* g){(void)g;return false;}
static bool product_gx_typing(const WiiGx* g){(void)g;return false;}
static bool product_gx_start(WiiGx* g){(void)g;return true;}
static bool product_gx_output(WiiGx* g,const GcWiiNativeOutputApi* p){(void)g;(void)p;return true;}
static void product_gx_stop(void){}
#endif
/* One native graphics owner exists per process. Keep optional indexed input
 * and its per-Remote state private; the public WiiGx ABI remains unchanged. */
static struct {
    WiiGx* owner;
    CPUState* cpu;
    WiiGxPlayerInput poll;
    WiiGxMotionInput motion;
    float (*scale)(const CPUState*);
    float current_scale;
    void (*release)(void);
    void* user;
    WiiBluetoothInput input[3];
    bool sent[3],active;
} players;
static bool release_players(WiiGx*,bool);
static const WiiGx* poll_owner;
static GcWiiNativePollFn live_poll;
static u64 live_polls;
u64 wii_gx_live_polls(const WiiGx* g){return g==poll_owner?live_polls:0;}
/* A Wii disc can use the console's anamorphic mode without a game renderer.
 * Map the pointer through the same aspect as the displayed VI image. */
#ifdef GC_WII_NATIVE_INTERPOLATION_ABI
static const WiiGx* interpolation_owner;
static const GcWiiNativeInterpolationApi* interpolation;
bool wii_gx_set_interpolation(WiiGx* g,u32 hz) {
    const GcWiiNativeInterpolationGetApi get=(GcWiiNativeInterpolationGetApi)
        wii_gx_extension(g,"gc_wii_native_interpolation_get_api");
    const GcWiiNativeInterpolationApi* api=get?get(GC_WII_NATIVE_INTERPOLATION_ABI):NULL;
    if(!api)return hz==0;
    if(!api->set_target(hz))return false;
    interpolation_owner=g;interpolation=api;
    return true;
}
void wii_gx_interpolation_stats(const WiiGx* g,GcWiiNativeInterpolationStats* stats) {
    memset(stats,0,sizeof *stats);
    if(interpolation && g==interpolation_owner)interpolation->stats(stats);
}
#endif
static const WiiGx* wide_console;
static const WiiGx* calibrated_console;
static unsigned camera_width,camera_height,camera_center_y;
static bool camera_absolute;
static struct {
    const WiiGx* owner;
    unsigned width,height;
    float x,y;
    bool pending;
    size_t layout;
} fit_view;
#if defined(WIILLR_CENTERED_LAYOUTS) && WIILLR_GX_NATIVE
// A title can identify a centered interface by a live name in MEM1.
// A null name keeps the entire 2D layer in one pointer coordinate system.
static bool apply_layout(WiiGx* gx) {
    static const struct {
        u32 address;const char* name;u32 border_vertices;float border_span;
        GcWiiHudPane panes[16];
    } layouts[]={
#include WIILLR_CENTERED_LAYOUTS
    };
    if(gx!=fit_view.owner || !gx->cpu || !gx->cpu->ram)return true;
    size_t selected=0;
    for(size_t i=0;i<sizeof layouts/sizeof *layouts;i++) {
        const u32 at=layouts[i].address-GC_RAM_BASE;
        if(!layouts[i].name) {
            // A non-null scene pointer enables the more specific HUD.
            if(layouts[i].address && (at>=gx->cpu->ram_size || gx->cpu->ram_size-at<4 ||
               !read_be32(gx->cpu->ram+at)))continue;
            selected=i+1;
            break;
        }
        const size_t size=strlen(layouts[i].name)+1;
        if(at<gx->cpu->ram_size && size<=gx->cpu->ram_size-at &&
           !memcmp(gx->cpu->ram+at,layouts[i].name,size)) {
            selected=i+1;
            break;
        }
    }
    if(selected==fit_view.layout)return true;
    typedef int (*CenterLayout)(int,u32,float);
    const CenterLayout set=(CenterLayout)wii_gx_extension(gx,"gc_wii_native_gx_center_layout");
    const u32 vertices=selected ? layouts[selected-1].border_vertices : 0;
    const float span=selected ? layouts[selected-1].border_span : 1.f;
    if(!set || !set(selected!=0,vertices,span))return false;
    const GcWiiHudPane* panes=selected ? layouts[selected-1].panes : NULL;
    unsigned count=0;
    while(panes && count<sizeof layouts[0].panes/sizeof *panes && panes[count].width)++count;
    if(count || (fit_view.layout && layouts[fit_view.layout-1].panes[0].width)) {
        const GcWiiNativeHudAnchors bind=(GcWiiNativeHudAnchors)wii_gx_extension(gx,"gc_wii_native_gx_hud_anchors");
        if(!bind || !bind(panes,count))return false;
    }
    fit_view.layout=selected;
    return true;
}
#endif
/* The SDL resize callback can run inside the renderer. Only queue work
 * here, then apply it on the owner's next field boundary. */
void wii_gx_fit_extent(const WiiGx* gx,unsigned width,unsigned height) {
    if(!gx || !width || !height || width>16384 || height>16384)return;
    fit_view.owner=gx;fit_view.width=width;fit_view.height=height;fit_view.pending=true;
}
float wii_gx_visible_width(const WiiGx* gx) {
    return gx==fit_view.owner && fit_view.x>0.f && fit_view.x<1.f?1.f/fit_view.x:1.f;
}
static bool apply_fit(WiiGx* gx) {
    if(gx!=fit_view.owner || !fit_view.pending)return true;
    const GcWiiNativeDisplayGetApi get=(GcWiiNativeDisplayGetApi)wii_gx_extension(gx,"gc_wii_native_display_get_api");
    const GcWiiNativeDisplayApi* display=get?get(GC_WII_NATIVE_DISPLAY_ABI):NULL;
    const GcWiiNativeGxFit fit=(GcWiiNativeGxFit)wii_gx_extension(gx,"gc_wii_native_gx_fit");
    unsigned w=fit_view.width,h=fit_view.height;
    if(w>4*h)w=4*h;
    if(h>4*w)h=4*w;
    const float ratio=(gx==wide_console?16.f/9.f:4.f/3.f)*(float)h/(float)w;
    const float x=ratio<1.f?ratio:1.f,y=ratio>1.f?1.f/ratio:1.f;
    if(!display || !fit || !fit(x,y) || !display->set_aspect(w,h))return false;
    fit_view.x=x;fit_view.y=y;fit_view.pending=false;return true;
}
static uint16_t unframe(uint16_t pixel,float fraction) {
    if(!(fraction>0.f && fraction<1.f))return pixel;
    const float v=((float)pixel-32767.5f)/fraction+32767.5f;
    return (uint16_t)(v<0?0:v>65535?65535:v+0.5f);
}
bool wii_gx_console_view(WiiGx* gx,bool wide,unsigned ir_width,unsigned ir_height,unsigned center_y,bool absolute) {
    if(!gx || !gx->library)return false;
    const GcWiiNativeDisplayGetApi get=(GcWiiNativeDisplayGetApi)wii_gx_extension(gx,"gc_wii_native_display_get_api");
    const GcWiiNativeDisplayApi* display=get?get(GC_WII_NATIVE_DISPLAY_ABI):NULL;
    if(!display || !display->set_aspect(wide?16:4,wide?9:3))return false;
#if defined(WIILLR_FRAME_PROJECTION) && WIILLR_GX_NATIVE
    typedef int (*FrameProjection)(float,float);
    const FrameProjection frame=(FrameProjection)wii_gx_extension(gx,"gc_wii_native_gx_frame_projection");
    if(!frame || !frame(WIILLR_FRAME_PROJECTION))return false;
#endif
    wide_console=wide?gx:NULL;
    calibrated_console=ir_width && ir_height?gx:NULL;
    camera_width=ir_width;camera_height=ir_height;camera_center_y=center_y;
    camera_absolute=absolute;
    return true;
}
WiiPointerCamera wii_gx_mouse_camera(const WiiGx* gx,uint16_t x,uint16_t y) {
    if(gx && gx==fit_view.owner){x=unframe(x,fit_view.x);y=unframe(y,fit_view.y);}
    if(gx && gx==calibrated_console) {
        /* The title reads mirrored, centered IR coordinates. Keep that
         * transform identical for the physical and diagnostic pointer. */
        return (WiiPointerCamera){
            (uint16_t)(512+camera_width/2-((u32)x*camera_width+32767)/65535),
            (uint16_t)(camera_center_y-camera_height/2+((u32)y*camera_height+32767)/65535)};
    }
    const bool widescreen=(gx && wide_console==gx) || product_gx_widescreen(gx);
    return wii_pointer_camera_view(x,y,widescreen);
}
void wii_gx_release_host_pointer(WiiGx* g) {
    if(g && players.owner==g && players.release)players.release();
}
bool wii_gx_set_motion_input(WiiGx* g,WiiGxMotionInput motion,void (*release)(void),float (*scale)(const CPUState*)) {
    if(!g || players.owner!=g)return false;
    players.scale=scale;players.current_scale=1.f;players.motion=motion;players.release=release;return true;
}
bool wii_gx_set_player_input(WiiGx* g,WiiGxPlayerInput poll,void* user) {
    if(!g || (players.owner && players.owner!=g))return false;
    if(!poll) {
        const bool owned=players.owner==g;
        if(!release_players(g,true))return false;
        memset(&players,0,sizeof players);
        if(owned){g->input.present=true;g->input_sent=false;} /* Restore the legacy P1 floor. */
        return true;
    }
    if(!g->api || !g->cpu || !g->machine)return false;
    if(players.owner==g && players.cpu==g->cpu && players.poll==poll && players.user==user)return true;
    if(!release_players(g,true))return false;
    memset(&players,0,sizeof players);players.owner=g;players.cpu=g->cpu;players.poll=poll;players.user=user;
    g->input_sent=false; /* Rebind publishes P1 even after the legacy poll ran. */
    for(unsigned i=0;i<3;++i)players.input[i]=(WiiBluetoothInput){0,{512,512,616},512,384,false,false,false};
    if(g==calibrated_console && camera_absolute) {
        g->input.pointer_x=512;g->input.pointer_y=(u16)camera_center_y;
        for(unsigned i=0;i<3;++i)players.input[i].pointer_y=(u16)camera_center_y;
    }
    for(unsigned i=0;i<3;++i)players.input[i].nunchuk=g->input.nunchuk;
    return true;
}
static bool release_players(WiiGx* g,bool disconnect) {
    if(players.owner!=g || players.cpu!=g->cpu)return true;
    wii_gx_release_host_pointer(g);
    for(unsigned index=0;index<4;++index) {
        WiiBluetoothInput* input=index?&players.input[index-1]:&g->input;
        input->buttons=0;input->pointing=false;input->pairing=false;
        input->accel[0]=input->accel[1]=512;input->accel[2]=616;input->ir_pose=0;
        if(input->nunchuk.attached)input->nunchuk=wii_nunchuk_neutral();
        if(disconnect)input->present=false;
        if(g->machine->ios.bluetooth && !wii_bluetooth_set_input_indexed(g->machine->ios.bluetooth,index,input))return false;
    }
    players.active=false;return true;
}
static bool poll_players(WiiGx* g,GcWiiNativePoll* status,bool native_keyboard) {
    const bool typing=product_gx_typing(g);
    wii_keyboard_host_begin(typing);
    GcnllrPad pads[4];unsigned flags[4];
    for(unsigned index=0;index<4;++index) {
        pads[index]=(GcnllrPad){0};pads[index].stick_x=pads[index].stick_y=pads[index].substick_x=pads[index].substick_y=128;
        flags[index]=players.poll(players.user,index,&pads[index]);
    }
    WiiKeyboardReport keyboard;wii_keyboard_host_end(native_keyboard && !g->host_input_capture,&keyboard);
#if WIILLR_IOS_NATIVE
    if(wii_ios_native_keyboard_input(&g->machine->ios,&keyboard)<0)return false;
#else
    (void)keyboard;
#endif
    for(unsigned index=0;index<4;++index) {
        WiiBluetoothInput* prior=index?&players.input[index-1]:&g->input;
        bool* sent=index?&players.sent[index-1]:&g->input_sent;
        const bool present=(flags[index]&WIILLR_GX_INPUT_PRESENT)!=0;
        const bool focused=present && (flags[index]&WIILLR_GX_INPUT_FOCUSED) && !g->host_input_capture;
        WiiBluetoothInput next=*prior;next.present=present;next.buttons=0;next.pairing=false;
        if(next.nunchuk.attached)next.nunchuk=wii_nunchuk_neutral();
        if(focused) {
            wii_remote_host_controls(&next,&pads[index],product_gx_sideways(g));
            int x=(int)next.pointer_x-((int)pads[index].substick_x-128)/16;
            int y=(int)next.pointer_y-((int)pads[index].substick_y-128)/16;
            if(g==calibrated_console && camera_absolute) {
                /* A stick can keep travelling past the visible cursor.
                 * Use the same inclusive IR edges as a screen pointer. */
                const WiiPointerCamera top_left=wii_gx_mouse_camera(g,0,0);
                const WiiPointerCamera bottom_right=wii_gx_mouse_camera(g,65535,65535);
                if(x<bottom_right.x)x=bottom_right.x;
                if(x>top_left.x)x=top_left.x;
                if(y<top_left.y)y=top_left.y;
                if(y>bottom_right.y)y=bottom_right.y;
            }
            next.pointer_x=(u16)(x<0?0:x>1023?1023:x);next.pointer_y=(u16)(y<0?0:y>767?767:y);
            if(pads[index].substick_x<112 || pads[index].substick_x>144 || pads[index].substick_y<112 || pads[index].substick_y>144) {
                next.pointing=true;if(!index)g->mouse_active=false;
            } else if(!index && !players.motion && status->pointer.valid) {
                const WiiPointerCamera point=wii_gx_mouse_camera(g,status->pointer.x,status->pointer.y);
                next.pointer_x=point.x;next.pointer_y=point.y;next.pointing=true;g->mouse_active=true;
            } else if(!index && g->mouse_active)next.pointing=false;
            if(!index && !players.motion && status->pointer.valid) {
                if(status->pointer.buttons&1)next.buttons|=0x800;
                if(status->pointer.buttons&2)next.buttons|=0x400;
                if(status->pointer.buttons&4)next.buttons|=0x8000;
            }
            next.pairing=!next.nunchuk.attached && (pads[index].buttons&0x20)!=0;
        } else {next.pointing=false;if(!index)g->mouse_active=false;}
        if(!index && players.motion)players.motion(g,&next,status,focused);
        wii_home_menu_mod_filter(&g->machine->ios,&next);
        if(g->machine->ios.bluetooth) {
            if(present && (!*sent || !prior->present) && !wii_bluetooth_pair_remote(g->machine->ios.bluetooth,index))return false;
            if(!*sent || next.buttons!=prior->buttons || next.pointer_x!=prior->pointer_x ||
               next.pointer_y!=prior->pointer_y || next.pointing!=prior->pointing ||
               next.ir_pose!=prior->ir_pose || memcmp(next.accel,prior->accel,sizeof next.accel) ||
               next.present!=prior->present || next.pairing!=prior->pairing || !wii_nunchuk_equal(&next.nunchuk,&prior->nunchuk)) {
                if(!wii_bluetooth_set_input_indexed(g->machine->ios.bluetooth,index,&next))return false;
            }
            if(next.pairing && !prior->pairing && !wii_bluetooth_press_sync(g->machine->ios.bluetooth))return false;
        }
        *prior=next;*sent=true;
    }
    players.active=true;g->input_field=g->machine->fields;return !status->failed;
}
static bool idle_dimming(void* user,bool enabled) {
    WiiGx* g=user;return g->video && g->video->idle_dimming(enabled?1u:0u);
}
static int resolve(void* user,u32 address,u32 size,GcnllrNativeGxMemory* range) {
    WiiGx* g=user;const u32 physical=address&0x1fffffffu;
    /* GPU clients may only resolve physical main RAM, never MMIO or locked L1. */
    if(!((physical<g->cpu->ram_size) || (physical>=0x10000000u && physical-0x10000000u<g->cpu->mem2_size)))return 0;
    u32 available,original_available;u8* data=gcn_mem_resolve(g->cpu,physical,&available);
    if(!data || available<size || gcn_mem_resolve(g->cpu,address,&original_available)!=data)return 0;
    *range=(GcnllrNativeGxMemory){data,physical,available};return 1;
}
static int locate(void* user,const void* pointer,u32 size,u32* physical) {
    WiiGx* g=user;const uintptr_t p=(uintptr_t)pointer;
    const uintptr_t starts[]={(uintptr_t)g->cpu->ram,(uintptr_t)g->cpu->mem2};
    const u32 sizes[]={g->cpu->ram_size,g->cpu->mem2_size},bases[]={0,0x10000000u};
    for(unsigned n=0;n<2;n++)if(p>=starts[n] && p-starts[n]<sizes[n] && size<=sizes[n]-(p-starts[n])) {
        *physical=bases[n]+(u32)(p-starts[n]);return 1;
    }
    return 0;
}
static void bp_write(void* user,u32 reg,u32 value) {
    WiiGx* g=user;
    if(reg==0x45 && (value&0xff)==2)gcn_pe_set_finish(&g->machine->pe);
    if(reg==0x47 || reg==0x48)gcn_pe_set_token(&g->machine->pe,(u16)value,reg==0x48);
}
static int write_copy(void* user,u32 address,const u8* bytes,u32 size,u32 flags,u32 width,u32 height,u32 stride) {
    WiiGx* g=user;GcnllrNativeGxMemory range;
    if(!resolve(user,address,size,&range))return 0;
    if(!(flags&GCNLLR_NATIVE_GX_COPY_MATERIALIZING) && !wii_gx_output_prepare(g,address,size))return 0;
    memcpy(range.bytes,bytes,size);
    if((flags&GCNLLR_NATIVE_GX_COPY_DISPLAY) && width && height && stride>=width*2ull &&
       (u64)stride*(height-1)+width*2ull<=size) {
        g->copy_address=address;g->copy_width=width;g->copy_height=height;g->copy_stride=stride;
    }
    if(!(flags&GCNLLR_NATIVE_GX_COPY_MATERIALIZING)) {
        gcn_reservation_written(g->cpu,range.physical_address,size);
        gcn_native_code_content_dirty(range.physical_address,size);
        ++g->copies;
    }
    return 1;
}
static int fifo(void* user,const u8* bytes,u32 size) {WiiGx* g=user;return g->api->fifo(bytes,size);}
static int peek(void* user,u32 depth,u16 x,u16 y,u32* value) {
    WiiGx* g=user;return g->api && g->api->peek && g->api->peek(depth,x,y,value);
}
static void drain(void* user) {
    WiiGx* g=user;
    if(!gcn_fifo_stream_submit(&g->machine->gx_stream,g,fifo) || !g->api->drain())
        g->cpu->halted=true;
}
bool wii_gx_start(WiiGx* g,WiiMachine* m,CPUState* cpu,const char* library,const char* data,const char* cache) {
    memset(g,0,sizeof *g);g->machine=m;g->cpu=cpu;
    g->scripted_input=getenv("WIILLR_INPUT_SCRIPT")!=NULL;
    if(m->ios.fs)(void)wii_fs_boot_title(m->ios.fs,&g->title);
#if WIILLR_GX_SOFTWARE
    extern const GcnllrNativeGxApi* wii_gx_software_api(WiiMachine*,CPUState*);
    if(library && strcmp(library,"software"))return false;
    g->api=wii_gx_software_api(m,cpu);
#else
    if(library && !strcmp(library,"software"))return false;
#ifdef _WIN32
    g->library=(void*)LoadLibraryExA(library,NULL,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    GcnllrNativeGxGetApi get=g->library?(GcnllrNativeGxGetApi)GetProcAddress((HMODULE)g->library,"gcnllr_native_gx_get_api"):NULL;
#else
    g->library=dlopen(library,RTLD_NOW|RTLD_LOCAL);
    GcnllrNativeGxGetApi get=g->library?(GcnllrNativeGxGetApi)dlsym(g->library,"gcnllr_native_gx_get_api"):NULL;
#endif
    if(!get || !(g->api=get(GCNLLR_NATIVE_GX_ABI))) {wii_gx_stop(g);return false;}
    GcWiiNativeGetPoll get_poll=(GcWiiNativeGetPoll)wii_gx_extension(g,"gc_wii_native_get_poll");
    live_poll=get_poll?get_poll(GC_WII_NATIVE_POLL_ABI):NULL;
    poll_owner=g;live_polls=0;
#endif
    const char* title=getenv("WIILLR_WINDOW_TITLE"),*window=getenv("WIILLR_WINDOW");
    if(!title || !*title)title=product_gx_caption(g);
    product_gx_bind(g);
    g->visible=window && !strcmp(window,"1");
#if WIILLR_GX_SOFTWARE
    /* Reference scanout is available through the machine's TCP interface. */
    g->visible=false;
#endif
    g->input=(WiiBluetoothInput){0,{512,512,616},512,280,false,true,false};
    const char* extension=getenv("WIILLR_REMOTE_EXTENSION");
    if(extension && !strcmp(extension,"nunchuk"))g->input.nunchuk=wii_nunchuk_neutral();
    GcnllrNativeGxConfig config={.abi=GCNLLR_NATIVE_GX_ABI,.title=title?title:"Wii",.data_directory=data,
        .cache_directory=cache,.hidden=!(window && !strcmp(window,"1")),.user=g,.bp_write=bp_write,.write_copy=write_copy,
        .resolve_memory=resolve,.locate_memory=locate};
#if WIILLR_NATIVE_OUTPUT
    if(wii_gx_output_open(g)) {
        config.own_copy=wii_gx_output_own;config.pending_read=wii_gx_output_pending;config.prepare_read=wii_gx_output_prepare;
        if(g->api->capabilities&GCNLLR_NATIVE_GX_SERIAL_RAM_WRITES)
            config.memory_epoch=wii_gx_output_epoch;
    } else fprintf(stderr,"Native output ownership unavailable; retaining eager copy floor\n");
#endif
    if(!g->api->start(&config)) {wii_gx_stop(g);return false;}
#ifdef _WIN32
    GcWiiNativeVideoGetApi video_get=g->library?(GcWiiNativeVideoGetApi)GetProcAddress((HMODULE)g->library,"gc_wii_native_video_get_api"):NULL;
#else
    GcWiiNativeVideoGetApi video_get=g->library?(GcWiiNativeVideoGetApi)dlsym(g->library,"gc_wii_native_video_get_api"):NULL;
#endif
    g->video=video_get?video_get(GC_WII_NATIVE_VIDEO_ABI):NULL;
#ifdef _WIN32
    GcWiiNativePresentationGetApi presentation_get=(GcWiiNativePresentationGetApi)GetProcAddress((HMODULE)g->library,"gc_wii_native_presentation_get_api");
#else
    GcWiiNativePresentationGetApi presentation_get=(GcWiiNativePresentationGetApi)dlsym(g->library,"gc_wii_native_presentation_get_api");
#endif
    g->presentation=presentation_get?presentation_get(GC_WII_NATIVE_PRESENTATION_ABI):NULL;
    if(!g->presentation && presentation_get)g->presentation=presentation_get(1);
#if WIILLR_VISUAL_REMIX
    const GcWiiNativePictureGetApi picture_get=(GcWiiNativePictureGetApi)wii_gx_extension(g,"gc_wii_native_picture_get_api");
    g->presentation=wii_remix_attach(g->presentation,picture_get?picture_get(GC_WII_NATIVE_PICTURE_ABI):NULL);
#endif
#ifdef _WIN32
    GcWiiNativeResolutionGetApi resolution_get=(GcWiiNativeResolutionGetApi)GetProcAddress((HMODULE)g->library,"gc_wii_native_resolution_get_api");
#else
    GcWiiNativeResolutionGetApi resolution_get=(GcWiiNativeResolutionGetApi)dlsym(g->library,"gc_wii_native_resolution_get_api");
#endif
    g->resolution=resolution_get?resolution_get(GC_WII_NATIVE_RESOLUTION_ABI):NULL;
    if(g->video){m->hollywood.idle_dimming=idle_dimming;m->hollywood.video_user=g;}
    if(!product_gx_start(g)){wii_gx_stop(g);return false;}
#if WIILLR_NATIVE_OUTPUT
    if(g->output) {
#ifdef _WIN32
        GcWiiNativeOutputGetApi output_get=(GcWiiNativeOutputGetApi)GetProcAddress((HMODULE)g->library,"gc_wii_native_output_get_api");
#else
        GcWiiNativeOutputGetApi output_get=(GcWiiNativeOutputGetApi)dlsym(g->library,"gc_wii_native_output_get_api");
#endif
        const GcWiiNativeOutputApi* output=output_get?output_get(GC_WII_NATIVE_OUTPUT_ABI):NULL;
        if(!wii_gx_output_bind_completion(g,output)){wii_gx_stop(g);return false;}
        if(!product_gx_output(g,output)){wii_gx_stop(g);return false;}
    }
#endif
    /* The current unowned synchronous renderer publishes on this machine
     * thread. Deferred providers need memory ownership before idle admission. */
    m->idle_memory_serial=(g->api->capabilities&GCNLLR_NATIVE_GX_SERIAL_RAM_WRITES)!=0;
    if(wii_machine_private_gather(m))m->gp.stream=&m->gx_stream;
    m->gx_fifo=fifo;m->gx_peek=g->api->peek?peek:NULL;m->gx_user=g;gcn_gp_set_drain_hook(&m->gp,drain,g);return true;
}
#if WIILLR_VISUAL_REMIX
static u64 remix_due; /* the field boundary after the last remixed scanout */
#endif
bool wii_gx_tick(WiiGx* g) {
    if(!g->api)return true;
    if(g->cpu->cycles-g->last_service<WII_GX_SERVICE_PERIOD && g->machine->fields==g->scanouts)return true;
    g->last_service=g->cpu->cycles;
#ifdef WIILLR_GX_POLICY
    if(g->machine->observe_cpu)g->machine->observe_cpu(g->cpu);
#endif
    if(g->api->service && !g->api->service())return false;
#if WIILLR_VISUAL_REMIX
    /* A field boundary sleeps to keep the pace, so the last service before it
     * may wait for the core. Pictures the renderer keeps to itself have no
     * place in a queue, so with those nothing is read ahead. */
    if(g->machine->fields!=g->scanouts) {
        if(wii_remix_active() && !wii_remix_field(g->output?0:g->machine->pacing.period_seconds))return false;
    }else if(wii_remix_pending() &&
       !wii_remix_service(g->cpu->cycles+2*WII_GX_SERVICE_PERIOD>=remix_due))return false;
#endif
    if(g->machine->fields!=g->scanouts) {
#if defined(WIILLR_FRAME_PROJECTION) && WIILLR_GX_NATIVE
        if(players.owner==g && players.scale) {
            const float scale=players.scale(g->cpu);
            if(scale!=players.current_scale) {
                typedef int (*CornerFrame)(float);
                const CornerFrame set=(CornerFrame)wii_gx_extension(g,"gc_wii_native_gx_corner_frame");
                if(!set || !set(scale))return false;
                players.current_scale=scale;
            }
        }
#endif
#if defined(WIILLR_CENTERED_LAYOUTS) && WIILLR_GX_NATIVE
        if(!apply_layout(g)){fprintf(stderr,"Failed to update Wii layout anchors\n");return false;}
#endif
        if(!apply_fit(g)) {fprintf(stderr,"Failed to update the Wii scene projection\n");return false;}
        g->scanouts=g->machine->fields;
        u32 address,width,height,stride;
        if(gcn_vi_xfb_info(&address,&width,&height,&stride)) {
            GcnllrNativeGxMemory range;
            const u64 extent=(u64)(height-1)*stride+(u64)width*2;
            if(!width || !height || width>1024 || height>1024 || extent>0xffffffffu ||
               !resolve(g,address,(u32)extent,&range))return false;
            if(g->presentation && !g->presentation->select_source(address))return false;
#ifdef GC_WII_NATIVE_INTERPOLATION_ABI
            if(g==interpolation_owner && interpolation) {
                const u64 cycles=g->cpu->cycles;
                interpolation->set_time(cycles/729*1000+(cycles%729)*1000/729);
            }
#endif
            const int resident=wii_gx_output_present(g,address,width,height,stride);
            if(resident<0)return false;
            const u8* shown=range.bytes;u32 shown_stride=stride;
            bool presented=resident!=0;
#if WIILLR_VISUAL_REMIX
            /* An enabled remix package works on the finished picture. Guest
             * memory is only read; one null check when no package is enabled. */
            if(wii_remix_active()) {
                if(resident)wii_remix_note_resident();
                else {
                    u32 raster_width=0,raster_height=0;
                    const bool enhanced=g->resolution && g->resolution->raster_size &&
                        g->resolution->raster_size(&raster_width,&raster_height) && raster_width>640;
                    const WiiRemixResult result=wii_remix_scanout(range.bytes,width,height,stride,address,enhanced,&shown);
                    if(result==WII_REMIX_REPLACED)shown_stride=width*2u;
                    presented=result==WII_REMIX_PRESENTED;
                    const double period=g->machine->pacing.period_seconds; /* 0 when nothing sleeps */
                    remix_due=period>0?g->cpu->cycles+(u64)(period*g->machine->vi.core_clock):UINT64_MAX;
                }
            }
#endif
            if(!presented && !g->api->present(shown,width,height,shown_stride))return false;
            g->scanout_address=address;g->scanout_width=width;g->scanout_height=height;g->scanout_stride=stride;
        }
    }
    GcWiiNativePoll status={0};
    const GcWiiNativePollFn poll=g==poll_owner?live_poll:NULL;
    gc_wii_native_poll(g->api,poll,&status);
    if(poll)++live_polls;
#if GCN_COST_RING_ENABLED
    /* Submitted display generations, without reading GPU pixels back. */
    gcn_cost_note_output_publication(status.display_copies);
#endif
    g->quit=status.quit!=0;
    if(g->quit)return !status.failed;
    const bool live_input=g->visible && !g->scripted_input;
#if WIILLR_IOS_NATIVE
    const bool native_keyboard=true;
    if(!live_input) {
        const WiiKeyboardReport disconnected={0};
        if(wii_ios_native_keyboard_input(&g->machine->ios,&disconnected)<0)return false;
        wii_keyboard_host_reset();
    }
#else
    const bool native_keyboard=false; /* Original IOS keeps its own USB bus. */
#endif
    if(players.owner==g && players.cpu==g->cpu && players.poll) {
        if(!live_input) {
            if(players.active && !release_players(g,false))return false;
            return !status.failed;
        }
        if(players.active && g->input_sent && g->input_field==g->machine->fields)return !status.failed;
        if(native_keyboard || g->machine->ios.bluetooth)return poll_players(g,&status,native_keyboard);
    }
    /* Setup owns input until review explicitly hands it to the player. The
     * startup journal remains in the environment after its events finish. */
    if(live_input && (native_keyboard || g->machine->ios.bluetooth) &&
       (!g->input_sent || g->input_field!=g->machine->fields)) {
        g->input_field=g->machine->fields;
        WiiBluetoothInput next=g->input;next.buttons=0;
        GcnllrPad pad=status.pad;
        const bool typing=product_gx_typing(g);
        wii_keyboard_host_begin(typing);
        if(g->host_input)g->host_input(g->host_input_user,&pad);
        WiiKeyboardReport keyboard;
        wii_keyboard_host_end(native_keyboard && !g->host_input_capture,&keyboard);
#if WIILLR_IOS_NATIVE
        if(wii_ios_native_keyboard_input(&g->machine->ios,&keyboard)<0)return false;
#endif
        if(g->host_input_capture)status.pointer.valid=false;
        wii_remote_host_controls(&next,&pad,product_gx_sideways(g));
        int x=(int)next.pointer_x-((int)pad.substick_x-128)/16;
        int y=(int)next.pointer_y-((int)pad.substick_y-128)/16;
        next.pointer_x=(u16)(x<0?0:x>1023?1023:x);next.pointer_y=(u16)(y<0?0:y>767?767:y);
        if(pad.substick_x<112 || pad.substick_x>144 || pad.substick_y<112 || pad.substick_y>144) {
            g->mouse_active=false;next.pointing=true;
        } else if(status.pointer.valid) {
            g->mouse_active=true;next.pointing=true;
            const WiiPointerCamera point=wii_gx_mouse_camera(g,status.pointer.x,status.pointer.y);
            next.pointer_x=point.x;next.pointer_y=point.y;
        } else if(g->mouse_active)next.pointing=false;
        /* A+B held together performs the original menu's channel drag. */
        if(status.pointer.valid && (status.pointer.buttons&1))next.buttons|=0x800;
        if(status.pointer.valid && (status.pointer.buttons&2))next.buttons|=0x400;
        if(status.pointer.valid && (status.pointer.buttons&4))next.buttons|=0x8000;
        next.pairing=!next.nunchuk.attached && (pad.buttons&0x20)!=0;
        wii_home_menu_mod_filter(&g->machine->ios,&next);
        const bool sync=next.pairing && !g->input.pairing;
        if(g->machine->ios.bluetooth && (!g->input_sent || next.buttons!=g->input.buttons || next.pairing!=g->input.pairing ||
           next.pointer_x!=g->input.pointer_x || next.pointer_y!=g->input.pointer_y ||
           next.pointing!=g->input.pointing || !wii_nunchuk_equal(&next.nunchuk,&g->input.nunchuk))) {
            if(!wii_bluetooth_set_input(g->machine->ios.bluetooth,&next))return false;
            g->input=next;g->input_sent=true;
        }
        if(sync && g->machine->ios.bluetooth && !wii_bluetooth_press_sync(g->machine->ios.bluetooth))return false;
    }
    return !status.failed;
}
void wii_gx_stop(WiiGx* g) {
    if(g->machine && g->machine->gx_user==g && g->machine->gx_stream.size && !g->cpu->halted)
        drain(g);
    if(g==poll_owner){live_poll=NULL;poll_owner=NULL;}
    (void)release_players(g,true);
    wii_gx_release_host_pointer(g);
    if(players.owner==g)memset(&players,0,sizeof players);
    wii_keyboard_host_reset();
    if(g->host_input_stop)g->host_input_stop(g->host_input_user);
    g->host_input=NULL;g->host_input_stop=NULL;g->host_settings=NULL;g->host_input_user=NULL;
    if(g->machine && g->machine->hollywood.video_user==g) {
        g->machine->hollywood.idle_dimming=NULL;g->machine->hollywood.video_user=NULL;
    }
#ifdef GC_WII_NATIVE_INTERPOLATION_ABI
    if(g==interpolation_owner){interpolation_owner=NULL;interpolation=NULL;}
#endif
    if(g==fit_view.owner)memset(&fit_view,0,sizeof fit_view);
#if WIILLR_VISUAL_REMIX
    wii_remix_attach(NULL,NULL);
#endif
    if(g==wide_console)wide_console=NULL;
    if(g==calibrated_console)calibrated_console=NULL;
    g->video=NULL;g->presentation=NULL;g->resolution=NULL;
    product_gx_stop();
    if(g->machine) {g->machine->gp.stream=NULL;g->machine->gx_fifo=NULL;g->machine->gx_peek=NULL;g->machine->gx_user=NULL;gcn_gp_set_drain_hook(&g->machine->gp,NULL,NULL);}
    if(!wii_gx_output_close(g)) {
        fprintf(stderr,"Could not materialize native output at shutdown\n");
        if(g->cpu)g->cpu->halted=true;
        return; /* Preserve unresolved ownership and its live renderer. */
    }
    if(g->api)g->api->stop();g->api=NULL;
    if(g->library) {
#ifdef _WIN32
        FreeLibrary((HMODULE)g->library);
#else
        dlclose(g->library);
#endif
        g->library=NULL;
    }
}

/* Follow the Wii expandable heap's forward free list without modifying it.
 * A free block's payload starts after the 16-byte header. The native guest
 * allocator still owns locking, splitting, bookkeeping and the return value.
 * Only a product that identified the SDK layout and a surface allocation can
 * ask for this. Keep the ordinary path on small or fragmented heaps. */
static u32 output_exp_heap_request(WiiGx* g,u32 heap,u32* size,u32* alignment,bool jkr) {
    if(!g || !g->cpu)return 0;
    const u32 page=wii_gx_output_allocation_alignment(g);
    if(page<=32 || (page&(page-1)) || !size || !alignment ||
       *alignment!=32 || !*size || *size>UINT32_MAX-(page-1) || (heap&3))return false;
    const u32 rounded=(*size+page-1)&~(page-1);
    u32 avail;
    const u8* header=gcn_mem_resolve(g->cpu,heap,&avail);
    if(!header || avail<(jkr?0x7cu:64u))return 0;
    u32 block=read_be32(header+(jkr?0x78:60));
    u32 best=UINT32_MAX,address=0;
    // A malformed or unusually long list only declines the optimization.
    for(unsigned n=0;block;n++) {
        if(n>=1024)return 0;
        if(block&3)return false;
        const u8* data=gcn_mem_resolve(g->cpu,block,&avail);
        if(!data || avail<16)return false;
        const u32 capacity=read_be32(data+4);
        if(capacity>avail-16)return false;
        const u32 gap=(0u-block-16u)&(page-1);
        if(gap<=capacity && rounded<=capacity-gap && capacity<best) {
            address=block+16u+gap;
            best=capacity;
            /* JKR uses smallest-fit unless the heap selects first-fit. */
            if(!jkr || header[0x6a] || capacity==rounded)break;
        }
        block=read_be32(data+12);
    }
    if(!address)return 0;
    *size=rounded;
    *alignment=page;
    return address;
}
bool wii_gx_output_heap_request(WiiGx* g,u32 heap,u32* size,u32* alignment) {
    return output_exp_heap_request(g,heap,size,alignment,false)!=0;
}
u32 wii_gx_output_jkr_request(WiiGx* g,u32 heap,bool solid,u32* size,u32* alignment) {
    if(!g || !g->cpu)return 0;
    const u32 page=wii_gx_output_allocation_alignment(g);
    if(page<=32 || page>UINT32_MAX/2 || (page&(page-1)) || (heap&3) || !size ||
       !alignment || *alignment!=32 || *size<=32 || *size>UINT32_MAX-2*page)return 0;
    /* Keep the ResTIMG and the first and last payload pages separate from
     * unrelated heap data. Its relative data offset is fixed after allocation. */
    u32 padded=(*size-32+2*page-1)&~(page-1);
    u32 address;
    if(!solid) {
        address=output_exp_heap_request(g,heap,&padded,alignment,true);
        if(!address)return 0;
    } else {
        u32 available;
        const u8* header=gcn_mem_resolve(g->cpu,heap,&available);
        if(!header || available<0x78)return 0;
        const u32 start=read_be32(header+0x70),limit=read_be32(header+0x74);
        const u32 free_bytes=read_be32(header+0x6c),gap=(0u-start)&(page-1);
        if(limit<start || free_bytes!=limit-start || gap>free_bytes || padded>free_bytes-gap)return 0;
        address=start+gap;
        if(!address || !gcn_mem_resolve(g->cpu,address,&available) || available<padded)return 0;
        *alignment=page;
    }
    *size=padded;
    return address;
}

const GcnllrNativeGxCheckpointApi* wii_state_renderer(WiiGx* g) {
    GcnllrNativeGxGetCheckpointApi get=(GcnllrNativeGxGetCheckpointApi)
        wii_gx_extension(g,"gcnllr_native_gx_get_checkpoint_api");
    return get?get(GCNLLR_NATIVE_GX_CHECKPOINT_ABI):NULL;
}
