/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Shared Wii disc launcher. The profile contains only identities. The main
 * program comes from the same open partition used for IOS data reads. */
#include "disc_product.h"
#include <recomp_mod.h>
#include "gcnllr/native_display.h"
static const uint8_t disc_digest[][32]={WII_DISC_DIGEST};
static const char* const disc_formats[]={"*.iso","*.ciso","*.gcz","*.wbfs"};
static const char* const key_formats[]={"*.bin"};
static char key_file[32768],key_selection[32768],caption[160];
static bool record_input;

static bool view_supported(void){return true;}
static bool product_pointing(const WiiGx* gx){return active;}
static bool product_default_fit(const RecompLauncherCGameInfo* game){return true;}
static bool product_active(const WiiGx* gx){return active;}
static bool product_renderer_active(const WiiGx* gx){return active;}
static void product_extent(const WiiGx* gx,unsigned w,unsigned h,bool fit){}
static const char* game_caption(const WiiGx* gx){return caption;}
static bool product_set_view(WiiGx* gx,int view) {
    const bool wide=view!=WII_VIEW_ORIGINAL;
    return wii_gx_console_view(gx,wide,wide?WII_DISC_IR_WIDE_WIDTH:WII_DISC_IR_WIDTH,WII_DISC_IR_HEIGHT);
}
static void product_in_session(void){record_input=wii_diagnostics_enabled();}
static void product_mod_finish(RecompLauncherCGameInfo* game,const RecompLauncherCSettings* before){
    launcher_settings_save(&settings,before,game);
}
static void product_host_actions(unsigned actions){}

static int recording_count(void* ctx){return 1;}
static int recording_get(void* ctx,int index,RecompLauncherCModPackage* out) {
    if(index || !out)return 0;
    memset(out,0,sizeof *out);
    strcpy(out->id,"wii.diagnostics");strcpy(out->name,"Diagnostics");
    strcpy(out->version,"1.0");strcpy(out->license,"GPL-3.0-or-later");
    out->enabled=record_input;return 1;
}
static int recording_feature(void* ctx,int index,RecompLauncherCModFeature* out) {
    if(index || !out)return 0;
    memset(out,0,sizeof *out);
    strcpy(out->package_id,"wii.diagnostics");strcpy(out->package_name,"Diagnostics");
    strcpy(out->package_version,"1.0");strcpy(out->id,"record-input");
    strcpy(out->name,"Diagnostics and input recording");strcpy(out->group,"Diagnostics");
    strcpy(out->description,"Save Wii Remote inputs with the local session diagnostics.");
    out->enabled=record_input;return 1;
}
static int recording_enable(void* ctx,const char* package,const char* feature,int enabled) {
    if(!package || strcmp(package,"wii.diagnostics") || !feature || strcmp(feature,"record-input"))return 0;
    record_input=enabled!=0;return 1;
}
static int recording_commit(void* ctx,const char* path) {
    return record_input==wii_diagnostics_enabled() || wii_diagnostics_set_enabled(record_input);
}
static const char* recording_error(void* ctx){return wii_diagnostics_error();}
static const RecompLauncherCModProvider disc_mods={
    .package_count=recording_count,.package_get=recording_get,
    .feature_count=recording_count,.feature_get=recording_feature,.feature_enable=recording_enable,
    .commit=recording_commit,.last_error=recording_error
};

static void load_selection(const char* path,char* out,size_t capacity) {
    out[0]=0;size_t n=0;
    char* data=SDL_LoadFile(path,&n);
    if(data && n<capacity && !memchr(data,0,n)){
        memcpy(out,data,n);out[n]=0;out[strcspn(out,"\r\n")]=0;
    }
    SDL_free(data);
}
static bool valid_key_file(const char* path) {
    SDL_PathInfo info;
    return path && *path && SDL_GetPathInfo(path,&info) && info.type==SDL_PATHTYPE_FILE && info.size==16;
}
static int select_key(const char* path,char* error,size_t capacity) {
    if(*path && !valid_key_file(path)){
        snprintf(error,capacity,"Select your 16-byte Wii common key file.");return 0;
    }
    if(strlen(path)>=sizeof key_file || !recomp_atomic_file_store(key_selection,path,strlen(path))){
        snprintf(error,capacity,"Could not save the key file location.");return 0;
    }
    strcpy(key_file,path);return 1;
}
bool wii_launcher_verify(const void* data,size_t size) {
    uint8_t hash[32];recompui_sha256_compute(data,size,hash);
    return !memcmp(hash,disc_digest[0],32);
}
static uint32_t disc_word(const uint8_t* p) {
    return (uint32_t)p[0]<<24|(uint32_t)p[1]<<16|(uint32_t)p[2]<<8|p[3];
}
WiiDisc* wii_launcher_read_disc(const char* path,uint8_t** data,size_t* size,char* error,size_t capacity) {
    *data=NULL;*size=0;
    WiiDisc* disc=wii_disc_open(path,key_file,error,capacity);
    if(!disc) {
        SDL_PathInfo info;
        if(!path || !*path || !SDL_GetPathInfo(path,&info) || info.type!=SDL_PATHTYPE_FILE)
            snprintf(error,capacity,"The disc image is unavailable. Reconnect its drive or select the image again.");
        else if(!valid_key_file(key_file))
            snprintf(error,capacity,"Choose your Wii common key file in Settings.");
        return NULL;
    }
    uint8_t boot[0x440],header[256];
    if(!wii_disc_boot_header(disc,boot,sizeof boot) || memcmp(boot,WII_DISC_ID,6) ||
       boot[6]!=WII_DISC_NUMBER || boot[7]!=WII_DISC_REVISION || wii_disc_ios(disc)!=WIILLR_GAME_PACKAGE_IOS)
        goto invalid;
    const uint64_t offset=4ull*disc_word(boot+0x420);
    if(!wii_disc_read(disc,offset,header,sizeof header))goto invalid;
    uint64_t extent=0;
    for(unsigned i=0;i<18;++i) {
        const uint32_t start=disc_word(header+4*i),length=disc_word(header+0x90+4*i);
        if(!length)continue;
        if(start<sizeof header)goto invalid;
        if(extent<(uint64_t)start+length)extent=(uint64_t)start+length;
    }
    if(!extent || extent>0x5800000)goto invalid;
    uint8_t* program=malloc((size_t)extent);
    if(!program || !wii_disc_read(disc,offset,program,(size_t)extent) ||
       !wii_launcher_verify(program,(size_t)extent)){free(program);goto invalid;}
    *data=program;*size=(size_t)extent;return disc;
invalid:
    snprintf(error,capacity,"Select the original %s disc, revision %u.",WII_DISC_ID,WII_DISC_REVISION);
    wii_disc_close(disc);return NULL;
}
static int read_program(void* ctx,const char* path,uint8_t** data,size_t* size,char* error,size_t capacity) {
    WiiDisc* disc=wii_launcher_read_disc(path,data,size,error,capacity);
    if(!disc)return 0;
    wii_disc_close(disc);return 1;
}
int wii_disc_commit_mods(rmod_context* context,const char* path,char* error,size_t capacity) {
    uint8_t* data;size_t size;
    if(!read_program(NULL,path,&data,&size,error,capacity))return 0;
    const int result=rmod_commit_bytes(context,data,size);
    free(data);return result;
}
static void release_program(void* ctx,uint8_t* data){free(data);}
static int prepare_source(const char* path,char* out,size_t out_size,char* error,size_t capacity) {
    uint8_t* data;size_t size;
    if(!read_program(NULL,path,&data,&size,error,capacity))return 0;
    free(data);
    if(strlen(path)>=out_size || strlen(path)>=sizeof boot_image ||
       !recomp_atomic_file_store(rom_cache_path,path,strlen(path))) {
        snprintf(error,capacity,"Could not save the disc location.");return 0;
    }
    strcpy(out,path);return 1;
}
static void source_imported(const char* path){SDL_strlcpy(boot_image,path,sizeof boot_image);}
int wii_launcher_game_package(WiiPackage* package,bool force,bool check_only) {
    WiiPackageGameInfo info;
    if(!wii_package_game_info(package,&info) || !info.user || strlen(info.user)>=sizeof launcher_directory-32)return 2;
    strcpy(launcher_directory,info.user);
    SDL_strlcpy(caption,wii_package_name(SDL_GetBasePath()),sizeof caption);
    return -1; /* Run the packaged launcher once, after normal argument parsing. */
}
int wii_launcher_start(const char* image,const char* nand,unsigned uid,unsigned gid,
    bool force,bool check_only,char* selected,size_t capacity) {
    if(!*launcher_directory || gid!=WII_DISC_GID)return 2;
    active=false;
    snprintf(config_path,sizeof config_path,"%s/config.ini",launcher_directory);
    snprintf(rom_cache_path,sizeof rom_cache_path,"%s/disc.path",launcher_directory);
    snprintf(key_selection,sizeof key_selection,"%s/common-key.path",launcher_directory);
    load_selection(key_selection,key_file,sizeof key_file);
    load_selection(rom_cache_path,boot_image,sizeof boot_image);
    if(!wii_diagnostics_configure(launcher_directory))return 2;
    record_input=wii_diagnostics_enabled();
    game_info=(RecompLauncherCGameInfo){
        .name=caption,.platform="NINTENDO WII",.config_path=config_path,.num_players=WII_DISC_REMOTES,.settings_bindings=1,
        .rom_noun="Disc",.rom_patterns=disc_formats,.num_rom_patterns=SDL_arraysize(disc_formats),
        .rom_filter_desc="Wii disc images",.rom_cache_path=rom_cache_path,.host_persists_paths=1,
        .system_media_title="Wii disc",.prepare_section_title="Game disc",.prepare_disc_label="Select Wii disc...",
        .system_media_note="Select the original " WII_DISC_ID " disc image.",
        .system_media_source_path=boot_image,.system_media_imported=source_imported,
        .system_media_keys_name="Wii common key",.system_media_keys_note="Select your own 16-byte common key file.",
        .system_media_keys_path=key_file,.system_media_keys_capacity=sizeof key_file,
        .system_media_keys_patterns=key_formats,.num_system_media_keys_patterns=1,
        .system_media_keys_filter_desc="Wii common key",.system_media_keys_required=1,
        .system_media_keys_ready=valid_key_file(key_file),.system_media_keys_set=select_key,
        .prepare_disc=prepare_source,.rom_read=read_program,.rom_read_free=release_program,
        .known_sha256=disc_digest,.num_known_sha256=1,.mods=&disc_mods,
#ifdef GC_WII_NATIVE_INTERPOLATION_ABI
        .has_frame_interp=1,.frame_interp_max_fps=60,
#endif
        .has_supersampling=1,.internal_resolution_labels=resolution_labels,
        .internal_resolution_values=resolution_values,.num_internal_resolutions=SDL_arraysize(resolution_values)
    };
    if(!wii_launcher_peripherals_prepare(&game_info,launcher_directory))return 2;
    load_settings(&game_info);
    for(int i=game_info.num_players;i<4;++i)settings.player_src[i]=0;
    if(check_only || (settings.skip_launcher && !force && *boot_image)) {
        uint8_t* data;size_t size;char error[512];
        if(read_program(NULL,boot_image,&data,&size,error,sizeof error)){
            free(data);
            if(check_only)return 0;
            if(SDL_strlcpy(selected,boot_image,capacity)>=capacity)return 2;
        } else if(check_only){fprintf(stderr,"launcher: %s\n",error);return 2;}
        else force=true;
    }
    if(force || !settings.skip_launcher || !*boot_image) {
        const RecompLauncherCSettings before=settings;
        int action=recomp_launcher_run_window(caption,&settings,&game_info,NULL,boot_image,selected,capacity);
        if(action!=RECOMP_LAUNCHER_RESULT_LAUNCH)return action;
        launcher_settings_save(&settings,&before,&game_info);
    }
    if(!*selected || !launch_devices_ready(&game_info))return 2;
    SDL_strlcpy(boot_image,selected,sizeof boot_image);
    const char* hidden=getenv("LNG_TEST_HIDDEN");
    char volume[8];snprintf(volume,sizeof volume,"%d",settings.enable_audio?settings.volume:0);
    active=set_env("WIILLR_WINDOW_TITLE",caption) && set_env("WIILLR_WINDOW",hidden && *hidden=='1'?"0":"1") &&
        set_env("GCN_AUDIO","1") && set_env("GCN_AUDIO_VOLUME",volume);
    return active?0:2;
}
int wii_launcher_menu_package(WiiPackage* package,bool force,bool check_only){return 2;}
int wii_launcher_menu_start(const char* image,const char* nand,unsigned uid,unsigned gid,
    bool force,bool check_only,char* selected,size_t capacity,unsigned ios){return 2;}
bool wii_launcher_menu_verify(const void* data,size_t size){return false;}
