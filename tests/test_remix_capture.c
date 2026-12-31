/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What the Visual Remix adapter hands a core, and what the renderer is given
 * afterwards, through the real wii_gx_tick scanout path. The core here is a
 * recording one defined in this file; the renderer is a recording table. No
 * window, GPU or original input is used. */
#include "wiillr/gx.h"
#include "wiillr/remix.h"
#include "recomp_remix_api.h"
#include "vi/vi.h"
#include "vi/yuy2.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
    int width,height;
    size_t stride;
    uint32_t input[MAX_PIXELS],output[MAX_PIXELS*4];
    int output_width,output_height;
    bool lost,meta_pending;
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
void rrmx_api_destroy(RrmxContext* context){if(context==&spy.context)++spy.destroys;}
void rrmx_api_submit_layers_2d(RrmxContext* c,const RrmxLayer2D* l,size_t n){(void)c;(void)l;(void)n;++spy.lists_2d;}
void rrmx_api_submit_sprites_2d(RrmxContext* c,const RrmxSprite2D* s,size_t n){(void)c;(void)s;(void)n;++spy.lists_2d;}
void rrmx_api_submit_frame_3d(RrmxContext* context,const RrmxFrame3D* frame) {
    (void)context;++spy.metas;spy.meta=*frame;spy.meta_pending=true;
}
/* The color a changed pixel is given. */
/* A block of whole pairs that share a color, and one lone pixel. */
static uint32_t remixed(uint32_t x,uint32_t y){x>>=1;return 0xff000000u|((x*37u+y*11u)&255u)<<16|(200u-(y&63u))<<8|((x*5u^y)&255u);}
static bool changed_pixel(uint32_t x,uint32_t y){return (x>=8 && x<14 && y>=1 && y<3) || (x==3 && y==3);}
bool rrmx_api_on_frame_argb(RrmxContext* context,uint32_t* pixels,size_t stride,int width,int height) {
    (void)context;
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
static bool scanout(void) {
    ++machine.fields;cpu.cycles+=WII_GX_SERVICE_PERIOD;
    return wii_gx_tick(&gx);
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

int main(int argc,char** argv) {
    if(argc!=2 || snprintf(log_path,sizeof log_path,"%s/wii_remix_capture_stderr.txt",argv[1])>=(int)sizeof log_path)return 2;
    if(!freopen(log_path,"w",stderr))return 2;
    CHECK(cpu_init(&cpu));wii_machine_init(&machine,&cpu);
    static const GcnllrNativeGxApi api={.status=status,.present=present};
    static const GcWiiNativePresentationApi presentation={.abi=GC_WII_NATIVE_PRESENTATION_ABI,
        .set_frame=set_frame,.select_source=select_source,.set_filtered_frame=set_filtered_frame};
    gx=(WiiGx){.api=&api,.presentation=&presentation,.machine=&machine,.cpu=&cpu,.scripted_input=true};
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
    /* Frame only: the size and nothing else, so no list can go stale. */
    CHECK(spy.meta.width==(int)width && spy.meta.height==(int)height && !spy.meta.draws && !spy.meta.draw_count);
    CHECK(!spy.meta.depth_01 && !spy.meta.depth_stride_floats && !spy.meta.view_matrix_4x4 &&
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
    CHECK(count_of(stderr_text(),"\n")==1 && count_of(stderr_text(),"does not fit")==1);

    /* A title that draws margins beside the scanout hands them to the
     * presentation service. The watched service passes every call on, and the
     * remix works on the whole wide picture, squeezed into one scanout. */
    const GcWiiNativePresentationApi* watched=wii_remix_watch_presentation(&presentation);
    CHECK(watched && watched!=&presentation && watched->abi==presentation.abi);
    CHECK(watched->select_source==presentation.select_source && !watched->read_rgba);
    enum {VIEW=24,STOCK=16,ROWS=4,WIDE=48}; /* 32 * 24/16 */
    static u8 rgba[VIEW*ROWS*4];
    for(u32 n=0;n<VIEW*ROWS;++n) {
        const u32 column=n%VIEW;
        rgba[n*4]=(u8)(column*8);rgba[n*4+1]=(u8)(n/VIEW*40);rgba[n*4+2]=200;
        rgba[n*4+3]=column==0?0:255; /* the outer column is not drawn */
    }
    const GcWiiNativePresentationFrame view={rgba,VIEW,ROWS,STOCK,sizeof rgba};
    CHECK(watched->set_filtered_frame(0x80000000u|XFB,&view,0xff80ffffu)==1);
    CHECK(shown.filtered==1 && shown.view==&view && shown.view_address==(0x80000000u|XFB) && shown.view_tint==0xff80ffffu);
    u32 view_width=0;
    spy.mode=IN_PLACE;
    const u8* wide=wii_remix_scanout(cpu.ram+XFB,width,height,stride,0x80000000u|XFB,&view_width);
    CHECK(wide && view_width==WIDE && spy.width==WIDE && spy.height==(int)height);
    CHECK(spy.meta.width==WIDE && spy.meta.height==(int)height);
    for(u32 y=0;y<height;++y)for(u32 x=0;x<WIDE;++x) {
        /* 8 margin pixels at each side stand for 4 columns of the view. */
        uint32_t want=0xff000000u;
        if(x>=8 && x<8+width)want=decoded(cpu.ram+XFB,stride,x-8,y);
        else if(x/2)want|=(x/2*8u)<<16|(y/2*40u)<<8|(200u*128u+127u)/255u;
        CHECK(spy.input[y*WIDE+x]==want);
    }
    if(wide)for(u32 y=0;y<height;++y)for(u32 x=0;x<width;x+=2) {
        /* Luma of the area each shown pixel covers: 1.5 columns. */
        for(u32 n=0;n<2;++n) {
            const u32 half=(x+n)*3; /* in half columns */
            double sum=0;
            for(u32 k=0;k<3;++k) {
                const u32 c=(half+k)/2;
                const uint32_t p=changed_pixel(c,y)?remixed(c,y):spy.input[y*WIDE+c];
                sum+=(66*(int)(p>>16&255)+129*(int)(p>>8&255)+25*(int)(p&255))/256.0+16;
            }
            CHECK(abs((int)wide[y*width*2u+(x+n)*2u]-(int)(sum/3+0.5))<=1);
        }
    }
    /* Only the buffer the margins were drawn for has them. */
    CHECK(wii_remix_scanout(cpu.ram+XFB,width,height,stride,XFB+0x100000u,&view_width) &&
          view_width==width && spy.width==(int)width);
    /* The title's stock view, a refused view and a gone service have none. */
    CHECK(watched->set_frame(XFB,NULL)==1 && shown.frames==1);
    CHECK(wii_remix_scanout(cpu.ram+XFB,width,height,stride,XFB,&view_width) && view_width==width);
    shown.refuse=true;CHECK(watched->set_frame(XFB,&view)==0);shown.refuse=false;
    CHECK(wii_remix_scanout(cpu.ram+XFB,width,height,stride,XFB,&view_width) && view_width==width);
    CHECK(watched->set_frame(XFB,&view)==1);
    CHECK(wii_remix_scanout(cpu.ram+XFB,width,height,stride,XFB,&view_width) && view_width==WIDE);
    CHECK(!wii_remix_watch_presentation(NULL));
    CHECK(wii_remix_scanout(cpu.ram+XFB,width,height,stride,XFB,&view_width) && view_width==width);
    CHECK(guest_untouched() && count_of(stderr_text(),"\n")==1);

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
    CHECK(!wii_remix_active() && spy.destroys==1);
    CHECK(count_of(stderr_text(),"\n")==lines+1);
    CHECK(count_of(stderr_text(),"[wiillr_remix] Visual Remix disabled after GPU device loss. Running normally.\n")==1);
    const unsigned frames=spy.frames;
    CHECK(scanout() && shown.presents==presents+2 && stock_shown() && spy.frames==frames);
    CHECK(count_of(stderr_text(),"\n")==lines+1);

    /* A later activation starts clean; shutdown destroys the context. */
    CHECK(wii_remix_activate_package("example-game-us",NULL,"/packages/example",NULL,0)==RRMX_STATUS_OK);
    spy.mode=IN_PLACE;
    CHECK(scanout());check_remixed();
    wii_remix_shutdown();
    CHECK(!wii_remix_active() && spy.creates==2 && spy.destroys==2);
    CHECK(scanout() && stock_shown());
    /* A core is linked here, so version text gains its tag. */
    char version[64];
    CHECK(!strcmp(wii_remix_format_build_version("0.1.2",version,sizeof version),"0.1.2+recording-1"));
    cpu_free(&cpu);
    fflush(stderr);
    if(failures){printf("%d check(s) failed\n",failures);return 1;}
    puts("remix scanout capture: frame, renderer handoff, title margins and device loss PASS");
    return 0;
}
