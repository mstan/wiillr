/* SPDX-License-Identifier: GPL-3.0-or-later
 * Included by a title's policy after its WiiLauncherWadTitle declaration.
 * All buffers outlive the launcher's worker and in-session settings window. */
#define WIILLR_HAS_WAD_PACKAGE 1
static WiiPackage* wad_package;
static bool wad_package_started;
static struct {
    char nand[32768],directory[32768],key[32768],key_cache[32768],key_choice[32768],advanced_choice[32768];
    char dlc_cache[32768],dlc_path[32768],status[256],dlc_status[128];
    char source_cache[32768],source_path[32768];
    size_t dlc_file_count;
    unsigned uid,gid;
    bool original_system;
} wad;
static int wad_advanced;
static const char* const wad_patterns[]={"*.wad"};
static const char* const key_patterns[]={"*.bin","*.key","*.txt"};

static bool wad_verify_file(const char* path) {
    size_t size=0;void* image=SDL_LoadFile(path,&size);
    const bool ok=image && size>=0x100 && size<=0x5800000 && wii_launcher_verify(image,size);
    SDL_free(image);return ok;
}
static bool installed_valid(const char* image,const char* nand,unsigned uid,unsigned gid) {
    WiiFs* fs=wii_fs_mount(nand,uid,(uint16_t)gid);
    uint64_t title=0;uint32_t count=0;unsigned char view[0xd8];
    WiiTitleLaunch launch={0};int32_t result=0;
    bool valid=fs && wii_fs_boot_title(fs,&title) && title==wad_title.original.title &&
        wii_es_ticket_views(fs,title,view,1,&count)==0 && count==1 &&
        wii_es_prepare_launch(fs,title,view,&launch,&result) && result==0 &&
        launch.title==title && launch.ios==wad_title.original.ios_title &&
        launch.uid==uid && launch.gid==gid && wii_launcher_verify(launch.image,launch.size);
    wii_es_release_launch(&launch);if(fs)wii_fs_unmount(fs);
    return valid && wad_verify_file(image);
}
static bool wad_copy(char* to,size_t capacity,const char* from) {
    if(!from || strlen(from)>=capacity)return false;
    strcpy(to,from);return true;
}
static void wad_source_path(void) {
    wad.source_path[0]=0;
    if(wad.original_system)return;
    size_t size=0;void* saved=SDL_LoadFile(wad.source_cache,&size);
    if(saved && size<sizeof wad.source_path && !memchr(saved,0,size)) {
        memcpy(wad.source_path,saved,size);wad.source_path[size]=0;
    }
    SDL_free(saved);
}
/* Source-file metadata belongs to the selected managed profile, rather than
 * the boot image or the DLC content count. NUL separates UTF-8 paths (including
 * paths with newlines); repeated imports of the same source count only once. */
static void wad_source_normalize(char* path) {
#ifdef _WIN32
    for(char* p=path;*p;++p)if(*p=='\\')*p='/';
#else
    (void)path;
#endif
}
static bool wad_source_equal(const char* a,const char* b) {
#ifdef _WIN32
    return !SDL_strcasecmp(a,b);
#else
    return !strcmp(a,b);
#endif
}
static void wad_dlc_sources(const char* added) {
    char source[32768],cache[32768];
    if(!wad_copy(source,sizeof source,added?added:""))return;
    wad_source_normalize(source);
    uint64_t hash=UINT64_C(14695981039346656037);
    for(const unsigned char* p=(const unsigned char*)wad.nand;*p;++p)
        hash=(hash^*p)*UINT64_C(1099511628211);
    if(snprintf(cache,sizeof cache,"%s/dlc-files-%016llx.cfg",wad.directory,
                (unsigned long long)hash)>=(int)sizeof cache)return;
    size_t size=0;char* paths=SDL_LoadFile(cache,&size);
    size_t count=0,used=0;bool found=false,valid=size<=1024*1024;
    for(size_t offset=0;paths && valid && offset<size;) {
        const char* end=memchr(paths+offset,0,size-offset);
        if(!end || end==paths+offset || end-(paths+offset)>=32768){valid=false;break;}
        const size_t length=(size_t)(end-(paths+offset))+1;
        wad_source_normalize(paths+offset);
        if(wad_source_equal(paths+offset,source))found=true;
        bool duplicate=false;
        for(size_t prior=0;prior<used;prior+=strlen(paths+prior)+1)
            if(wad_source_equal(paths+prior,paths+offset)){duplicate=true;break;}
        if(!duplicate){memmove(paths+used,paths+offset,length);used+=length;++count;}
        offset+=length;
    }
    if(!paths || !valid){SDL_free(paths);paths=NULL;size=0;count=0;found=false;}
    else size=used;
    if(*source && !found) {
        const size_t length=strlen(source)+1;
        char* updated=SDL_realloc(paths,size+length);
        if(updated) {
            paths=updated;memcpy(paths+size,source,length);size+=length;++count;
            if(!recomp_atomic_file_store(cache,paths,size))
                fprintf(stderr,"DLC source names could not be saved\n");
        }
    }
    wad.dlc_file_count=count;
    for(size_t offset=0;paths && offset<size;offset+=strlen(paths+offset)+1)
        wad_copy(wad.dlc_path,sizeof wad.dlc_path,paths+offset);
    SDL_free(paths);
}
static bool wad_binding(void) {
    if(!wad_package)return true;
    WiiPackageGameInfo info={0};
    if(!wii_package_game_info(wad_package,&info) ||
       !wad_copy(wad.nand,sizeof wad.nand,info.nand))return false;
    wad.uid=info.uid;wad.gid=info.gid;wad.original_system=info.original_system;return true;
}
static bool wad_key(char* error,size_t capacity) {
    // The worker consumes a normalized cache without changing the path buffer
    // still owned/read by the Settings frame that started this import.
    return wii_common_key_import(wad.key,wad.key_cache,error,capacity);
}
static int wad_set_key(const char* source,char* error,size_t capacity) {
    const bool clear=!source || !*source;
    if(!clear && !wii_common_key_import(source,wad.key_cache,error,capacity))return 0;
    const char* choice=clear?"cleared\n":"selected\n";
    if(!recomp_atomic_file_store(wad.key_choice,choice,strlen(choice))) {
        snprintf(error,capacity,"The key selection could not be saved.");return 0;
    }
    if(!wad_copy(wad.key,sizeof wad.key,clear?"":wad.key_cache))return 0;
    game_info.system_media_keys_ready=!clear;
    return 1;
}
static int wad_set_advanced(int enabled) {
    const char* choice=enabled?"1\n":"0\n";
    if(!recomp_atomic_file_store(wad.advanced_choice,choice,2))return 0;
    wad_advanced=enabled!=0;return 1;
}
static int wad_import_dlc(void* context,const char* path,char* error,size_t capacity) {
    (void)context;WiiWadInstallResult result={0};
    if(!wad_key(error,capacity) || !wad_binding() ||
       !wii_wad_install(path,wad.key_cache,wad.nand,wad_title.dlc_title,&result,error,capacity))return 0;
    wii_launcher_mods_dlc_installed();
    if(!recomp_atomic_file_store(wad.dlc_cache,path,strlen(path)))
        fprintf(stderr,"DLC installed, but its source path could not be saved\n");
    wad_dlc_sources(path);
    snprintf(wad.dlc_status,sizeof wad.dlc_status,"Installed");return 1;
}
static void wad_dlc_status(void) {
    snprintf(wad.dlc_status,sizeof wad.dlc_status,"Not added");
    wad.dlc_file_count=0;
    WiiFs* fs=wii_fs_mount(wad.nand,0,0);
    if(fs) {
        unsigned count=0;
        if(wad_title.dlc_title && !wii_es_ticket_views(fs,wad_title.dlc_title,NULL,0,&count) && count) {
            snprintf(wad.dlc_status,sizeof wad.dlc_status,"Installed");
            wad_dlc_sources(NULL);
            /* Migrate the one source remembered by earlier standalone builds. */
            if(!wad.dlc_file_count && !wad.original_system && *wad.dlc_path)wad_dlc_sources(wad.dlc_path);
        }
        wii_fs_unmount(fs);
    }
}
static void wad_imported(const char* image) {
    (void)image;
    if(!wad_binding())return;
    wad_source_path();
    wad_dlc_status();
    // Reload title-owned capabilities for the newly selected profile. Their
    // provider storage is static; no model pointer references a retired NAND.
    (void)wii_launcher_mods_prepare(&game_info,wad.directory,wad.nand);
    snprintf(wad.status,sizeof wad.status,"%s",wad.original_system?
        "Original system data is ready.":"Standalone game files are ready.");
}
static int wad_import_source(const char* path,char* out,size_t capacity,char* error,size_t error_capacity) {
    SDL_PathInfo input;
    const char* extension=strrchr(path,'.');
    const bool is_wad=SDL_GetPathInfo(path,&input) && input.type==SDL_PATHTYPE_FILE &&
        extension && !SDL_strcasecmp(extension,".wad");
    if(is_wad && !wad_key(error,error_capacity))return 0;
    if(wad_package) {
        if(!wii_package_import_game(wad_package,path,is_wad?wad.key_cache:NULL,
                                    &wad_title.original,wii_wad_install_base,error,error_capacity))return 0;
        WiiPackageGameInfo info={0};
        if(!wii_package_game_info(wad_package,&info) || !wad_copy(out,capacity,info.boot)) {
            snprintf(error,error_capacity,"The managed game path is too long.");return 0;
        }
    } else {
        WiiWadBaseInstallResult result={0};
        if(!is_wad){snprintf(error,error_capacity,"Use the packaged launcher to import original system data.");return 0;}
        if(!wii_wad_install_base(path,wad.key_cache,wad.nand,&wad_title.original,&result,error,error_capacity))return 0;
        const int n=snprintf(out,capacity,"%s/%s",wad.nand,result.boot_path);
        if(n<0 || (size_t)n>=capacity || !installed_valid(out,wad.nand,result.installed.uid,result.group_id)) {
            snprintf(error,error_capacity,"The installed game could not be verified.");return 0;
        }
    }
    if(!recomp_atomic_file_store(rom_cache_path,out,strlen(out)))
        fprintf(stderr,"Game imported, but its source path could not be saved\n");
    if(is_wad && !recomp_atomic_file_store(wad.source_cache,path,strlen(path)))
        fprintf(stderr,"The original WAD source name could not be saved\n");
    return 1;
}
int wii_launcher_start(const char* image,const char* nand,unsigned uid,unsigned gid,
    bool force,bool check_only,char* selected,size_t capacity) {
    char initial_image[32768];
    if(!image || !nand || !selected || !wad_copy(selected,capacity,image))return 2;
    const bool valid=installed_valid(image,nand,uid,gid);
    if(check_only) {
        if(valid)puts("{\"launcher_title_verified\":true,\"window_opened\":false}");
        else fprintf(stderr,"launcher: import the supported original game WAD first\n");
        return valid?0:2;
    }
    // Package startup already presented the normal Home screen, and now has
    // fresh arguments bound to its selected profile. Do not open it twice.
    if(wad_package_started)return valid?0:2;
    // Imports can replace package-owned strings. The launcher's fallback path
    // still reads its initial image when it returns, so keep our own copy.
    if(!wad_copy(initial_image,sizeof initial_image,image))return 2;
    const char* directory=getenv("WIILLR_USER_DIR");char* pref=NULL;
    if(wad_package) {
        WiiPackageGameInfo info={0};if(!wii_package_game_info(wad_package,&info))return 2;
        directory=info.user;wad.original_system=info.original_system;
    } else if(!directory || !*directory) {
        pref=SDL_GetPrefPath("RetroPortingToolKit",wad_title.name);directory=pref;
    }
    if(!directory || !wad_copy(wad.directory,sizeof wad.directory,directory) ||
       !wad_copy(wad.nand,sizeof wad.nand,nand) ||
       snprintf(config_path,sizeof config_path,"%s/config.ini",directory)>=(int)sizeof config_path ||
       snprintf(rom_cache_path,sizeof rom_cache_path,"%s/boot.cfg",directory)>=(int)sizeof rom_cache_path ||
       snprintf(wad.key_cache,sizeof wad.key_cache,"%s/wii-common-key.bin",directory)>=(int)sizeof wad.key_cache ||
       snprintf(wad.key_choice,sizeof wad.key_choice,"%s/common-key.cfg",directory)>=(int)sizeof wad.key_choice ||
       snprintf(wad.advanced_choice,sizeof wad.advanced_choice,"%s/show-system-options.cfg",directory)>=(int)sizeof wad.advanced_choice ||
       snprintf(wad.source_cache,sizeof wad.source_cache,"%s/game-wad.cfg",directory)>=(int)sizeof wad.source_cache ||
       snprintf(wad.dlc_cache,sizeof wad.dlc_cache,"%s/dlc.cfg",directory)>=(int)sizeof wad.dlc_cache) {
        SDL_free(pref);return 2;
    }
    wad.uid=uid;wad.gid=gid;
    const char* key=getenv("WIILLR_COMMON_KEY");
    SDL_PathInfo key_info;
    if(!wad_copy(wad.key,sizeof wad.key,key && *key?key:
        SDL_GetPathInfo(wad.key_cache,&key_info) && key_info.type==SDL_PATHTYPE_FILE?wad.key_cache:"")) {
        SDL_free(pref);return 2;
    }
    size_t choice_size=0;char* choice=SDL_LoadFile(wad.key_choice,&choice_size);
    if((!key || !*key) && choice && choice_size==8 && !memcmp(choice,"cleared\n",8))wad.key[0]=0;
    SDL_free(choice);
    choice=SDL_LoadFile(wad.advanced_choice,&choice_size);
    wad_advanced=choice && choice_size==2 && choice[0]=='1';SDL_free(choice);
    char key_error[256];const bool key_ready=wii_common_key_check(wad.key,key_error,sizeof key_error);
    wad.dlc_path[0]=0;size_t size=0;void* saved=SDL_LoadFile(wad.dlc_cache,&size);
    if(saved && size<sizeof wad.dlc_path && !memchr(saved,0,size)) {
        memcpy(wad.dlc_path,saved,size);wad.dlc_path[size]=0;
    }
    SDL_free(saved);wad_dlc_status();wad_source_path();
    snprintf(wad.status,sizeof wad.status,"%s",!valid?"Game files have not been imported.":
        wad.original_system?"Original system data is ready.":"Standalone game files are ready.");
    RecompLauncherCGameInfo game={0};launcher_profile_apply("wii",&game);
    game.name=wad_title.name;game.region=wad_title.region;game.num_players=1;
    game.known_sha256=(const uint8_t(*)[32])wad_title.boot_sha256;game.num_known_sha256=wad_title.num_boot_hashes;
    game.config_path=config_path;game.rom_cache_path=rom_cache_path;
    game.rom_noun="Game WAD";game.rom_patterns=wad_patterns;game.num_rom_patterns=1;
    game.rom_filter_desc="Original WiiWare game (*.wad)";
    game.system_media_title="Game files";game.system_media_status=wad.status;
    game.system_media_note="Select the original retail game WAD. Its data is imported automatically.";
    game.system_media_imported=wad_imported;
    game.system_media_source_path=wad.source_path;
    game.system_media_folders=wad_package && wii_package_standalone(wad_package);
    game.system_media_keys_path=wad.key;game.system_media_keys_capacity=sizeof wad.key;
    game.system_media_keys_name="Wii common key";
    game.system_media_keys_note="The Wii common key decrypts your WAD. Select your own 16-byte key file or its 32-digit hexadecimal text.";
    game.system_media_keys_patterns=key_patterns;game.num_system_media_keys_patterns=3;
    game.system_media_keys_filter_desc="Wii common key (*.bin; *.key; *.txt)";
    game.system_media_keys_required=1;
    game.system_media_keys_ready=key_ready;game.system_media_keys_set=wad_set_key;
    if(game.system_media_folders) {
        game.system_media_advanced=&wad_advanced;game.system_media_advanced_set=wad_set_advanced;
    }
    game.prepare_section_title="Game WAD";
    game.prepare_disc=wad_import_source;game.prepare_disc_label="Import game WAD";
    game.prepare_busy_status="Checking and importing game files...";
    game.prepare_success_status="Game files are ready.";game.host_persists_paths=1;
    if(wad_title.dlc_title) {
        game.import_dlc=wad_import_dlc;game.dlc_path=wad.dlc_path;game.dlc_status=wad.dlc_status;
        game.dlc_file_count=&wad.dlc_file_count;
        game.dlc_patterns=wad_patterns;game.num_dlc_patterns=1;game.dlc_filter_desc="Original Wii downloadable content (*.wad)";
    }
    if(!wii_launcher_mods_prepare(&game,directory,nand) ||
       !wii_launcher_peripherals_prepare(&game,directory)){SDL_free(pref);return 2;}
    game.settings_bindings=1;if(wad_title.configure)wad_title.configure(&game);
    load_settings(&game);game_info=game;
    int action=RECOMP_LAUNCHER_RESULT_LAUNCH;
    recomp_launcher_set_preserve_sdl(1);
    if(!valid || !key_ready || force || !settings.skip_launcher || !launch_devices_ready(&game_info))
        action=recomp_launcher_run_window(wad_title.name,&settings,&game_info,NULL,
                                          valid?initial_image:NULL,selected,capacity);
    SDL_free(pref);
    if(action==RECOMP_LAUNCHER_RESULT_QUIT)return 1;
    if(action!=RECOMP_LAUNCHER_RESULT_LAUNCH || !wii_common_key_check(wad.key,key_error,sizeof key_error) || !wad_binding() ||
       !installed_valid(selected,wad.nand,wad.uid,wad.gid)) {
        fprintf(stderr,"launcher: launch unavailable or selected content is unsupported\n");return 2;
    }
    if(!wad_copy(boot_image,sizeof boot_image,selected))return 2;
    wii_launcher_mods_start();
    char volume[8];snprintf(volume,sizeof volume,"%d",settings.enable_audio?settings.volume:0);
    if(!set_env("WIILLR_WINDOW","1") || !set_env("GCN_WINDOW","1") ||
       !set_env("WIILLR_WINDOW_TITLE",wad_title.name) || !set_env("GCN_AUDIO_VOLUME",volume))return 2;
    if(!getenv("GCN_AUDIO") && !set_env("GCN_AUDIO","1"))return 2;
    wii_launcher_input_reset();active=true;return 0;
}
int wii_launcher_game_package(WiiPackage* package,bool force,bool check_only) {
    WiiPackageGameInfo info={0};char selected[32768];
    if(!wii_package_game_info(package,&info))return 2;
    wad_package=package;wad_package_started=false;
    const int result=wii_launcher_start(info.boot,info.nand,info.uid,info.gid,force,check_only,selected,sizeof selected);
    if(!result && !check_only)wad_package_started=true;
    return result;
}
