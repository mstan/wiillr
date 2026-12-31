/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Optional Visual Remix presentation adapter. Rules kept here
 * (docs/VISUAL_REMIX.md):
 *   - No dlopen / LoadLibrary, no search path, no environment variable.
 *   - Switched on only through wii_remix_activate_package(), which the trusted
 *     plugin "wiillr.visual_remix" calls for an enabled data-only package.
 *   - Presentation only. The scanout bytes are read, never written. Nothing
 *     here advances a device or is part of a save state.
 *   - With no remix package enabled: no probe, no log line, no allocation. */
#include "wiillr/remix.h"
#include "recomp_remix_api.h"
#include "vi/yuy2.h"
#include "remix_worker.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* A mismatched API fails the build instead of misbehaving at run time. */
typedef char wii_remix_requires_api_v1_0[
    (RECOMP_REMIX_API_VERSION_MAJOR==1u && RECOMP_REMIX_API_VERSION_MINOR==0u)?1:-1];

typedef struct {
    bool reading; /* begun, not lent yet: the core has not seen it */
    GcWiiNativePicture shown;
    const uint32_t* output;uint32_t width,height; /* the core's picture, or NULL */
    double cost; /* milliseconds to read, remix and present it */
} Job;

static struct {
    RrmxContext* context;
    /* The core may keep `frame` as its output until the next frame, so the
     * buffers are released only after the context is destroyed. */
    uint32_t* frame; /* a decoded scanout for the core, which may change it */
    uint32_t* base;  /* the scanout as decoded, to find changed pixels */
    float* flat;     /* depth 0 everywhere: a picture without 3D */
    uint8_t* yuy2;   /* packed YUY2 returned to the caller */
    size_t frame_capacity,base_capacity,flat_capacity,yuy2_capacity;
    /* Pictures not presented yet, oldest first: jobs[front] is with the core
     * unless it is still being read, the other one waits in the renderer. Until
     * the worker is done, only it uses the context, `flat`, jobs[front], `lost`
     * and `size_noted`. */
    Job jobs[2];
    unsigned front,queued;
    bool lost;    /* the core's GPU device is gone */
    bool capturing,resident_noted,size_noted,enhanced_noted;
} remix;

/* The renderer's picture extension, or NULL: then the scanout bytes are all
 * there is, and which display buffers have title margins is kept instead. */
static const GcWiiNativePictureApi* picture;
static struct {uint32_t address;bool used,margins;} views[4]; /* display buffers */
static unsigned next_view;
/* Whether pictures are read ahead of the core: then each is shown one field
 * later than it could be at best, and the core has that field too. Decided in
 * blocks of pictures, with a wide gap between going ahead and going back. */
static const double PACE_HEAVY=.6,PACE_LIGHT=.5; /* of a field, for one picture */
enum {PACE_BLOCK=60,PACE_LATE=PACE_BLOCK/4,PACE_LATE_BLOCKS=3,PACE_CALM_BLOCKS=10};
static struct {
    bool ahead;
    bool leaving; /* go back at the next field that need not wait for it */
    bool due;     /* the field after jobs[front] has begun */
    double period,field; /* milliseconds; the last field on the host clock */
    double last;         /* cost of the last picture presented */
    double cost;         /* of the pictures in this block */
    double read;         /* what one waited for read takes, smoothed */
    unsigned count,late; /* pictures in this block, and late ones */
    unsigned late_blocks,calm_blocks,calm_needed;
} pace;
static const GcWiiNativePresentationApi* service;
static GcWiiNativePresentationApi watched;

static void release_buffers(void) {
    free(remix.frame);free(remix.base);free(remix.flat);free(remix.yuy2);
    remix.frame=remix.base=NULL;remix.flat=NULL;remix.yuy2=NULL;
    remix.frame_capacity=remix.base_capacity=remix.flat_capacity=remix.yuy2_capacity=0;
}
void wii_remix_cancel(void) {
    if(!remix.queued)return;
    (void)wii_remix_worker_done(true);
    remix.queued=0;
}
static void drop_context(void) {
    wii_remix_cancel();
    wii_remix_worker_stop();
    /* Destroy the context BEFORE any host buffer it may still borrow. */
    RrmxContext* context=remix.context;
    remix.context=NULL;remix.lost=false;
    if(context)rrmx_api_destroy(context);
    release_buffers();
    if(remix.capturing && picture)picture->set_capture(0);
    remix.capturing=false;
    memset(&pace,0,sizeof pace);
    memset(views,0,sizeof views);next_view=0;
}
static void note_view(uint32_t address,bool margins) {
    const unsigned count=sizeof views/sizeof *views;
    address&=0x1fffffffu;
    unsigned n=0;
    while(n<count && !(views[n].used && views[n].address==address))++n;
    if(n==count) {
        if(!margins)return;
        n=next_view;next_view=(next_view+1)%count;
    }
    views[n].address=address;views[n].used=true;views[n].margins=margins;
}
static bool has_margins(uint32_t address) {
    for(unsigned n=0;n<sizeof views/sizeof *views;++n)
        if(views[n].used && views[n].address==(address&0x1fffffffu))return views[n].margins;
    return false;
}
/* The service checks the view; only one it accepted counts. */
static int watch_frame(uint32_t address,const GcWiiNativePresentationFrame* view) {
    const int accepted=service->set_frame(address,view);
    if(accepted && remix.context)note_view(address,view!=NULL);
    return accepted;
}
static int watch_filtered_frame(uint32_t address,const GcWiiNativePresentationFrame* view,uint32_t tint) {
    const int accepted=service->set_filtered_frame(address,view,tint);
    if(accepted && remix.context)note_view(address,view!=NULL);
    return accepted;
}
const GcWiiNativePresentationApi* wii_remix_attach(const GcWiiNativePresentationApi* api,
                                                   const GcWiiNativePictureApi* pictures) {
    wii_remix_cancel();
    memset(&pace,0,sizeof pace);
    remix.capturing=false;
    memset(views,0,sizeof views);next_view=0;
    service=api;picture=pictures;
    if(!api || pictures)return api;
    /* An ABI 1 table ends before set_filtered_frame. */
    const bool filtered=api->abi>=2u;
    memset(&watched,0,sizeof watched);
    memcpy(&watched,api,filtered?sizeof watched:offsetof(GcWiiNativePresentationApi,set_filtered_frame));
    if(api->set_frame)watched.set_frame=watch_frame;
    if(filtered && api->set_filtered_frame)watched.set_filtered_frame=watch_filtered_frame;
    return &watched;
}
static bool reserve(void** buffer,size_t* capacity,size_t bytes) {
    if(bytes<=*capacity)return true;
    void* grown=realloc(*buffer,bytes);
    if(!grown)return false;
    *buffer=grown;*capacity=bytes;
    return true;
}

int wii_remix_activate_package(const char* game_id,const char* display_name,
                               const char* package_root,char* error,size_t error_capacity) {
    wii_remix_shutdown();
    if(error && error_capacity)error[0]=0;
    if(!package_root || !*package_root) {
        if(error && error_capacity)snprintf(error,error_capacity,"missing remix package root");
        fprintf(stderr,"[wiillr_remix] package disabled: missing remix package root\n");
        return RRMX_STATUS_INVALID_ARGUMENT;
    }
    RrmxCreateDesc desc;
    memset(&desc,0,sizeof desc);
    desc.api_version=RECOMP_REMIX_API_VERSION;
    desc.mode=RECOMP_REMIX_MODE_3D;
    desc.preferred_backend=RRMX_BACKEND_AUTO;
    desc.engine="wiillr";
    desc.platform="wii";
    desc.game_id=game_id?game_id:"";
    desc.display_name=display_name && *display_name?display_name:desc.game_id;
    desc.package_root=package_root;
    desc.entry_file="remix.json";
    char local[256]="";
    RrmxContext* context=NULL;
    const RrmxStatus status=rrmx_api_create(&desc,&context,local,sizeof local);
    if(status!=RRMX_STATUS_OK || !context) {
        const char* message=local[0]?local:rrmx_api_status_message(status);
        if(context)rrmx_api_destroy(context);
        if(error && error_capacity)snprintf(error,error_capacity,"%s",message);
        /* Reached only with a remix package enabled. One line for the package. */
        if(status==RRMX_STATUS_PLATFORM_UNSUPPORTED || status==RRMX_STATUS_CORE_ABSENT)
            fprintf(stderr,"[wiillr_remix] %s Running normally.\n",message);
        else
            fprintf(stderr,"[wiillr_remix] package disabled: %s\n",message);
        return status==RRMX_STATUS_OK?(int)RRMX_STATUS_INVALID_ARGUMENT:(int)status;
    }
    remix.context=context;
    return RRMX_STATUS_OK;
}

bool wii_remix_active(void){return remix.context!=NULL;}
void wii_remix_note_resident(void) {
    if(!remix.context || remix.resident_noted)return;
    remix.resident_noted=true;
    fprintf(stderr,"[wiillr_remix] This build keeps the scanout on the GPU, so there is "
                   "no picture in memory to remix. Running normally.\n");
}

/* BT.601 studio range, the inverse of the scanout decode. */
static void encode_pair(uint32_t left,uint32_t right,uint8_t out[4]) {
    const int r0=(int)(left>>16&255),g0=(int)(left>>8&255),b0=(int)(left&255);
    const int r1=(int)(right>>16&255),g1=(int)(right>>8&255),b1=(int)(right&255);
    /* The two pixels share one chroma sample: use their mean color. */
    const int r=(r0+r1+1)/2,g=(g0+g1+1)/2,b=(b0+b1+1)/2;
    out[0]=(uint8_t)(((66*r0+129*g0+25*b0+128)>>8)+16);
    out[1]=(uint8_t)(((-38*r-74*g+112*b+128)>>8)+128);
    out[2]=(uint8_t)(((66*r1+129*g1+25*b1+128)>>8)+16);
    out[3]=(uint8_t)(((112*r-94*g-18*b+128)>>8)+128);
}
/* One scanout pixel: the mean of its scale by scale block. */
static uint32_t sample(const uint32_t* pixels,size_t stride,unsigned scale,uint32_t x,uint32_t y) {
    if(scale==1)return pixels[(size_t)y*stride+x]&0xffffffu;
    uint32_t r=0,g=0,b=0;
    for(unsigned row=0;row<scale;++row) {
        const uint32_t* in=pixels+((size_t)y*scale+row)*stride+(size_t)x*scale;
        for(unsigned column=0;column<scale;++column) {
            r+=in[column]>>16&255;g+=in[column]>>8&255;b+=in[column]&255;
        }
    }
    const uint32_t count=scale*scale,half=count/2;
    return (r+half)/count<<16|(g+half)/count<<8|(b+half)/count;
}
typedef struct {
    uint32_t width,height;
    uint32_t* pixels;        /* the picture, which the core may change */
    const float* depth;      /* width*height, or NULL for a picture without 3D */
    const uint32_t* overlay; /* width*height, or NULL */
} Input;
/* Hand a picture to the core. Returns its picture and size, or NULL to show
 * the normal one: nothing changed, a shape that does not fit, or no device. */
static const uint32_t* run_core(const Input* in,uint32_t* out_width,uint32_t* out_height) {
    RrmxContext* context=remix.context;
    const size_t pixels=(size_t)in->width*in->height;
    if(!in->depth && pixels*sizeof *remix.flat>remix.flat_capacity) {
        if(!reserve((void**)&remix.flat,&remix.flat_capacity,pixels*sizeof *remix.flat))return NULL;
        memset(remix.flat,0,remix.flat_capacity);
    }
    /* Everything here belongs to this picture, so nothing stale is kept. */
    RrmxFrame3D meta;
    memset(&meta,0,sizeof meta);
    meta.width=(int)in->width;meta.height=(int)in->height;
    meta.depth_01=in->depth?in->depth:remix.flat;
    meta.depth_stride_floats=in->width;
    meta.hud_mask_argb=in->overlay;
    rrmx_api_submit_frame_3d(context,&meta);
    if(!rrmx_api_on_frame_argb(context,in->pixels,in->width,(int)in->width,(int)in->height)) {
        const char* backend=rrmx_api_active_backend_name(context);
        if(backend && !strcmp(backend,"none"))remix.lost=true;
        return NULL;
    }
    const uint32_t* output=NULL;
    int width=0,height=0;
    if(!rrmx_api_get_output_frame_argb(context,&output,&width,&height,NULL) || !output ||
       width<=0 || height<=0 || width>RECOMP_REMIX_MAX_OUTPUT_DIM || height>RECOMP_REMIX_MAX_OUTPUT_DIM) {
        *out_width=in->width;*out_height=in->height;
        return in->pixels; /* The core changed the base frame in place. */
    }
    if((uint64_t)width*in->height!=(uint64_t)height*in->width) {
        if(!remix.size_noted) {
            remix.size_noted=true;
            fprintf(stderr,"[wiillr_remix] A %dx%d remix picture does not have the shape of the %ux%u "
                           "original and is not shown.\n",width,height,in->width,in->height);
        }
        return NULL;
    }
    *out_width=(uint32_t)width;*out_height=(uint32_t)height;
    return output;
}
/* The GPU device is gone. Drop the remix and keep presenting. */
static void drop_after_loss(void) {
    if(!remix.lost)return;
    drop_context();
    fprintf(stderr,"[wiillr_remix] Visual Remix disabled after GPU device loss. Running normally.\n");
}
static void work_on_picture(void) {
    Job* job=&remix.jobs[remix.front];
    const double began=wii_remix_worker_clock();
    const GcWiiNativePicture* shown=&job->shown;
    const bool scene=(shown->flags&GC_WII_NATIVE_PICTURE_SCENE)!=0 && shown->depth;
    const Input in={shown->width,shown->height,shown->argb,scene?shown->depth:NULL,scene?shown->overlay:NULL};
    job->output=run_core(&in,&job->width,&job->height);
    job->cost+=wii_remix_worker_clock()-began;
}
static bool present_read(const Job* job) {
    return picture->present(job->shown.argb,job->shown.width,job->shown.height,job->shown.width);
}
/* Take the oldest picture from the renderer and give it to the core. What was
 * lent before is gone then, so nothing may be with the core. */
static bool start_front(bool wait) {
    Job* job=&remix.jobs[remix.front];
    if(!remix.queued || !job->reading)return true;
    const double began=wii_remix_worker_clock();
    const int read=picture->finish_read(wait,&job->shown);
    if(!read)return true;
    job->reading=false;
    if(read<0 || !job->shown.argb || !job->shown.width || !job->shown.height){remix.queued=0;return false;}
    job->cost+=wii_remix_worker_clock()-began;
    /* Most of a read is the wait for the GPU, which is not seen here. */
    if(job->cost<pace.read)job->cost=pace.read;
    if(!remix.lost)wii_remix_worker_start(work_on_picture);
    return true;
}
/* Present the oldest picture, waiting for the core if need be, and give the
 * core the next one. The core's picture is borrowed only until then. */
static bool present_front(void) {
    if(!start_front(true))return false;
    (void)wii_remix_worker_done(true);
    Job* job=&remix.jobs[remix.front];
    const double began=wii_remix_worker_clock();
    /* Without a remix the picture is shown as it was read: the guest may have
     * begun to change the bytes it came from. */
    bool presented=(job->output && picture->present(job->output,job->width,job->height,job->width)) ||
        present_read(job);
    pace.last=job->cost+wii_remix_worker_clock()-began;
    pace.cost+=pace.last;++pace.count;
    remix.front^=1u;--remix.queued;pace.due=false;
    if(remix.lost && remix.queued) {
        /* No core for the last picture, but it still has its turn. */
        presented=start_front(true) && present_read(&remix.jobs[remix.front]) && presented;
        remix.queued=0;
    }
    drop_after_loss();
    return start_front(false) && presented;
}
static bool present_all(void) {
    while(remix.queued)if(!present_front())return false;
    return true;
}
static void next_block(void){pace.count=pace.late=0;pace.cost=0;}
/* Go ahead when a quarter of the pictures made the game late, three blocks running.
 * The game needs its own part of the field, so a picture need not fill it to make
 * the game late. A light one is not blamed: reading ahead would only delay it.
 * Go back when for some seconds the pictures were light, and
 * ask for twice as long the next time, so that a borderline load stays put. */
static void judge_pace(double period_seconds) {
    const double now=wii_remix_worker_clock(),passed=now-pace.field,period=period_seconds*1000.;
    pace.field=now;
    if(period!=pace.period) {
        pace.period=period;
        pace.late_blocks=pace.calm_blocks=0;next_block();return;
    }
    if(!pace.ahead && passed>period*1.1 && pace.last>period*PACE_HEAVY)++pace.late;
    if(period<=0 || pace.count<PACE_BLOCK)return;
    if(!pace.ahead) {
        pace.late_blocks=pace.late>=PACE_LATE?pace.late_blocks+1:0;
        if(pace.late_blocks>=PACE_LATE_BLOCKS) {
            pace.ahead=true;pace.late_blocks=pace.calm_blocks=0;
            pace.calm_needed=pace.calm_needed?pace.calm_needed*2:PACE_CALM_BLOCKS;
        }
    }else {
        pace.calm_blocks=pace.cost<period*PACE_LIGHT*pace.count?pace.calm_blocks+1:0;
        pace.leaving=pace.calm_blocks>=pace.calm_needed;
    }
    next_block();
}
bool wii_remix_pending(void){return remix.queued!=0;}
bool wii_remix_service(bool wait) {
    if(!remix.queued)return true;
    if(remix.jobs[remix.front].reading && !start_front(false))return false;
    if(remix.jobs[remix.front].reading || (pace.ahead && !pace.due))return true;
    if(!wii_remix_worker_done(false) && (pace.ahead || !wait))return true;
    return present_front();
}
bool wii_remix_field(double period_seconds) {
    if(!remix.context || !picture)return true;
    /* The core still has one picture and another waits: there is no room for
     * the picture of this field before the first is shown. */
    if(remix.queued>1 && !present_front())return false;
    /* The renderer reads one picture at a time. */
    if(!start_front(true))return false;
    if(pace.ahead && (period_seconds<=0 || (pace.leaving && (!remix.queued || wii_remix_worker_done(false)))))
        pace.ahead=pace.leaving=false;
    if(!pace.ahead && !present_all())return false;
    judge_pace(period_seconds);
    pace.due=true;
    return true;
}
/* The whole picture the renderer is about to show, at its own size. The core
 * works on it while the game goes on; wii_remix_service() presents it. */
static WiiRemixResult remix_picture(const uint8_t* yuy2,uint32_t width,uint32_t height,
                                    uint32_t stride,uint32_t address) {
    const double began=wii_remix_worker_clock();
    /* Depth belongs to display copies made from here on. */
    if(!remix.capturing)remix.capturing=picture->set_capture(1)!=0;
    Job* job=&remix.jobs[remix.front^(remix.queued?1u:0u)];
    memset(job,0,sizeof *job);
    GcWiiNativePicture* shown=&job->shown;
    if(!(pace.ahead?picture->begin_read(address,yuy2,width,height,stride):
         picture->read(address,yuy2,width,height,stride,shown) && shown->argb && shown->width && shown->height)) {
        /* The caller shows this one now, so the one before must be out. */
        (void)present_all();
        return WII_REMIX_NORMAL;
    }
    job->cost=wii_remix_worker_clock()-began;
    job->reading=pace.ahead;
    if(!remix.queued++)pace.due=false;
    if(!job->reading) {
        pace.read+=(job->cost-pace.read)/16;
        wii_remix_worker_start(work_on_picture);
    }
    return WII_REMIX_PRESENTED;
}

WiiRemixResult wii_remix_scanout(const uint8_t* yuy2,uint32_t width,uint32_t height,uint32_t stride,
                                 uint32_t xfb_address,bool enhanced,const uint8_t** replacement) {
    if(!remix.context)return WII_REMIX_NORMAL;
    if(!yuy2 || !width || !height || (width&1u) || width>1024 || height>1024 || stride<width*2u)
        return WII_REMIX_NORMAL;
    if(picture)return remix_picture(yuy2,width,height,stride,xfb_address);
    /* Only the console-size bytes are in reach. Never trade a better picture
     * for a remixed one of a lower resolution. */
    if(enhanced || has_margins(xfb_address)) {
        if(!remix.enhanced_noted) {
            remix.enhanced_noted=true;
            fprintf(stderr,"[wiillr_remix] This graphics service cannot remix a widescreen or higher "
                           "resolution picture. Showing it unremixed.\n");
        }
        return WII_REMIX_NORMAL;
    }
    const size_t pixels=(size_t)width*height;
    if(!reserve((void**)&remix.frame,&remix.frame_capacity,pixels*sizeof *remix.frame) ||
       !reserve((void**)&remix.base,&remix.base_capacity,pixels*sizeof *remix.base) ||
       !reserve((void**)&remix.yuy2,&remix.yuy2_capacity,pixels*2))return WII_REMIX_NORMAL;
    for(uint32_t y=0;y<height;++y) {
        const uint8_t* row=yuy2+(size_t)y*stride;
        uint32_t* out=remix.base+(size_t)y*width;
        for(uint32_t x=0;x<width;x+=2) {
            u8 even[3],odd[3];
            gcn_yuy2_pair_to_rgb(row+x*2u,even,odd);
            out[x]=0xff000000u|(uint32_t)even[0]<<16|(uint32_t)even[1]<<8|even[2];
            out[x+1]=0xff000000u|(uint32_t)odd[0]<<16|(uint32_t)odd[1]<<8|odd[2];
        }
    }
    memcpy(remix.frame,remix.base,pixels*sizeof *remix.frame);
    const Input in={width,height,remix.frame,NULL,NULL};
    uint32_t out_width=0,out_height=0;
    const uint32_t* output=run_core(&in,&out_width,&out_height);
    if(!output) {
        drop_after_loss();
        return WII_REMIX_NORMAL;
    }
    if(out_width%width) {
        if(!remix.size_noted) {
            remix.size_noted=true;
            fprintf(stderr,"[wiillr_remix] A %ux%u remix picture does not fit the %ux%u scanout. "
                           "Showing the normal picture.\n",out_width,out_height,width,height);
        }
        return WII_REMIX_NORMAL;
    }
    /* This service takes a console-size scanout. A picture that is a whole
     * number of times larger is averaged down to it. */
    const unsigned scale=out_width/width;
    for(uint32_t y=0;y<height;++y) {
        uint8_t* out=remix.yuy2+(size_t)y*width*2u;
        const uint8_t* original=yuy2+(size_t)y*stride;
        const uint32_t* base=remix.base+(size_t)y*width;
        for(uint32_t x=0;x<width;x+=2) {
            const uint32_t even=sample(output,out_width,scale,x,y);
            const uint32_t odd=sample(output,out_width,scale,x+1,y);
            /* A pair the core left alone keeps its original bytes exactly. */
            if(even==(base[x]&0xffffffu) && odd==(base[x+1]&0xffffffu))
                memcpy(out+x*2u,original+x*2u,4);
            else encode_pair(even,odd,out+x*2u);
        }
    }
    *replacement=remix.yuy2;
    return WII_REMIX_REPLACED;
}

const char* wii_remix_format_build_version(const char* base,char* out,size_t capacity) {
    RrmxBuildInfo info;
    memset(&info,0,sizeof info);
    rrmx_api_get_build_info(&info);
    if(!info.core_present || !info.version_tag || !info.version_tag[0] || !out || !capacity)
        return base;
    snprintf(out,capacity,"%s+%s",base && *base?base:"dev",info.version_tag);
    return out;
}

void wii_remix_shutdown(void) {
    drop_context();
    remix.resident_noted=remix.size_noted=remix.enhanced_noted=false;
}
