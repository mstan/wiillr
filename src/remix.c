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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* A mismatched API fails the build instead of misbehaving at run time. */
typedef char wii_remix_requires_api_v1_0[
    (RECOMP_REMIX_API_VERSION_MAJOR==1u && RECOMP_REMIX_API_VERSION_MINOR==0u)?1:-1];

static struct {
    RrmxContext* context;
    /* The core may keep `frame` as its output until the next frame, so the
     * buffers are released only after the context is destroyed. */
    uint32_t* frame; /* the picture given to the core, which may change it */
    uint32_t* base;  /* the same picture as decoded, to find changed pixels */
    uint8_t* shown;  /* packed YUY2 returned to the caller */
    size_t pixel_capacity,shown_capacity;
    unsigned hold;
    bool enhanced_noted,resident_noted,size_noted;
} remix;

static void release_buffers(void) {
    free(remix.frame);free(remix.base);free(remix.shown);
    remix.frame=remix.base=NULL;remix.shown=NULL;
    remix.pixel_capacity=remix.shown_capacity=0;
}
static bool reserve(uint32_t width,uint32_t height) {
    const size_t pixels=(size_t)width*height;
    if(pixels>remix.pixel_capacity) {
        uint32_t* frame=realloc(remix.frame,pixels*sizeof *frame);
        if(frame)remix.frame=frame;
        uint32_t* base=realloc(remix.base,pixels*sizeof *base);
        if(base)remix.base=base;
        if(!frame || !base)return false;
        remix.pixel_capacity=pixels;
    }
    if(pixels*2>remix.shown_capacity) {
        uint8_t* shown=realloc(remix.shown,pixels*2);
        if(!shown)return false;
        remix.shown=shown;remix.shown_capacity=pixels*2;
    }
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
    /* The first scanout is shown as it is, so the renderer can say whether it
     * shows its own larger picture. */
    remix.hold=1;
    return RRMX_STATUS_OK;
}

bool wii_remix_active(void){return remix.context!=NULL;}
void wii_remix_recheck(void){if(remix.context)remix.hold=1;}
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
/* One scanout pixel of a picture that is `scale` times larger: the mean of
 * its scale*scale block. */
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

const uint8_t* wii_remix_scanout(const uint8_t* yuy2,uint32_t width,uint32_t height,
                                 uint32_t stride,bool enhanced) {
    RrmxContext* context=remix.context;
    if(!context)return NULL;
    if(remix.hold) {--remix.hold;return NULL;}
    if(enhanced) {
        if(!remix.enhanced_noted) {
            remix.enhanced_noted=true;
            fprintf(stderr,"[wiillr_remix] The renderer is showing its own larger picture "
                           "(title margins or a higher internal resolution). The remix works on "
                           "the console scanout only. Running normally.\n");
        }
        return NULL;
    }
    if(!yuy2 || !width || !height || (width&1u) || width>1024 || height>1024 ||
       stride<width*2u || !reserve(width,height))return NULL;
    for(uint32_t y=0;y<height;++y) {
        const uint8_t* row=yuy2+(size_t)y*stride;
        uint32_t* out=remix.base+(size_t)y*width;
        for(uint32_t x=0;x<width;x+=2) {
            u8 left[3],right[3];
            gcn_yuy2_pair_to_rgb(row+x*2u,left,right);
            out[x]=0xff000000u|(uint32_t)left[0]<<16|(uint32_t)left[1]<<8|left[2];
            out[x+1]=0xff000000u|(uint32_t)right[0]<<16|(uint32_t)right[1]<<8|right[2];
        }
    }
    memcpy(remix.frame,remix.base,(size_t)width*height*sizeof *remix.frame);
    /* Frame only: the size and an empty draw list, so nothing stale is kept. */
    RrmxFrame3D meta;
    memset(&meta,0,sizeof meta);
    meta.width=(int)width;meta.height=(int)height;
    rrmx_api_submit_frame_3d(context,&meta);
    if(!rrmx_api_on_frame_argb(context,remix.frame,width,(int)width,(int)height)) {
        const char* backend=rrmx_api_active_backend_name(context);
        if(backend && !strcmp(backend,"none")) {
            /* The GPU device is gone. Drop the remix and keep presenting. */
            remix.context=NULL;
            rrmx_api_destroy(context);
            release_buffers();
            fprintf(stderr,"[wiillr_remix] Visual Remix disabled after GPU device loss. Running normally.\n");
        }
        return NULL;
    }
    const uint32_t* pixels=NULL;
    int out_width=0,out_height=0;
    unsigned scale=1;
    size_t out_stride=width;
    if(rrmx_api_get_output_frame_argb(context,&pixels,&out_width,&out_height,NULL) && pixels &&
       out_width>0 && out_height>0 && out_width<=RECOMP_REMIX_MAX_OUTPUT_DIM &&
       out_height<=RECOMP_REMIX_MAX_OUTPUT_DIM) {
        /* The renderer takes a console-size scanout. A picture that is a whole
         * number of times larger is averaged down to it. */
        const uint32_t w=(uint32_t)out_width,h=(uint32_t)out_height;
        if(w%width || h%height || w/width!=h/height) {
            if(!remix.size_noted) {
                remix.size_noted=true;
                fprintf(stderr,"[wiillr_remix] A %dx%d remix picture does not fit the %ux%u "
                               "scanout. Showing the normal picture.\n",out_width,out_height,width,height);
            }
            return NULL;
        }
        scale=w/width;out_stride=w;
    } else pixels=remix.frame; /* The core changed the base frame in place. */
    for(uint32_t y=0;y<height;++y) {
        const uint8_t* original=yuy2+(size_t)y*stride;
        const uint32_t* base=remix.base+(size_t)y*width;
        uint8_t* out=remix.shown+(size_t)y*width*2u;
        for(uint32_t x=0;x<width;x+=2) {
            const uint32_t left=sample(pixels,out_stride,scale,x,y);
            const uint32_t right=sample(pixels,out_stride,scale,x+1,y);
            /* A pair the core left alone keeps its original bytes exactly. */
            if(left==(base[x]&0xffffffu) && right==(base[x+1]&0xffffffu))
                memcpy(out+x*2u,original+x*2u,4);
            else encode_pair(left,right,out+x*2u);
        }
    }
    return remix.shown;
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
    /* Destroy the context BEFORE any host buffer it may still borrow. */
    RrmxContext* context=remix.context;
    remix.context=NULL;
    if(context)rrmx_api_destroy(context);
    release_buffers();
    remix.hold=0;
    remix.enhanced_noted=remix.resident_noted=remix.size_noted=false;
}
