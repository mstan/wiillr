/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The Visual Remix adapter (src/remix.c) against a real recomp-remix-api
 * implementation.
 *   WII_REMIX_TEST_CORE=0  public stub (what a default opted-in build links)
 *   WII_REMIX_TEST_CORE=1  public sample core
 *   WII_REMIX_TEST_CORE=2  a core supplied through RECOMP_REMIX_CORE_DIR */
#include "wiillr/remix.h"
#include "recomp_remix_api.h"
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

enum {W=64,H=48,STRIDE=W*2+16,BYTES=STRIDE*(H-1)+W*2};
static uint8_t picture[BYTES],original[BYTES];
static void make_picture(void) {
    uint32_t seed=0x2545f491u;
    for(unsigned i=0;i<BYTES;++i) {
        seed=seed*1664525u+1013904223u;
        picture[i]=(uint8_t)(32+(seed>>24)%176); /* inside the video range */
    }
    memcpy(original,picture,sizeof original);
}

int main(int argc,char** argv) {
    if(argc!=2 || snprintf(log_path,sizeof log_path,"%s/wii_remix_adapter_%d_stderr.txt",
                           argv[1],WII_REMIX_TEST_CORE)>=(int)sizeof log_path)return 2;
    if(!freopen(log_path,"w",stderr))return 2;
    make_picture();
    const char* game="example-game-us";
    char sample[4096];
    snprintf(sample,sizeof sample,"%s/sample-remix-pack",WII_REMIX_TEST_EXAMPLES);

    /* Nothing enabled: one null check, no output, no log line. */
    CHECK(!wii_remix_active());
    CHECK(!wii_remix_scanout(picture,W,H,STRIDE,false));
    wii_remix_recheck();wii_remix_note_resident();wii_remix_shutdown();
    CHECK(!wii_remix_scanout(picture,W,H,STRIDE,true));
    CHECK(!*stderr_text());

    char version[64]="untouched",error[256]="";
#if WII_REMIX_TEST_CORE==0
    /* No core: the caller's version text comes back as the same pointer. */
    const char* base="1.2.3";
    CHECK(wii_remix_format_build_version(base,version,sizeof version)==base);
    CHECK(wii_remix_format_build_version(NULL,version,sizeof version)==NULL);
    CHECK(!strcmp(version,"untouched"));
    /* A player enabled a remix package on a build without a core: one plain
     * notice, then the game runs normally. */
    CHECK(wii_remix_activate_package(game,"Example Game",sample,error,sizeof error)==RRMX_STATUS_CORE_ABSENT);
    CHECK(error[0]);
    CHECK(!wii_remix_active());
    CHECK(!wii_remix_scanout(picture,W,H,STRIDE,false));
    const char* log=stderr_text();
    CHECK(count_of(log,"[wiillr_remix] ")==1 && count_of(log,"\n")==1);
    CHECK(count_of(log,"Running normally.")==1);
#else
    RrmxBuildInfo info;memset(&info,0,sizeof info);
    rrmx_api_get_build_info(&info);
    CHECK(info.core_present && info.version_tag && info.version_tag[0]);
    char expected[128];snprintf(expected,sizeof expected,"1.2.3+%s",info.version_tag?info.version_tag:"");
    CHECK(!strcmp(wii_remix_format_build_version("1.2.3",version,sizeof version),expected));

    /* Packages that must fail closed, each with exactly one log line. */
    static const char* const bad_roots[]={"malformed-remix-pack/bad_json","malformed-remix-pack/bad_path",
        "malformed-remix-pack/bad_version","no-such-pack","sample-remix-pack"};
    unsigned lines=0;
    for(unsigned i=0;i<5;++i) {
        char root[4096];snprintf(root,sizeof root,"%s/%s",WII_REMIX_TEST_EXAMPLES,bad_roots[i]);
        error[0]=0;
        /* The last one is the good pack offered to another game. */
        CHECK(wii_remix_activate_package(i==4?"another-game":game,"Example Game",root,error,sizeof error)!=RRMX_STATUS_OK);
        CHECK(error[0]);
        CHECK(!wii_remix_active());
        CHECK(!wii_remix_scanout(picture,W,H,STRIDE,false));
        CHECK(count_of(stderr_text(),"\n")==++lines);
    }
    error[0]=0;
    CHECK(wii_remix_activate_package(game,"Example Game","",error,sizeof error)==RRMX_STATUS_INVALID_ARGUMENT);
    CHECK(error[0] && count_of(stderr_text(),"\n")==++lines);
    CHECK(count_of(stderr_text(),"[wiillr_remix] ")==lines);

    const int status=wii_remix_activate_package(game,"Example Game",sample,error,sizeof error);
#if WII_REMIX_TEST_CORE==2
    /* A GPU core may find no usable device on a headless machine. That is a
     * plain notice, never a failure to run. */
    if(status==RRMX_STATUS_PLATFORM_UNSUPPORTED) {
        CHECK(!wii_remix_active());
        CHECK(count_of(stderr_text(),"Running normally.")==1);
        printf("remix adapter (core): platform unsupported here, notice path checked\n");
        return failures?1:0;
    }
#endif
    CHECK(status==RRMX_STATUS_OK);
    CHECK(wii_remix_active());
    if(wii_remix_active()) {
        /* The first scanout after activation is shown as it is. */
        CHECK(!wii_remix_scanout(picture,W,H,STRIDE,false));
        const uint8_t* shown=wii_remix_scanout(picture,W,H,STRIDE,false);
#if WII_REMIX_TEST_CORE==1
        /* The sample pack grades every pixel and asks for twice the size; the
         * adapter brings that back to the scanout size. */
        CHECK(shown!=NULL);
#endif
        CHECK(!memcmp(picture,original,sizeof picture)); /* the input is read-only */
        if(shown) {
            CHECK(shown!=picture);
            unsigned changed=0;
            for(unsigned y=0;y<H;++y)changed+=memcmp(shown+y*W*2,picture+y*STRIDE,W*2)!=0;
            CHECK(changed);
            for(unsigned i=0;i<W*H*2;i+=2)CHECK(shown[i]>=16 && shown[i]<=235); /* luma stays legal */
            /* Same input, same output: presentation is repeatable. */
            static uint8_t first[W*H*2];memcpy(first,shown,sizeof first);
            const uint8_t* again=wii_remix_scanout(picture,W,H,STRIDE,false);
            CHECK(again && !memcmp(again,first,sizeof first));
        }
        /* While the renderer shows its own larger picture the remix stands
         * down, and says so once. */
        CHECK(!wii_remix_scanout(picture,W,H,STRIDE,true));
        CHECK(!wii_remix_scanout(picture,W,H,STRIDE,true));
        CHECK(count_of(stderr_text(),"\n")==++lines);
        CHECK(count_of(stderr_text(),"own larger picture")==1);
        /* A recheck shows one scanout as it is, then the remix resumes. */
        wii_remix_recheck();
        CHECK(!wii_remix_scanout(picture,W,H,STRIDE,false));
#if WII_REMIX_TEST_CORE==1
        CHECK(wii_remix_scanout(picture,W,H,STRIDE,false)!=NULL);
        CHECK(wii_remix_scanout(picture,16,4,STRIDE,false)!=NULL); /* another picture size */
#endif
        /* Refused input never reaches the core. */
        CHECK(!wii_remix_scanout(NULL,W,H,STRIDE,false));
        CHECK(!wii_remix_scanout(picture,W-1,H,STRIDE,false));
        CHECK(!wii_remix_scanout(picture,W,0,STRIDE,false));
        CHECK(!wii_remix_scanout(picture,W,H,W*2-2,false));
        CHECK(!wii_remix_scanout(picture,2048,H,4096,false));
        /* A renderer-owned scanout is only noted, once. */
        wii_remix_note_resident();wii_remix_note_resident();
        CHECK(count_of(stderr_text(),"\n")==++lines);
        CHECK(!memcmp(picture,original,sizeof picture));
    }
    /* Activating again replaces the previous context; shutdown is repeatable. */
    CHECK(wii_remix_activate_package(game,"Example Game",sample,NULL,0)==RRMX_STATUS_OK);
    wii_remix_shutdown();wii_remix_shutdown();
    CHECK(!wii_remix_active());
    CHECK(!wii_remix_scanout(picture,W,H,STRIDE,false));
    CHECK(count_of(stderr_text(),"\n")==lines);
#endif
    fflush(stderr);
    if(failures){printf("%d check(s) failed\n",failures);return 1;}
    printf("remix adapter (core kind %d): PASS\n",WII_REMIX_TEST_CORE);
    return 0;
}
