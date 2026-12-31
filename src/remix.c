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
    bool resident_noted,size_noted;
} remix;

/* The view a title drew for one display buffer: the original picture's width
 * (stock_width) in the middle, margins at both sides. */
typedef struct {
    uint32_t address,width,height,stock_width,tint;
    uint8_t* rgba;
    size_t capacity;
} Margins;
static Margins margins[4]; /* one for each display buffer in use */
static unsigned next_margins;
static const GcWiiNativePresentationApi* service;
static GcWiiNativePresentationApi watched;

static void release_buffers(void) {
    free(remix.frame);free(remix.base);free(remix.shown);
    remix.frame=remix.base=NULL;remix.shown=NULL;
    remix.pixel_capacity=remix.shown_capacity=0;
}
static void release_margins(void) {
    for(size_t n=0;n<sizeof margins/sizeof *margins;++n)free(margins[n].rgba);
    memset(margins,0,sizeof margins);next_margins=0;
}
static void keep_margins(uint32_t address,const GcWiiNativePresentationFrame* view,uint32_t tint) {
    const size_t count=sizeof margins/sizeof *margins;
    address&=0x1fffffffu;
    Margins* slot=NULL;
    for(size_t n=0;n<count && !slot;++n)if(margins[n].rgba && margins[n].address==address)slot=margins+n;
    if(!view){if(slot)slot->width=0;return;}
    if(!slot){slot=margins+next_margins;next_margins=(next_margins+1)%count;}
    slot->width=0;
    if(view->bytes>slot->capacity) {
        uint8_t* rgba=realloc(slot->rgba,view->bytes);
        if(!rgba)return;
        slot->rgba=rgba;slot->capacity=view->bytes;
    }
    memcpy(slot->rgba,view->rgba,view->bytes);
    slot->address=address;slot->height=view->height;slot->stock_width=view->stock_width;
    slot->tint=tint;slot->width=view->width;
}
/* The service checks the view; only one it accepted is kept. */
static int watch_frame(uint32_t address,const GcWiiNativePresentationFrame* view) {
    const int accepted=service->set_frame(address,view);
    if(accepted && remix.context)keep_margins(address,view,0xffffffffu);
    return accepted;
}
static int watch_filtered_frame(uint32_t address,const GcWiiNativePresentationFrame* view,uint32_t tint) {
    const int accepted=service->set_filtered_frame(address,view,tint);
    if(accepted && remix.context)keep_margins(address,view,tint);
    return accepted;
}
const GcWiiNativePresentationApi* wii_remix_watch_presentation(const GcWiiNativePresentationApi* api) {
    release_margins();
    service=api;
    if(!api)return NULL;
    /* An ABI 1 table ends before set_filtered_frame. */
    const bool filtered=api->abi>=2u;
    memset(&watched,0,sizeof watched);
    memcpy(&watched,api,filtered?sizeof watched:offsetof(GcWiiNativePresentationApi,set_filtered_frame));
    if(api->set_frame)watched.set_frame=watch_frame;
    if(filtered && api->set_filtered_frame)watched.set_filtered_frame=watch_filtered_frame;
    return &watched;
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
/* One scanout pixel: the mean of the columns first..last of `scale` rows. */
static uint32_t sample(const uint32_t* pixels,size_t stride,unsigned scale,
                       uint32_t first,uint32_t last,uint32_t y) {
    if(scale==1 && first==last)return pixels[(size_t)y*stride+first]&0xffffffu;
    uint32_t r=0,g=0,b=0;
    for(unsigned row=0;row<scale;++row) {
        const uint32_t* in=pixels+((size_t)y*scale+row)*stride;
        for(uint32_t column=first;column<=last;++column) {
            r+=in[column]>>16&255;g+=in[column]>>8&255;b+=in[column]&255;
        }
    }
    const uint32_t count=scale*(last-first+1),half=count/2;
    return (r+half)/count<<16|(g+half)/count<<8|(b+half)/count;
}
/* The same for a view wider than the scanout: x covers a share of `wide`
 * columns, and a column on the edge counts for the part that is covered. */
static uint32_t squeeze(const uint32_t* pixels,size_t stride,unsigned scale,
                        uint32_t wide,uint32_t width,uint32_t x,uint32_t y) {
    const uint64_t begin=(uint64_t)x*wide,end=begin+wide; /* in 1/width columns */
    uint64_t r=0,g=0,b=0;
    for(uint64_t column=begin/width;column*width<end;++column) {
        const uint64_t low=column*width>begin?column*width:begin;
        const uint64_t high=(column+1)*width<end?(column+1)*width:end;
        for(unsigned row=0;row<scale;++row) {
            const uint32_t pixel=pixels[((size_t)y*scale+row)*stride+column];
            r+=(high-low)*(pixel>>16&255);g+=(high-low)*(pixel>>8&255);b+=(high-low)*(pixel&255);
        }
    }
    const uint64_t count=(uint64_t)wide*scale,half=count/2;
    return (uint32_t)((r+half)/count<<16|(g+half)/count<<8|(b+half)/count);
}
static const Margins* margins_for(uint32_t address,uint32_t width,uint32_t* view_width) {
    address&=0x1fffffffu;
    for(size_t n=0;n<sizeof margins/sizeof *margins;++n) {
        const Margins* m=margins+n;
        if(!m->width || m->address!=address)continue;
        /* The renderer's own size for this view. */
        const uint32_t wide=((uint32_t)((uint64_t)width*m->width/m->stock_width)+1u)&~1u;
        if(wide<=width || wide>4096)return NULL;
        *view_width=wide;return m;
    }
    return NULL;
}
/* Margin pixels are looked up as the renderer does it: nearest, with the
 * title's tint, and black where the title drew nothing. */
static void fill_margins(const Margins* m,uint32_t* out,uint32_t wide,uint32_t width,uint32_t height) {
    const uint32_t left=(wide-width)/2;
    const uint32_t tint[3]={m->tint&255,m->tint>>8&255,m->tint>>16&255};
    for(uint32_t y=0;y<height;++y) {
        const uint8_t* row=m->rgba+(size_t)(y*m->height/height)*m->width*4u;
        for(uint32_t x=0;x<wide;++x) {
            if(x==left)x+=width; /* the scanout itself */
            if(x>=wide)break;
            const int64_t at=2*((int64_t)x-left)+1; /* half pixels from the scanout */
            const int64_t scaled=at*m->stock_width,unit=2*(int64_t)width;
            int64_t column=(scaled>=0?scaled/unit:-((-scaled+unit-1)/unit))+(m->width-m->stock_width)/2;
            if(column<0)column=0;
            if(column>=m->width)column=m->width-1;
            const uint8_t* p=row+column*4;
            uint32_t color=0;
            if(p[3])color=(p[0]*tint[0]+127)/255<<16|(p[1]*tint[1]+127)/255<<8|(p[2]*tint[2]+127)/255;
            out[(size_t)y*wide+x]=0xff000000u|color;
        }
    }
}

const uint8_t* wii_remix_scanout(const uint8_t* yuy2,uint32_t width,uint32_t height,
                                 uint32_t stride,uint32_t xfb_address,uint32_t* view_width) {
    RrmxContext* context=remix.context;
    if(!context)return NULL;
    uint32_t wide=width;
    if(!yuy2 || !width || !height || (width&1u) || width>1024 || height>1024 || stride<width*2u)return NULL;
    const Margins* sides=margins_for(xfb_address,width,&wide);
    if(!reserve(wide,height))return NULL;
    const uint32_t left=(wide-width)/2;
    for(uint32_t y=0;y<height;++y) {
        const uint8_t* row=yuy2+(size_t)y*stride;
        uint32_t* out=remix.base+(size_t)y*wide+left;
        for(uint32_t x=0;x<width;x+=2) {
            u8 even[3],odd[3];
            gcn_yuy2_pair_to_rgb(row+x*2u,even,odd);
            out[x]=0xff000000u|(uint32_t)even[0]<<16|(uint32_t)even[1]<<8|even[2];
            out[x+1]=0xff000000u|(uint32_t)odd[0]<<16|(uint32_t)odd[1]<<8|odd[2];
        }
    }
    if(sides)fill_margins(sides,remix.base,wide,width,height);
    memcpy(remix.frame,remix.base,(size_t)wide*height*sizeof *remix.frame);
    /* Frame only: the size and an empty draw list, so nothing stale is kept. */
    RrmxFrame3D meta;
    memset(&meta,0,sizeof meta);
    meta.width=(int)wide;meta.height=(int)height;
    rrmx_api_submit_frame_3d(context,&meta);
    if(!rrmx_api_on_frame_argb(context,remix.frame,wide,(int)wide,(int)height)) {
        const char* backend=rrmx_api_active_backend_name(context);
        if(backend && !strcmp(backend,"none")) {
            /* The GPU device is gone. Drop the remix and keep presenting. */
            remix.context=NULL;
            rrmx_api_destroy(context);
            release_buffers();release_margins();
            fprintf(stderr,"[wiillr_remix] Visual Remix disabled after GPU device loss. Running normally.\n");
        }
        return NULL;
    }
    const uint32_t* pixels=NULL;
    int out_width=0,out_height=0;
    unsigned scale=1;
    size_t out_stride=wide;
    if(rrmx_api_get_output_frame_argb(context,&pixels,&out_width,&out_height,NULL) && pixels &&
       out_width>0 && out_height>0 && out_width<=RECOMP_REMIX_MAX_OUTPUT_DIM &&
       out_height<=RECOMP_REMIX_MAX_OUTPUT_DIM) {
        /* The renderer takes a console-size scanout. A picture that is a whole
         * number of times larger is averaged down to it. */
        const uint32_t w=(uint32_t)out_width,h=(uint32_t)out_height;
        if(w%wide || h%height || w/wide!=h/height) {
            if(!remix.size_noted) {
                remix.size_noted=true;
                fprintf(stderr,"[wiillr_remix] A %dx%d remix picture does not fit the %ux%u "
                               "scanout. Showing the normal picture.\n",out_width,out_height,wide,height);
            }
            return NULL;
        }
        scale=w/wide;out_stride=w;
    } else pixels=remix.frame; /* The core changed the base frame in place. */
    for(uint32_t y=0;y<height;++y) {
        uint8_t* out=remix.shown+(size_t)y*width*2u;
        if(wide!=width) {
            for(uint32_t x=0;x<width;x+=2)
                encode_pair(squeeze(pixels,out_stride,scale,wide*scale,width,x,y),
                            squeeze(pixels,out_stride,scale,wide*scale,width,x+1,y),out+x*2u);
            continue;
        }
        const uint8_t* original=yuy2+(size_t)y*stride;
        const uint32_t* base=remix.base+(size_t)y*width;
        for(uint32_t x=0;x<width;x+=2) {
            const uint32_t even=sample(pixels,out_stride,scale,x*scale,x*scale+scale-1,y);
            const uint32_t odd=sample(pixels,out_stride,scale,(x+1)*scale,(x+1)*scale+scale-1,y);
            /* A pair the core left alone keeps its original bytes exactly. */
            if(even==(base[x]&0xffffffu) && odd==(base[x+1]&0xffffffu))
                memcpy(out+x*2u,original+x*2u,4);
            else encode_pair(even,odd,out+x*2u);
        }
    }
    if(view_width)*view_width=wide;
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
    release_buffers();release_margins();
    remix.resident_noted=remix.size_noted=false;
}
