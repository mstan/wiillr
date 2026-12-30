/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Shared Wii disc launcher. The profile contains only identities. The main
 * program comes from the same open partition used for IOS data reads. */
#include "disc_product.h"
#ifdef WIILLR_DISC_ACTIONS
#include "motion_input.h"
static bool motion_write_failed;
static bool motion_option_for(const char* package,const char* feature) {
    return package && feature && !strcmp(package,"wii.mouse-keyboard") && !strcmp(feature,"mouse-keyboard");
}
#endif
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
static void product_extent(const WiiGx* gx,unsigned w,unsigned h,bool fit) {
#if WIILLR_DISC_ADAPTIVE_VIEW
    if(fit && w && h)wii_gx_fit_extent(gx,w,h);
#endif
}
static const char* game_caption(const WiiGx* gx){return caption;}
static bool product_set_view(WiiGx* gx,int view) {
    const bool wide=view!=WII_VIEW_ORIGINAL;
    if(!wii_gx_console_view(gx,wide,wide?WII_DISC_IR_WIDE_WIDTH:WII_DISC_IR_WIDTH,
                            WII_DISC_IR_HEIGHT,WII_DISC_IR_CENTER_Y,WIILLR_DISC_ABSOLUTE_POINTER))return false;
#if WIILLR_DISC_ADAPTIVE_VIEW
    if(view!=WII_VIEW_FIT)
        wii_gx_fit_extent(gx,view==WII_VIEW_21_9?21:wide?16:4,wide?9:3);
#endif
    return true;
}
/* The UI edits its own settings copy. Keep mod edits separate until it
 * returns, then persist through the same Wii keys as previous builds. */
static bool upscale,interpolate;
static int scale_index=1,rate_index;
static const struct {int hz;const char* label;} rates[]={
    {0,"Display refresh"},
#if !WIILLR_DISC_NATIVE_60HZ
    {60,"60 Hz"},
#endif
    {120,"120 Hz"},{144,"144 Hz"},{165,"165 Hz"},{240,"240 Hz"},{360,"360 Hz"}
};
/* A stale or hand-edited rate must never reach the graphics service. */
static int disc_rate_index(int hz){
    for(int i=1;i<(int)SDL_arraysize(rates);i++)if(rates[i].hz==hz)return i;
    return 0;
}
static int disc_presentation_rate(int hz){return rates[disc_rate_index(hz)].hz;}
static void disc_mods_begin(void) {
    record_input=wii_diagnostics_enabled();
    upscale=false;
    for(int i=1;i<(int)SDL_arraysize(resolution_values);++i)
        if(settings.internal_resolution==resolution_values[i]){scale_index=i;upscale=true;break;}
    interpolate=settings.frame_interp!=0;
    rate_index=disc_rate_index(settings.frame_interp_fps);
}
static void product_in_session(void){disc_mods_begin();}
static void product_mod_finish(RecompLauncherCGameInfo* game,const RecompLauncherCSettings* before){
    settings.internal_resolution=resolution_values[upscale?scale_index:0];
#ifdef GC_WII_NATIVE_INTERPOLATION_ABI
    settings.frame_interp=interpolate;
    settings.frame_interp_fps=rates[rate_index].hz;
#endif
    launcher_settings_save(&settings,before,game);
}
static void product_host_actions(unsigned actions){}

typedef struct {
    const char *package,*id,*name,*group,*description;
    bool* enabled;
} DiscMod;
static const DiscMod disc_features[]={
#ifdef WIILLR_DISC_ACTIONS
    {"wii.mouse-keyboard","mouse-keyboard","Mouse + Keyboard","Controls",
     "Choose Keyboard for Player 1 in Controls. "
#if WIILLR_DISC_ABSOLUTE_POINTER
     "Move the mouse to point in menus and during play. "
#else
     "Click in play to capture the mouse. Point freely in menus. "
#endif
     "Press F1 for settings. A gamepad uses its own bindings in Controls.",&wii_mouse_enabled},
#endif
    {"wii.internal-resolution","internal-resolution","Internal resolution","Display",
     "Render the game at a higher resolution for sharper edges. Turn off for original resolution.",&upscale},
#ifdef GC_WII_NATIVE_INTERPOLATION_ABI
    {"wii.frame-interpolation","frame-interpolation","Frame interpolation","Display",
     "Generate intermediate frames for smoother motion. Follow your display or choose a fixed rate.",&interpolate},
#endif
    {"wii.diagnostics","record-input","Diagnostics and input recording","Diagnostics",
     "Save Wii Remote inputs with the local session diagnostics.",&record_input}
};

static int disc_mod_count(void* ctx){return (int)SDL_arraysize(disc_features);}
static int disc_package(void* ctx,int index,RecompLauncherCModPackage* out) {
    if(!out || index<0 || index>=disc_mod_count(ctx))return 0;
    const DiscMod* mod=&disc_features[index];
    memset(out,0,sizeof *out);
    SDL_strlcpy(out->id,mod->package,sizeof out->id);
    SDL_strlcpy(out->name,mod->enabled==&record_input?"Diagnostics":mod->name,sizeof out->name);
    SDL_strlcpy(out->description,mod->description,sizeof out->description);
    strcpy(out->version,"1.0");strcpy(out->license,"GPL-3.0-or-later");
    out->enabled=*mod->enabled;return 1;
}
static int disc_feature(void* ctx,int index,RecompLauncherCModFeature* out) {
    RecompLauncherCModPackage pkg;
    if(!out || !disc_package(ctx,index,&pkg))return 0;
    const DiscMod* mod=&disc_features[index];
    memset(out,0,sizeof *out);
    SDL_strlcpy(out->package_id,pkg.id,sizeof out->package_id);
    SDL_strlcpy(out->package_name,pkg.name,sizeof out->package_name);
    SDL_strlcpy(out->package_version,pkg.version,sizeof out->package_version);
    SDL_strlcpy(out->id,mod->id,sizeof out->id);
    SDL_strlcpy(out->name,mod->name,sizeof out->name);
    SDL_strlcpy(out->group,mod->group,sizeof out->group);
    SDL_strlcpy(out->description,mod->description,sizeof out->description);
    out->enabled=pkg.enabled;
    out->option_count=mod->enabled==&upscale || mod->enabled==&interpolate;
#ifdef WIILLR_DISC_ACTIONS
    if(mod->enabled==&wii_mouse_enabled)out->option_count=wii_motion_option_count();
#endif
    return 1;
}
static int disc_enable(void* ctx,const char* package,const char* feature,int enabled) {
    if(!package)return 0;
    for(int i=0;i<disc_mod_count(ctx);i++){
        const DiscMod* mod=&disc_features[i];
        if(!strcmp(package,mod->package) && (!feature || !strcmp(feature,mod->id))){
            *mod->enabled=enabled!=0;return 1;
        }
    }
    return 0;
}
static int disc_package_enable(void* ctx,const char* package,int enabled){
    return disc_enable(ctx,package,NULL,enabled);
}
typedef struct {
    const char* id;
    const char* label;
    int* selected;
    int first,count;
    const char* (*choice)(int);
} DiscOption;
static const char* scale_label(int i){return resolution_labels[i];}
static const char* rate_label(int i){return rates[i].label;}
static const DiscOption* disc_option_for(const char* package,const char* feature) {
    static const DiscOption scale={"scale","Resolution scale",&scale_index,1,SDL_arraysize(resolution_values)-1,scale_label};
    static const DiscOption rate={"target-fps","Presentation rate",&rate_index,0,SDL_arraysize(rates),rate_label};
    if(!package || !feature)return NULL;
    for(int i=0;i<disc_mod_count(NULL);i++){
        const DiscMod* mod=&disc_features[i];
        if(strcmp(package,mod->package) || strcmp(feature,mod->id))continue;
        if(mod->enabled==&upscale)return &scale;
        if(mod->enabled==&interpolate)return &rate;
    }
    return NULL;
}
static int disc_option(void* ctx,const char* package,const char* feature,int index,RecompLauncherCModOption* out){
#ifdef WIILLR_DISC_ACTIONS
    if(motion_option_for(package,feature))return wii_motion_option(index,out);
#endif
    const DiscOption* o=disc_option_for(package,feature);
    if(!out || index || !o)return 0;
    memset(out,0,sizeof *out);
    SDL_strlcpy(out->id,o->id,sizeof out->id);
    SDL_strlcpy(out->label,o->label,sizeof out->label);
    strcpy(out->group,"Display");
    out->type=RECOMP_MOD_OPTION_CHOICE;
    out->choice_count=o->count;
    SDL_strlcpy(out->default_value,o->choice(o->first),sizeof out->default_value);
    SDL_strlcpy(out->value,o->choice(*o->selected),sizeof out->value);
    return 1;
}
static int disc_choice(void* ctx,const char* package,const char* feature,const char* option,int index,RecompLauncherCModChoice* out){
    const DiscOption* o=disc_option_for(package,feature);
    if(!out || !o || !option || strcmp(option,o->id) || index<0 || index>=o->count)return 0;
    memset(out,0,sizeof *out);
    const char* label=o->choice(index+o->first);
    SDL_strlcpy(out->value,label,sizeof out->value);
    SDL_strlcpy(out->label,label,sizeof out->label);
    return 1;
}
static int disc_set_option(void* ctx,const char* package,const char* feature,const char* option,const char* value){
#ifdef WIILLR_DISC_ACTIONS
    if(motion_option_for(package,feature))return wii_motion_change(option,value);
#endif
    const DiscOption* o=disc_option_for(package,feature);
    if(!o || !option || strcmp(option,o->id) || !value)return 0;
    for(int i=o->first;i<o->first+o->count;i++)
        if(!strcmp(value,o->choice(i))){*o->selected=i;return 1;}
    return 0;
}
static int recording_commit(void* ctx,const char* path) {
#ifdef WIILLR_DISC_ACTIONS
    motion_write_failed=!wii_motion_save();
    if(motion_write_failed)return 0;
#endif
    return record_input==wii_diagnostics_enabled() || wii_diagnostics_set_enabled(record_input);
}
static const char* recording_error(void* ctx){
#ifdef WIILLR_DISC_ACTIONS
    if(motion_write_failed)return "Could not save mouse and keyboard bindings.";
#endif
    return wii_diagnostics_error();
}
static const RecompLauncherCModProvider disc_mods={
    .package_count=disc_mod_count,.package_get=disc_package,.set_enabled=disc_package_enable,
    .feature_count=disc_mod_count,.feature_get=disc_feature,.feature_enable=disc_enable,
    .feature_option_get=disc_option,.feature_choice_get=disc_choice,.feature_set_option=disc_set_option,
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
    uint8_t boot[0x440]={0},header[256];
    const char* stage="logical disc";
    /* The game partition may retain an earlier boot revision. The importer
     * records the disc revision. Still verify the partition ID and DOL below. */
    if(!wii_disc_matches_identity(disc,WII_DISC_ID,WII_DISC_NUMBER,WII_DISC_REVISION))goto invalid;
    stage="partition header";
    /* Channel-bearing discs can use the ticket title code inside the
     * partition while retaining the outer disc's two-byte maker code. */
    if(!wii_disc_boot_header(disc,boot,sizeof boot) ||
       (memcmp(boot,WII_DISC_ID,4) &&
        ((WII_DISC_TITLE>>32)!=0x10004 || disc_word(boot)!=(uint32_t)WII_DISC_TITLE)) ||
       memcmp(boot+4,WII_DISC_ID+4,2) ||
       wii_disc_title(disc)!=WII_DISC_TITLE || wii_disc_group(disc)!=WII_DISC_GID ||
       wii_disc_ios(disc)!=WIILLR_GAME_PACKAGE_IOS)
        goto invalid;
    stage="program bounds";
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
    stage="program digest";
    uint8_t* program=malloc((size_t)extent);
    if(!program || !wii_disc_read(disc,offset,program,(size_t)extent) ||
       !wii_launcher_verify(program,(size_t)extent)){free(program);goto invalid;}
    *data=program;*size=(size_t)extent;return disc;
invalid:
#if WIILLR_DEVELOPMENT
    fprintf(stderr,"[disc] mismatch at %s (partition %.6s, group %04x, IOS %u)\n",
            stage,(const char*)boot,(unsigned)wii_disc_group(disc),wii_disc_ios(disc));
#endif
    snprintf(error,capacity,"Select the original %s disc, revision %u. Check failed at %s.",WII_DISC_ID,WII_DISC_REVISION,stage);
    wii_disc_close(disc);return NULL;
}
static int read_program(void* ctx,const char* path,uint8_t** data,size_t* size,char* error,size_t capacity) {
    WiiDisc* disc=wii_launcher_read_disc(path,data,size,error,capacity);
    if(!disc)return 0;
    wii_disc_close(disc);return 1;
}
int wii_disc_commit_mods(rmod_context* context,const char* path,char* error,size_t capacity) {
    uint8_t* data;size_t size;
    if(!read_program(NULL,path,&data,&size,error,capacity)) {
        fprintf(stderr,"[disc] import failed: %s\n",error && capacity?error:"unknown");
        return 0;
    }
    const int result=rmod_commit_bytes(context,data,size);
    free(data);return result;
}
static void release_program(void* ctx,uint8_t* data){free(data);}
static int prepare_source(const char* path,char* out,size_t out_size,char* error,size_t capacity) {
    uint8_t* data;size_t size;
    if(!read_program(NULL,path,&data,&size,error,capacity)) {
        fprintf(stderr,"[disc] import failed: %s\n",error && capacity?error:"unknown");
        return 0;
    }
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
#ifdef WIILLR_DISC_ACTIONS
    wii_motion_load(launcher_directory);
#endif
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
#ifdef WIILLR_DISC_ACTIONS
        .virtual_button_labels=wii_motion_labels,.virtual_button_count=WII_SLOT_COUNT-WII_Z,
#endif
#ifdef GC_WII_NATIVE_INTERPOLATION_ABI
        .has_frame_interp=1,.frame_interp_max_fps=60,
#endif
#if WIILLR_DISC_ADAPTIVE_VIEW
        .aspect_labels=view_labels,.num_aspect_labels=SDL_arraysize(view_labels),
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
        disc_mods_begin();
        const RecompLauncherCSettings before=settings;
        int action=recomp_launcher_run_window(caption,&settings,&game_info,NULL,boot_image,selected,capacity);
        product_mod_finish(&game_info,&before);
        if(action!=RECOMP_LAUNCHER_RESULT_LAUNCH)return action;
    }
    if(!*selected || !launch_devices_ready(&game_info))return 2;
    SDL_strlcpy(boot_image,selected,sizeof boot_image);
    const char* hidden=getenv("LNG_TEST_HIDDEN");
    char volume[8];snprintf(volume,sizeof volume,"%d",settings.enable_audio?settings.volume:0);
#if WIILLR_DEVELOPMENT
    // Keep scripted preparation silent on the real device. The explicit
    // paused handoff restores normal output without overriding a hard mute.
    if(getenv("RECOMP_REVIEW_ENDPOINT_FILE"))strcpy(volume,"0");
#endif
    active=set_env("WIILLR_WINDOW_TITLE",caption) && set_env("WIILLR_WINDOW",hidden && *hidden=='1'?"0":"1") &&
        set_env("GCN_AUDIO","1") && set_env("GCN_AUDIO_VOLUME",volume);
    return active?0:2;
}
int wii_launcher_menu_package(WiiPackage* package,bool force,bool check_only){return 2;}
int wii_launcher_menu_start(const char* image,const char* nand,unsigned uid,unsigned gid,
    bool force,bool check_only,char* selected,size_t capacity,unsigned ios){return 2;}
bool wii_launcher_menu_verify(const void* data,size_t size){return false;}
