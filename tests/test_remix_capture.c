/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What the Visual Remix adapter hands a core, and what the renderer is given
 * afterwards, through the real wii_gx_tick scanout path. The core here is a
 * recording one defined in this file; the renderer is a recording table. No
 * window, GPU or original input is used. */
#include "wiillr/gx.h"
#include "wiillr/remix.h"
#include "../src/remix_worker.h"
#include "recomp_remix_api.h"
#include "vi/vi.h"
#include "vi/yuy2.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
static void pause_us(unsigned us){Sleep((us+999)/1000);}
#else
#include <unistd.h>
static void pause_us(unsigned us){usleep(us);}
#endif

static int failures;
#define CHECK(x) do {if(!(x)){++failures;printf("FAIL %d: %s\n",__LINE__,#x);}}while(0)

static char log_path[4096],log_text[16384];
static const char* stderr_text(void) {
    fflush(stderr);
    FILE* file=fopen(log_path,"rb");
    const size_t size=file?fread(log_text,1,sizeof log_text-1,file):0;
    if(file)fclose(file);
    log_text[size]=0;return log_text;
}
static unsigned count_of(const char* text,const char* what) {
    unsigned count=0;
    for(const char* at=strstr(text,what);at;at=strstr(at+1,what))++count;
    return count;
}

/* ---- recording core ---------------------------------------------------- */
enum {KEEP,IN_PLACE,DOUBLE_SIZE,ODD_SIZE,DEVICE_LOSS};
enum {MAX_PIXELS=64*64};
struct RrmxContext {int unused;};
static struct {
    struct RrmxContext context;
    unsigned creates,destroys,frames,metas,lists_2d,order_errors;
    int mode;
    RrmxCreateDesc desc;
    char engine[32],platform[32],game[64],root[256],entry[32];
    RrmxFrame3D meta;
    float depth[MAX_PIXELS];
    uint32_t mask[MAX_PIXELS];
    int width,height;
    size_t stride;
    uint32_t input[MAX_PIXELS],output[MAX_PIXELS*4];
    int output_width,output_height;
    bool lost,meta_pending;
    /* The core runs on a thread of the adapter's. */
    volatile bool gate,busy;
    volatile unsigned delay_us;
    volatile double cost_ms; /* on the simulated clock */
    bool destroyed_busy;
    unsigned overlaps,mismatches; /* two calls at once; planes of another picture */
    bool tagged;
} spy;
uint32_t rrmx_api_version(void){return RECOMP_REMIX_API_VERSION;}
void rrmx_api_get_build_info(RrmxBuildInfo* out) {
    memset(out,0,sizeof *out);
    out->api_version=RECOMP_REMIX_API_VERSION;out->core_present=true;out->platform_supported=true;
    out->core_version="recording";out->version_tag="recording-1";out->default_backend="recording";
}
bool rrmx_api_core_present(void){return true;}
bool rrmx_api_platform_supported(char* notice,size_t capacity){if(notice && capacity)*notice=0;return true;}
RrmxStatus rrmx_api_create(const RrmxCreateDesc* desc,RrmxContext** out,char* error,size_t capacity) {
    if(error && capacity)*error=0;
    ++spy.creates;spy.desc=*desc;spy.lost=false;
    snprintf(spy.engine,sizeof spy.engine,"%s",desc->engine);
    snprintf(spy.platform,sizeof spy.platform,"%s",desc->platform);
    snprintf(spy.game,sizeof spy.game,"%s",desc->game_id);
    snprintf(spy.root,sizeof spy.root,"%s",desc->package_root);
    snprintf(spy.entry,sizeof spy.entry,"%s",desc->entry_file?desc->entry_file:"");
    *out=&spy.context;return RRMX_STATUS_OK;
}
void rrmx_api_destroy(RrmxContext* context){if(spy.busy)spy.destroyed_busy=true;if(context==&spy.context)++spy.destroys;}
void rrmx_api_submit_layers_2d(RrmxContext* c,const RrmxLayer2D* l,size_t n){(void)c;(void)l;(void)n;++spy.lists_2d;}
void rrmx_api_submit_sprites_2d(RrmxContext* c,const RrmxSprite2D* s,size_t n){(void)c;(void)s;(void)n;++spy.lists_2d;}
void rrmx_api_submit_frame_3d(RrmxContext* context,const RrmxFrame3D* frame) {
    if(spy.busy)++spy.overlaps;
    (void)context;++spy.metas;spy.meta=*frame;spy.meta_pending=true;
    /* Borrowed for this call only, so take the planes now. */
    const size_t count=(size_t)frame->width*frame->height;
    if(count>MAX_PIXELS)return;
    if(frame->depth_01)for(int y=0;y<frame->height;++y)
        memcpy(spy.depth+(size_t)y*frame->width,frame->depth_01+(size_t)y*frame->depth_stride_floats,(size_t)frame->width*sizeof(float));
    if(frame->hud_mask_argb)memcpy(spy.mask,frame->hud_mask_argb,count*sizeof(uint32_t));
}
/* The color a changed pixel is given. */
/* A block of whole pairs that share a color, and one lone pixel. */
static uint32_t remixed(uint32_t x,uint32_t y){x>>=1;return 0xff000000u|((x*37u+y*11u)&255u)<<16|(200u-(y&63u))<<8|((x*5u^y)&255u);}
static bool changed_pixel(uint32_t x,uint32_t y){return (x>=8 && x<14 && y>=1 && y<3) || (x==3 && y==3);}
static double core_ms;
static bool work(RrmxContext* context,uint32_t* pixels,size_t stride,int width,int height) {
    (void)context;
    spy.busy=true;while(spy.gate)pause_us(200);
    if(spy.delay_us)pause_us(spy.delay_us);
    core_ms+=spy.cost_ms;
    /* Only now, when the next picture may have been read already. */
    if(spy.tagged) {
        const uint32_t tag=pixels[0]&0xffffffu;
        if(spy.meta.depth_01[0]!=(float)tag || spy.meta.hud_mask_argb[0]!=tag ||
           spy.meta.width!=width || spy.meta.height!=height)++spy.mismatches;
    }
    /* The frame description must arrive first, once for each frame. */
    if(!spy.meta_pending)++spy.order_errors;
    spy.meta_pending=false;
    ++spy.frames;spy.width=width;spy.height=height;spy.stride=stride;
    spy.output_width=spy.output_height=0;
    if(width<=0 || height<=0 || (size_t)width*height>MAX_PIXELS)return false;
    for(int y=0;y<height;++y)memcpy(spy.input+(size_t)y*width,pixels+(size_t)y*stride,(size_t)width*sizeof *pixels);
    switch(spy.mode) {
    case IN_PLACE:
        for(int y=0;y<height;++y)for(int x=0;x<width;++x)
            if(changed_pixel((uint32_t)x,(uint32_t)y))pixels[(size_t)y*stride+x]=remixed((uint32_t)x,(uint32_t)y);
        return true;
    case DOUBLE_SIZE:
        /* Twice the size: every pixel doubled, the changed ones recolored. */
        spy.output_width=width*2;spy.output_height=height*2;
        for(int y=0;y<height*2;++y)for(int x=0;x<width*2;++x)
            spy.output[(size_t)y*width*2+x]=changed_pixel((uint32_t)x/2,(uint32_t)y/2)?
                remixed((uint32_t)x/2,(uint32_t)y/2):pixels[(size_t)(y/2)*stride+x/2];
        return true;
    case ODD_SIZE:
        spy.output_width=width+1;spy.output_height=height;
        memset(spy.output,0x55,sizeof spy.output);
        return true;
    case DEVICE_LOSS:spy.lost=true;return false;
    default:return false;
    }
}
bool rrmx_api_on_frame_argb(RrmxContext* context,uint32_t* pixels,size_t stride,int width,int height) {
    const bool changed=work(context,pixels,stride,width,height);
    spy.busy=false;
    return changed;
}
bool rrmx_api_get_output_frame_argb(const RrmxContext* context,const uint32_t** pixels,int* width,int* height,int* scale) {
    (void)context;
    if(!spy.output_width)return false;
    *pixels=spy.output;*width=spy.output_width;*height=spy.output_height;
    if(scale)*scale=spy.output_width/spy.width;
    return true;
}
bool rrmx_api_has_active_overrides(const RrmxContext* context){(void)context;return true;}
const char* rrmx_api_active_backend_name(const RrmxContext* context){(void)context;return spy.lost?"none":"recording";}
const char* rrmx_api_status_message(RrmxStatus status){(void)status;return "recording core";}

/* ---- recording renderer ------------------------------------------------ */
static struct {
    unsigned presents,selects,frames,filtered;
    const u8* bytes;
    u32 width,height,stride,source;
    u8 copy[64*2*64];
    const GcWiiNativePresentationFrame* view;
    u32 view_address,view_tint;
    bool refuse;
} shown;
static void status(GcnllrNativeGxStatus* out){memset(out,0,sizeof *out);}
static int present(const u8* bytes,u32 width,u32 height,u32 stride) {
    ++shown.presents;shown.bytes=bytes;shown.width=width;shown.height=height;shown.stride=stride;
    if(width*2u*height>sizeof shown.copy)return 0;
    for(u32 y=0;y<height;++y)memcpy(shown.copy+y*width*2u,bytes+(size_t)y*stride,width*2u);
    return 1;
}
static int select_source(u32 address){++shown.selects;shown.source=address;return 1;}
static int set_frame(u32 address,const GcWiiNativePresentationFrame* view) {
    ++shown.frames;shown.view=view;shown.view_address=address;return !shown.refuse;
}
static int set_filtered_frame(u32 address,const GcWiiNativePresentationFrame* view,u32 tint) {
    ++shown.filtered;shown.view=view;shown.view_address=address;shown.view_tint=tint;return !shown.refuse;
}

/* The optional picture extension, with a picture of its own size. */
static struct {
    unsigned captures,reads,presents;
    u32 capture,address,width,height,flags;
    const u8* bytes;
    uint32_t argb[MAX_PIXELS],lent[MAX_PIXELS],overlay[MAX_PIXELS],output[MAX_PIXELS*4];
    float depth[MAX_PIXELS];
    bool with_overlay,refuse_read,refuse_present;
    u32 out_width,out_height,out_stride,refuse_width;
    /* Pictures that carry their number in every plane. */
    bool tagged;
    u32 tag,last_out,order_errors,most_waiting,lost_reads;
} renderer;
static int set_capture(u32 enabled){++renderer.captures;renderer.capture=enabled;return 1;}
static int read_picture(u32 address,const u8* bytes,u32 width,u32 height,u32 stride,GcWiiNativePicture* out) {
    (void)width;(void)height;(void)stride;
    ++renderer.reads;renderer.address=address;renderer.bytes=bytes;
    if(renderer.refuse_read)return 0;
    const bool scene=(renderer.flags&GC_WII_NATIVE_PICTURE_SCENE)!=0;
    if(renderer.tagged) {
        ++renderer.tag;
        renderer.argb[0]=0xff000000u|renderer.tag;renderer.depth[0]=(float)renderer.tag;renderer.overlay[0]=renderer.tag;
        if(renderer.tag-renderer.last_out>renderer.most_waiting)renderer.most_waiting=renderer.tag-renderer.last_out;
    }
    /* The caller may change what it is lent. */
    memcpy(renderer.lent,renderer.argb,sizeof renderer.lent);
    *out=(GcWiiNativePicture){renderer.width,renderer.height,renderer.flags,renderer.lent,
        scene?renderer.depth:NULL,scene && renderer.with_overlay?renderer.overlay:NULL};
    return 1;
}
/* The same in two steps. What is lent changes only with the second. */
static struct {bool begun;u32 tag,width,height;unsigned polls;} reading;
static int begin_read(u32 address,const u8* bytes,u32 width,u32 height,u32 stride) {
    (void)width;(void)height;(void)stride;
    ++renderer.reads;renderer.address=address;renderer.bytes=bytes;
    if(reading.begun)++renderer.lost_reads;
    if(renderer.refuse_read)return 0;
    ++renderer.tag;
    if(renderer.tag-renderer.last_out>renderer.most_waiting)renderer.most_waiting=renderer.tag-renderer.last_out;
    reading.begun=true;reading.polls=0;reading.tag=renderer.tag;
    reading.width=renderer.width;reading.height=renderer.height;
    return 1;
}
static int finish_read(u32 wait,GcWiiNativePicture* out) {
    if(!reading.begun)return -1;
    if(!wait && ++reading.polls<2)return 0;
    reading.begun=false;
    memcpy(renderer.lent,renderer.argb,sizeof renderer.lent);
    renderer.lent[0]=0xff000000u|reading.tag;renderer.depth[0]=(float)reading.tag;renderer.overlay[0]=reading.tag;
    *out=(GcWiiNativePicture){reading.width,reading.height,GC_WII_NATIVE_PICTURE_SCENE,renderer.lent,renderer.depth,renderer.overlay};
    return 1;
}
static int present_picture(const uint32_t* argb,u32 width,u32 height,u32 stride) {
    ++renderer.presents;
    if(renderer.refuse_present || width==renderer.refuse_width)return 0;
    renderer.out_width=width;renderer.out_height=height;renderer.out_stride=stride;
    if(renderer.tagged) {
        if((argb[0]&0xffffffu)!=renderer.last_out+1)++renderer.order_errors;
        renderer.last_out=argb[0]&0xffffffu;
    }
    for(u32 y=0;y<height;++y)memcpy(renderer.output+(size_t)y*width,argb+(size_t)y*stride,width*sizeof *argb);
    return 1;
}
static const GcWiiNativePictureApi pictures={GC_WII_NATIVE_PICTURE_ABI,set_capture,read_picture,present_picture,begin_read,finish_read};
static u32 raster_scale=1;
static int raster_size(u32* width,u32* height){*width=640*raster_scale;*height=528*raster_scale;return 1;}

/* ---- scanout ----------------------------------------------------------- */
enum {XFB=0x00100000};
static CPUState cpu;static WiiMachine machine;static WiiGx gx;
static u32 width,height,stride;
static u8 snapshot[64*2*64+4096];
static void set_scanout(u32 w,u32 h,u32 row_bytes) {
    width=w;height=h;stride=row_bytes;
    machine.vi.reg[GCN_VI_FB_LEFT_TOP_HI>>1]=(u16)(XFB>>16);
    machine.vi.reg[(GCN_VI_FB_LEFT_TOP_HI+2u)>>1]=(u16)XFB;
    machine.vi.reg[0x48>>1]=(u16)((w/16u)<<8|row_bytes/32u);
    machine.vi.reg[GCN_VI_VTR>>1]=(u16)(h<<4);
    u32 seed=0x9e3779b9u^w^h<<8;
    for(u32 i=0;i<row_bytes*h;++i) {
        seed=seed*1664525u+1013904223u;
        cpu.ram[XFB+i]=(u8)(24+(seed>>24)%200);
    }
    memcpy(snapshot,cpu.ram+XFB,row_bytes*h);
}
static bool field(void) {
    ++machine.fields;cpu.cycles+=WII_GX_SERVICE_PERIOD;
    return wii_gx_tick(&gx);
}
static bool service(void) {
    cpu.cycles+=WII_GX_SERVICE_PERIOD;
    return wii_gx_tick(&gx);
}
static bool finish_services(void);
/* A scanout, and the services up to the present of its picture. */
static bool scanout(void) {
    return field() && finish_services();
}
static bool finish_services(void) {
    for(int n=0;wii_remix_pending() && n<5000;++n){pause_us(200);if(!service())return false;}
    return !wii_remix_pending();
}
static bool stock_shown(void) {
    return shown.bytes==cpu.ram+XFB && shown.width==width && shown.height==height && shown.stride==stride;
}
static bool guest_untouched(void){return !memcmp(snapshot,cpu.ram+XFB,stride*height);}
/* The engine's own scanout decode, as its screenshots use it. */
static uint32_t decoded(const u8* bytes,u32 row_bytes,u32 x,u32 y) {
    u8 left[3],right[3];
    gcn_yuy2_pair_to_rgb(bytes+(size_t)y*row_bytes+(x&~1u)*2u,left,right);
    const u8* c=x&1u?right:left;
    return 0xff000000u|(uint32_t)c[0]<<16|(uint32_t)c[1]<<8|c[2];
}
static int channel_gap(uint32_t a,uint32_t b) {
    int gap=0;
    for(unsigned shift=0;shift<24;shift+=8) {
        const int d=(int)(a>>shift&255)-(int)(b>>shift&255);
        if(abs(d)>gap)gap=abs(d);
    }
    return gap;
}
/* The remixed scanout: untouched pairs keep the guest's exact bytes, changed
 * ones carry the core's color within what one shared chroma sample allows. */
static void check_remixed(void) {
    CHECK(shown.bytes!=cpu.ram+XFB && shown.width==width && shown.height==height && shown.stride==width*2u);
    for(u32 y=0;y<height;++y)for(u32 x=0;x<width;x+=2) {
        const u8* out=shown.copy+y*width*2u+x*2u;
        if(!changed_pixel(x,y) && !changed_pixel(x+1,y)) {
            CHECK(!memcmp(out,cpu.ram+XFB+(size_t)y*stride+x*2u,4));
            continue;
        }
        for(u32 n=0;n<2;++n) {
            const uint32_t want=changed_pixel(x+n,y)?remixed(x+n,y):decoded(cpu.ram+XFB,stride,x+n,y);
            /* Luma is exact to rounding; chroma is the mean of the pair. */
            const int y_want=((66*(int)(want>>16&255)+129*(int)(want>>8&255)+25*(int)(want&255)+128)>>8)+16;
            CHECK(abs((int)out[n*2]-y_want)<=1);
        }
        const uint32_t a=changed_pixel(x,y)?remixed(x,y):decoded(cpu.ram+XFB,stride,x,y);
        const uint32_t b=changed_pixel(x+1,y)?remixed(x+1,y):decoded(cpu.ram+XFB,stride,x+1,y);
        if(channel_gap(a,b)<=2)CHECK(channel_gap(decoded(shown.copy,width*2u,x,y),a)<=6);
    }
}

static bool all_flat(void) {
    for(int n=0;n<spy.meta.width*spy.meta.height;++n)if(spy.depth[n]!=0.f)return false;
    return true;
}
/* The picture the renderer was given: the core's, at full size, exactly. */
static void check_presented(u32 w,u32 h,u32 scale) {
    CHECK(renderer.out_width==w*scale && renderer.out_height==h*scale && renderer.out_stride>=w*scale);
    for(u32 y=0;y<h*scale;++y)for(u32 x=0;x<w*scale;++x) {
        const u32 sx=x/scale,sy=y/scale;
        CHECK(renderer.output[y*w*scale+x]==(changed_pixel(sx,sy)?remixed(sx,sy):renderer.argb[sy*w+sx]));
    }
}

/* ---- a paced game ------------------------------------------------------ */
/* On a simulated clock, so that a busy test machine changes nothing. The core
 * has a clock of its own, which its work moves. */
static const double period_ms=10;
static _Thread_local bool game_thread;
static double game_ms;
static double game_work_ms; /* what the game itself needs, after a picture it waits for */
static double simulated_clock(void){return game_thread?game_ms:core_ms;}
static bool last_service(void) {
    cpu.cycles+=(u64)(machine.pacing.period_seconds*729000000)-2*WII_GX_SERVICE_PERIOD;
    return wii_gx_tick(&gx);
}
/* One field: scanout, services, the last one before the boundary, the sleep.
 * A game that waited for its core is as late as that made it. */
static bool paced_field(void) {
    if(!field() || !service())return false;
    /* A core that fits is done before the field is over. */
    for(int n=0;spy.cost_ms<=period_ms && renderer.tag-renderer.last_out>1 && n<50000;++n) {
        pause_us(20);if(!service())return false;
    }
    if(spy.cost_ms<=period_ms) {
        if(!service() || !service())return false;
        (void)wii_remix_worker_done(true);
    }
    if(!last_service())return false;
    const bool waited=!wii_remix_pending();
    const double busy=game_work_ms+(waited?spy.cost_ms:0);
    game_ms+=busy>period_ms?busy:period_ms;
    return true;
}
static bool paced_fields(unsigned count) {
    while(count--)if(!paced_field())return false;
    return true;
}
/* A core that needs longer than a field, until the adapter reads ahead. */
static bool go_ahead(void) {
    spy.cost_ms=1.5*period_ms;
    return paced_fields(300);
}
static void check_read_ahead(void) {
    renderer.width=16;renderer.height=8;renderer.flags=GC_WII_NATIVE_PICTURE_SCENE;renderer.with_overlay=true;
    renderer.tagged=spy.tagged=true;renderer.tag=renderer.last_out=0;
    machine.pacing.period_seconds=period_ms/1e3;machine.vi.core_clock=729000000;
    spy.mode=DOUBLE_SIZE;
    game_thread=true;wii_remix_worker_set_clock(simulated_clock);
    /* A core that fits: every picture within its own field, for good. */
    spy.cost_ms=.9*period_ms;
    for(int n=0;n<300;++n){CHECK(paced_field() && !wii_remix_pending() && renderer.last_out==renderer.tag);if(failures)return;}
    CHECK(renderer.most_waiting==1);
    /* One slow stretch is not enough. */
    spy.cost_ms=1.5*period_ms;CHECK(paced_fields(100));
    spy.cost_ms=.9*period_ms;CHECK(paced_fields(120) && !wii_remix_pending());
    /* A light picture is not what makes this game late. */
    game_work_ms=.9*period_ms;
    spy.cost_ms=.4*period_ms;CHECK(paced_fields(600) && !wii_remix_pending());
    /* A core that fits, but not together with the game. */
    game_work_ms=.5*period_ms;
    spy.cost_ms=.8*period_ms;CHECK(paced_fields(300) && wii_remix_pending());
    /* It fits only because it is read ahead, so that stays. */
    CHECK(paced_fields(1500) && wii_remix_pending());
    game_work_ms=0;
    spy.cost_ms=.4*period_ms;CHECK(paced_fields(1000) && !wii_remix_pending() && renderer.last_out==renderer.tag);
    /* A core that keeps the game late: one more picture is read, no more. */
    CHECK(go_ahead());
    CHECK(renderer.most_waiting==2 && !renderer.order_errors && !spy.mismatches && !spy.overlaps);
    CHECK(wii_remix_pending());if(failures)return; /* the steps below need it */
    /* Step by step. The core is slow, the game passes the boundary. */
    wii_remix_cancel();renderer.last_out=renderer.tag;reading.begun=false; /* nothing is with the core */
    spy.gate=true;
    unsigned given=renderer.presents,reads=renderer.reads;
    CHECK(field() && service() && last_service() && renderer.presents==given && renderer.reads==reads+1);
    if(renderer.presents!=given){spy.gate=false;return;}
    CHECK(field() && service() && last_service() && renderer.presents==given && renderer.reads==reads+2);
    spy.gate=false;
    for(int n=0;renderer.presents==given && n<5000;++n){pause_us(200);CHECK(service());}
    CHECK(renderer.presents==given+1 && renderer.last_out==renderer.tag-1);
    /* Even a core that is done keeps the regular time: after the next read. */
    pause_us(20000);CHECK(service() && last_service() && renderer.presents==given+1 && wii_remix_pending());
    CHECK(field() && renderer.presents==given+1 && renderer.reads==reads+3);
    for(int n=0;renderer.presents==given+1 && n<5000;++n){pause_us(200);CHECK(service());}
    CHECK(renderer.presents==given+2);
    /* Two pictures out: the third read waits until the first is shown. */
    spy.delay_us=20000;
    CHECK(field() && field() && field());
    CHECK(renderer.most_waiting==2 && renderer.tag-renderer.last_out==2 && !renderer.order_errors);
    /* The picture changes size with the old one still out. */
    spy.delay_us=2000;renderer.width=48;renderer.height=16;
    CHECK(field() && renderer.tag-renderer.last_out==2 && paced_fields(3) && renderer.out_width==96 && renderer.out_height==32);
    renderer.width=16;renderer.height=8;CHECK(paced_fields(3) && renderer.out_width==32);
    /* A picture that cannot be read is shown after the ones before it. */
    unsigned stock=shown.presents;
    renderer.refuse_read=true;CHECK(field());renderer.refuse_read=false;
    CHECK(shown.presents==stock+1 && stock_shown() && !wii_remix_pending() && renderer.last_out==renderer.tag);
    /* A restored state forgets both. */
    CHECK(field() && field() && renderer.tag-renderer.last_out==2);
    given=renderer.presents;wii_remix_cancel();
    CHECK(!wii_remix_pending() && !spy.busy && renderer.presents==given);renderer.last_out=renderer.tag;reading.begun=false;
    CHECK(paced_fields(3) && !renderer.order_errors);
    /* It goes back by itself once the core fits, and not before some seconds
     * of that. */
    spy.delay_us=0;spy.cost_ms=.4*period_ms;CHECK(paced_fields(400) && wii_remix_pending());
    int until=0;while(wii_remix_pending() && until<2000){CHECK(paced_field());++until;}
    CHECK(until<2000 && !wii_remix_pending() && paced_fields(5) && !wii_remix_pending() && renderer.last_out==renderer.tag);
    CHECK(!renderer.order_errors && !spy.mismatches && !spy.overlaps && renderer.most_waiting==2);
    /* Nothing paces the game: every picture in its own field again. */
    CHECK(go_ahead() && wii_remix_pending());machine.pacing.period_seconds=0;
    CHECK(field() && renderer.last_out==renderer.tag-1 && finish_services() && renderer.last_out==renderer.tag);
    machine.pacing.period_seconds=period_ms/1e3;
    /* The device goes with one picture waiting: both are shown as read. */
    CHECK(go_ahead() && wii_remix_pending());
    wii_remix_cancel();renderer.last_out=renderer.tag;reading.begun=false;
    spy.delay_us=20000;spy.mode=DEVICE_LOSS;given=renderer.presents;stock=shown.presents;
    CHECK(field() && field() && renderer.presents==given && wii_remix_active());
    CHECK(field() && renderer.presents==given+2 && !wii_remix_active() && !wii_remix_pending());
    CHECK(renderer.out_width==16 && renderer.last_out==renderer.tag && shown.presents==stock+1 && stock_shown());
    /* Off with two pictures out. */
    spy.mode=DOUBLE_SIZE;
    CHECK(wii_remix_activate_package("example-game-us",NULL,"/packages/example",NULL,0)==RRMX_STATUS_OK);
    CHECK(go_ahead());spy.delay_us=20000;CHECK(field() && field() && renderer.tag-renderer.last_out==2);
    given=renderer.presents;wii_remix_shutdown();
    CHECK(!wii_remix_pending() && !spy.busy && !spy.destroyed_busy && renderer.presents==given && !renderer.capture);
    CHECK(!renderer.order_errors && !spy.mismatches && !spy.overlaps && !spy.order_errors && renderer.most_waiting==2 && !renderer.lost_reads);
    spy.delay_us=0;spy.cost_ms=0;wii_remix_worker_set_clock(NULL);machine.pacing.period_seconds=0;renderer.tagged=spy.tagged=false;
}

int main(int argc,char** argv) {
    setvbuf(stdout,NULL,_IONBF,0); /* say what failed even after a crash */
    if(argc!=2 || snprintf(log_path,sizeof log_path,"%s/wii_remix_capture_stderr.txt",argv[1])>=(int)sizeof log_path)return 2;
    if(!freopen(log_path,"w",stderr))return 2;
    CHECK(cpu_init(&cpu));wii_machine_init(&machine,&cpu);
    static const GcnllrNativeGxApi api={.status=status,.present=present};
    static const GcWiiNativePresentationApi presentation={.abi=GC_WII_NATIVE_PRESENTATION_ABI,
        .set_frame=set_frame,.select_source=select_source,.set_filtered_frame=set_filtered_frame};
    static const GcWiiNativeResolutionApi resolution={.abi=GC_WII_NATIVE_RESOLUTION_ABI,.raster_size=raster_size};
    gx=(WiiGx){.api=&api,.presentation=&presentation,.resolution=&resolution,.machine=&machine,.cpu=&cpu,.scripted_input=true};
    set_scanout(32,8,96); /* rows carry 32 bytes of padding */

    /* No package enabled: the guest bytes go to the renderer as before, the
     * core is never created and nothing is logged. */
    CHECK(!wii_remix_active());
    CHECK(scanout() && shown.presents==1 && stock_shown() && shown.selects==1 && shown.source==XFB);
    CHECK(scanout() && shown.presents==2 && stock_shown());
    CHECK(!spy.creates && !spy.frames && !spy.metas);
    CHECK(!*stderr_text());

    CHECK(wii_remix_activate_package("example-game-us","Example Game","/packages/example",NULL,0)==RRMX_STATUS_OK);
    CHECK(wii_remix_active() && spy.creates==1);
    CHECK(spy.desc.api_version==RECOMP_REMIX_API_VERSION && spy.desc.mode==RECOMP_REMIX_MODE_3D);
    CHECK(!strcmp(spy.engine,"wiillr") && !strcmp(spy.platform,"wii") && !strcmp(spy.game,"example-game-us"));
    CHECK(!strcmp(spy.root,"/packages/example") && !strcmp(spy.entry,"remix.json"));

    spy.mode=KEEP;
    /* A core that changes nothing: it sees the engine's own decode of the
     * scanout, and the guest bytes are still what is shown. */
    CHECK(scanout() && shown.presents==3 && stock_shown());
    CHECK(spy.frames==1 && spy.metas==1 && !spy.order_errors && !spy.lists_2d);
    CHECK(spy.width==(int)width && spy.height==(int)height && spy.stride==width);
    for(u32 y=0;y<height;++y)for(u32 x=0;x<width;++x)
        CHECK(spy.input[y*width+x]==decoded(cpu.ram+XFB,stride,x,y));
    /* Only the bytes are known here: no list, and a flat picture. */
    CHECK(spy.meta.width==(int)width && spy.meta.height==(int)height && !spy.meta.draws && !spy.meta.draw_count);
    CHECK(spy.meta.depth_01 && spy.meta.depth_stride_floats==width && all_flat());
    CHECK(!spy.meta.view_matrix_4x4 &&
          !spy.meta.proj_matrix_4x4 && !spy.meta.hud_mask_argb);
    CHECK(guest_untouched() && shown.selects==3);

    /* Changed in place, then the same change as a picture twice the size. */
    spy.mode=IN_PLACE;
    CHECK(scanout() && shown.presents==4);check_remixed();
    CHECK(guest_untouched());
    spy.mode=DOUBLE_SIZE;
    CHECK(scanout() && shown.presents==5);check_remixed();
    CHECK(guest_untouched() && !*stderr_text());

    /* A picture the scanout cannot hold is not shown. One line says so. */
    spy.mode=ODD_SIZE;
    CHECK(scanout() && stock_shown());CHECK(scanout() && stock_shown());
    CHECK(count_of(stderr_text(),"\n")==1 && count_of(stderr_text(),"does not have the shape")==1);

    /* Without the picture extension only the console-size bytes are in reach.
     * A view the player would see wider or sharper than that is left alone. */
    const GcWiiNativePresentationApi* watched=wii_remix_attach(&presentation,NULL);
    CHECK(watched && watched!=&presentation && watched->abi==presentation.abi);
    CHECK(watched->select_source==presentation.select_source && !watched->read_rgba);
    static u8 rgba[24*4*4];
    const GcWiiNativePresentationFrame view={rgba,24,4,16,sizeof rgba};
    spy.mode=IN_PLACE;
    unsigned seen=spy.frames;
    CHECK(watched->set_filtered_frame(0x80000000u|XFB,&view,0xff80ffffu)==1);
    CHECK(shown.filtered==1 && shown.view==&view && shown.view_address==(0x80000000u|XFB) && shown.view_tint==0xff80ffffu);
    CHECK(scanout() && stock_shown() && scanout() && stock_shown() && spy.frames==seen);
    CHECK(count_of(stderr_text(),"\n")==2 && count_of(stderr_text(),"Showing it unremixed")==1);
    /* The title's stock view, a refused view and another buffer have none. */
    CHECK(watched->set_frame(XFB,NULL)==1 && shown.frames==1);
    CHECK(scanout() && spy.frames==++seen);check_remixed();
    shown.refuse=true;CHECK(watched->set_frame(XFB,&view)==0);shown.refuse=false;
    CHECK(scanout() && spy.frames==++seen);check_remixed();
    CHECK(watched->set_frame(XFB+0x100000u,&view)==1);
    CHECK(scanout() && spy.frames==++seen);check_remixed();
    CHECK(watched->set_frame(XFB,&view)==1 && scanout() && stock_shown() && spy.frames==seen);
    CHECK(watched->set_frame(XFB,NULL)==1);
    raster_scale=2;CHECK(scanout() && stock_shown() && spy.frames==seen);
    raster_scale=1;CHECK(scanout() && spy.frames==++seen);check_remixed();
    CHECK(guest_untouched() && count_of(stderr_text(),"\n")==2);

    /* With the extension: the picture the renderer is about to show, at its
     * own size, with the depth and overlay of that same picture. */
    CHECK(wii_remix_attach(&presentation,&pictures)==&presentation);
    raster_scale=2; /* no reason to stand down any more */
    renderer.width=48;renderer.height=16;renderer.flags=GC_WII_NATIVE_PICTURE_SCENE;renderer.with_overlay=true;
    for(u32 n=0;n<48*16;++n) {
        renderer.argb[n]=0xff000000u|n*7919u%0x1000000u;
        renderer.depth[n]=(float)(n%97)/97.f;renderer.overlay[n]=n%5?0:0xffffffffu;
    }
    unsigned stock=shown.presents;
    CHECK(!renderer.captures && scanout() && renderer.captures==1 && renderer.capture==1);
    CHECK(renderer.reads==1 && renderer.address==XFB && renderer.bytes==cpu.ram+XFB);
    CHECK(shown.presents==stock && renderer.presents==1 && spy.frames==++seen);
    CHECK(spy.width==48 && spy.height==16 && spy.meta.width==48 && spy.meta.height==16);
    CHECK(!memcmp(spy.input,renderer.argb,48*16*4));
    CHECK(spy.meta.depth_01 && spy.meta.depth_stride_floats==48 && !memcmp(spy.depth,renderer.depth,48*16*4));
    CHECK(spy.meta.hud_mask_argb && !memcmp(spy.mask,renderer.overlay,48*16*4));
    check_presented(48,16,1);
    spy.mode=DOUBLE_SIZE;
    CHECK(scanout() && shown.presents==stock && renderer.presents==2);check_presented(48,16,2);
    CHECK(renderer.captures==1 && spy.frames==++seen);
    /* No overlay, then no 3D in the picture: flat again, nothing is left over. */
    renderer.with_overlay=false;
    CHECK(scanout() && spy.meta.depth_01 && !spy.meta.hud_mask_argb && !memcmp(spy.depth,renderer.depth,48*16*4));
    renderer.with_overlay=true;renderer.flags=0;
    CHECK(scanout() && spy.meta.depth_01 && !spy.meta.hud_mask_argb && all_flat());
    renderer.width=16;renderer.height=8;
    CHECK(scanout() && spy.width==16 && all_flat());check_presented(16,8,2);
    CHECK(shown.presents==stock);
    /* A core with nothing to show: the renderer's picture, exactly as read,
     * even when the guest has begun to change the bytes it came from. */
    renderer.flags=GC_WII_NATIVE_PICTURE_SCENE;
    spy.mode=KEEP;
    unsigned given=renderer.presents;
    CHECK(scanout() && shown.presents==stock && renderer.presents==given+1);
    CHECK(renderer.out_width==16 && renderer.out_height==8 && !memcmp(renderer.output,renderer.argb,16*8*4));
    spy.mode=ODD_SIZE;CHECK(scanout() && shown.presents==stock && renderer.out_width==16 && renderer.out_height==8);
    /* A refused size falls back to that too. A renderer that refuses its own
     * picture has failed. */
    spy.mode=DOUBLE_SIZE;renderer.refuse_width=32;given=renderer.presents;
    CHECK(scanout() && renderer.presents==given+2 && renderer.out_width==16);
    renderer.refuse_width=0;renderer.refuse_present=true;
    CHECK(!scanout());renderer.refuse_present=false;
    /* The game goes on while the core works, and the picture is presented at
     * the first service after it. */
    spy.mode=IN_PLACE;spy.gate=true;given=renderer.presents;
    machine.pacing.period_seconds=.016;machine.vi.core_clock=729000000;
    CHECK(field() && wii_remix_pending());
    for(int n=0;n<20;++n)CHECK(service() && wii_remix_pending());
    CHECK(renderer.presents==given);
    spy.gate=false;CHECK(finish_services() && renderer.presents==given+1);check_presented(16,8,1);
    /* The last service before the field boundary, which sleeps, waits. */
    spy.delay_us=20000;CHECK(field() && wii_remix_pending() && renderer.presents==given+1);
    cpu.cycles+=(u64)(.016*729000000)-2*WII_GX_SERVICE_PERIOD;
    CHECK(wii_gx_tick(&gx) && !wii_remix_pending() && renderer.presents==given+2);
    /* So does the next scanout, before its own picture is read. */
    machine.pacing.period_seconds=0;
    CHECK(field() && wii_remix_pending());
    cpu.cycles+=(u64)729000000;CHECK(field() && renderer.presents==given+3 && wii_remix_pending());
    /* A cancelled picture is never shown; the core has finished by then. */
    seen=spy.frames;wii_remix_cancel();
    CHECK(!wii_remix_pending() && spy.frames==seen+1 && !spy.busy && renderer.presents==given+3);
    /* So is one whose session ends. */
    CHECK(field() && wii_remix_pending());
    CHECK(!wii_remix_attach(NULL,NULL) && !wii_remix_pending() && renderer.presents==given+3);
    CHECK(wii_remix_attach(&presentation,&pictures)==&presentation);
    /* Without a picture the renderer shows the guest's own bytes, once. */
    CHECK(wii_remix_active());spy.delay_us=0;stock=shown.presents;
    spy.mode=IN_PLACE;
    seen=spy.frames;renderer.refuse_read=true;
    CHECK(scanout() && shown.presents==++stock && stock_shown() && spy.frames==seen);renderer.refuse_read=false;
    CHECK(guest_untouched() && count_of(stderr_text(),"\n")==2);
    /* Off while the core works: it is waited for, then destroyed, and the
     * capture stops. The extension is not touched again. */
    spy.delay_us=20000;CHECK(field() && wii_remix_pending());
    given=renderer.presents;const unsigned captures=renderer.captures;
    wii_remix_shutdown();spy.delay_us=0;
    CHECK(!wii_remix_pending() && !spy.busy && !spy.destroyed_busy && renderer.presents==given);
    CHECK(renderer.captures==captures+1 && !renderer.capture);
    unsigned reads=renderer.reads;
    CHECK(scanout() && scanout() && stock_shown() && renderer.reads==reads && renderer.captures==captures+1);
    /* On again in the same session, then the device is lost. */
    CHECK(wii_remix_activate_package("example-game-us",NULL,"/packages/example",NULL,0)==RRMX_STATUS_OK);
    CHECK(scanout() && renderer.captures==captures+2 && renderer.capture==1 && renderer.reads==reads+1);
    stock=shown.presents;spy.mode=DEVICE_LOSS;
    CHECK(scanout() && shown.presents==stock && !wii_remix_active());
    CHECK(!memcmp(renderer.output,renderer.argb,renderer.width*renderer.height*4u));
    CHECK(renderer.captures==captures+3 && !renderer.capture);
    CHECK(scanout() && shown.presents==stock+1 && stock_shown());
    CHECK(count_of(stderr_text(),"disabled after GPU device loss")==1);
    CHECK(!wii_remix_attach(NULL,NULL));
    raster_scale=1;spy.mode=IN_PLACE;
    CHECK(wii_remix_activate_package("example-game-us",NULL,"/packages/example",NULL,0)==RRMX_STATUS_OK);

    /* Another picture size: new dimensions, still no list. */
    set_scanout(16,4,32);
    CHECK(scanout());check_remixed();
    CHECK(spy.width==16 && spy.height==4 && spy.meta.width==16 && spy.meta.height==4 && !spy.meta.draw_count);
    CHECK(guest_untouched());
    /* The adapter installs nothing: the renderer tables are the same ones. */
    CHECK(gx.api==&api && gx.presentation==&presentation && !machine.gx_user && !gx.host_input);

    /* Device loss: one line, the context is destroyed, play continues. */
    const unsigned lines=count_of(stderr_text(),"\n"),presents=shown.presents;
    spy.mode=DEVICE_LOSS;
    CHECK(scanout() && shown.presents==presents+1 && stock_shown());
    CHECK(!wii_remix_active() && spy.destroys==3);
    CHECK(count_of(stderr_text(),"\n")==lines+1);
    CHECK(count_of(stderr_text(),"[wiillr_remix] Visual Remix disabled after GPU device loss. Running normally.\n")==2);
    const unsigned frames=spy.frames;
    CHECK(scanout() && shown.presents==presents+2 && stock_shown() && spy.frames==frames);
    CHECK(count_of(stderr_text(),"\n")==lines+1);

    /* A later activation starts clean; shutdown destroys the context. */
    CHECK(wii_remix_activate_package("example-game-us",NULL,"/packages/example",NULL,0)==RRMX_STATUS_OK);
    spy.mode=IN_PLACE;
    CHECK(scanout());check_remixed();
    wii_remix_shutdown();
    CHECK(!wii_remix_active() && spy.creates==4 && spy.destroys==4);
    CHECK(scanout() && stock_shown());
    /* The queue ahead of the core. */
    CHECK(wii_remix_attach(&presentation,&pictures)==&presentation);
    CHECK(wii_remix_activate_package("example-game-us",NULL,"/packages/example",NULL,0)==RRMX_STATUS_OK);
    check_read_ahead();
    CHECK(guest_untouched() && !wii_remix_attach(NULL,NULL));
    /* A core is linked here, so version text gains its tag. */
    char version[64];
    CHECK(!strcmp(wii_remix_format_build_version("0.1.2",version,sizeof version),"0.1.2+recording-1"));
    cpu_free(&cpu);
    fflush(stderr);
    if(failures){printf("%d check(s) failed\n",failures);return 1;}
    puts("remix scanout capture: frame, depth, overlay, renderer handoff, stand-down and device loss PASS");
    return 0;
}
