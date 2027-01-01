/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "wiillr/launcher.h"
#include "wiillr/launcher_input.h"
#include "wiillr/launcher_peripherals.h"
#include "wiillr/launcher_mods.h"
#include "wiillr/diagnostics.h"
#include "wiillr/package.h"
#include "wiillr/nand_setup.h"
#include "wiillr/system_backup.h"
#include "wiillr/fs.h"
#include "wiillr/wad.h"
#include "recomp_launcher.h"
#include "launcher_profile.h"
#include "launcher_settings.h"
#include "sha256.h"
#include "wiillr/audio_host.h"
#include "wiillr/mod_catalog.h"
#include <recomp_mod/sha256.h>
#include <recomp_persistence/atomic_file.h>
#include <SDL3/SDL.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "startup_mods.inc"
#ifdef WIILLR_DISC_ACTIONS
#include "motion_input.h"
#endif

static RecompLauncherCSettings settings;
static RecompLauncherCSettings default_settings;
static bool active;
static RecompLauncherCGameInfo game_info;
static char config_path[32768],rom_cache_path[32768],boot_image[32768];
static bool settings_key_held,input_release;
static bool session_controls_held,session_input_releasing;
static char launcher_directory[32768];
const char* wii_state_directory(void){return launcher_directory;}
static const char* const view_labels[]={"Original 4:3","16:9","21:9","Fit to screen"};
static const char* const resolution_labels[]={"Original (1x)","2x","3x","4x","8x","16x"};
static const int resolution_values[]={1,960,1440,1920,3840,7680};
static bool view_supported(void);
static bool product_pointing(const WiiGx*);
static bool product_default_fit(const RecompLauncherCGameInfo*);
static bool product_active(const WiiGx*);
static bool product_renderer_active(const WiiGx*);
static void product_extent(const WiiGx*,unsigned,unsigned,bool);
static const char* game_caption(const WiiGx*);
/* Applies window, view and input bindings; the public entry also prepares a
 * starting title. */
static bool launcher_window(WiiGx*);
static void session_cursor(bool hide) {
    /* Native settings can also change SDL cursor state; query the actual state. */
    if(hide==!SDL_CursorVisible())return;
    if(hide)(void)SDL_HideCursor();else (void)SDL_ShowCursor();
}
static WiiGx* cursor_owner;
static bool session_cursor_event(void* user,SDL_Event* event) {
    /* SDL also pumps window events while guest execution is paused. Synthetic
     * events may originate on other threads; cursor APIs stay on the owner. */
    if(!SDL_IsMainThread())return true;
    if(event->type==SDL_EVENT_WINDOW_RESIZED) {
        SDL_Window* window=SDL_GetWindowFromID(event->window.windowID);
        if(window && !strcmp(SDL_GetWindowTitle(window),game_caption(user)))
            product_extent(user,event->window.data1,event->window.data2,settings.aspect_index==3);
    }
    if(event->type==SDL_EVENT_WINDOW_FOCUS_LOST || event->type==SDL_EVENT_WINDOW_MOUSE_LEAVE ||
       event->type==SDL_EVENT_WINDOW_HIDDEN) {
        SDL_Window* window=SDL_GetWindowFromID(event->window.windowID);
        if(window && !strcmp(SDL_GetWindowTitle(window),game_caption(user))) {
            if(event->type!=SDL_EVENT_WINDOW_MOUSE_LEAVE)wii_gx_release_host_pointer(user);
            session_cursor(false);
        }
    }
    return true;
}
static void session_stop(void* user) {
    if(cursor_owner==user) {
        SDL_RemoveEventWatch(session_cursor_event,user);cursor_owner=NULL;
    }
    session_cursor(false);
    /* Restore a routed speaker while SDL still owns its gamepad handle. */
    for(unsigned i=0;i<4;++i)wii_audio_remote_pad(i,0);
    wii_launcher_input_stop(user);
    wii_launcher_peripherals_unbind();
}

static bool set_env(const char* name,const char* value) {
#ifdef _WIN32
    return _putenv_s(name,value)==0;
#else
    return setenv(name,value,1)==0;
#endif
}

static void load_settings(RecompLauncherCGameInfo* game) {
    memset(&settings,0,sizeof settings);
    settings.window_scale=2;settings.enable_audio=1;settings.audio_freq=32000;
    settings.volume=100;settings.player_src[0]=1;settings.wii_remote_audio_fallback=1;
    settings.aspect_index=(product_default_fit(game) || view_supported())?3:0;
    settings.internal_resolution=1;
    if(SDL_InitSubSystem(SDL_INIT_GAMEPAD) && SDL_HasGamepad())settings.player_src[0]=2;
    wii_launcher_input_defaults(&settings);
    default_settings=settings;game->default_settings=&default_settings;
    launcher_settings_load(&settings,game);
    /* A saved conflict must also be recoverable when startup skips the UI. */
    if(settings.skip_launcher && game->peripherals && game->peripheral_apply) {
        for(int p=0;p<game->num_players && p<4;p++)if(settings.player_src[p]==1) {
            for(int i=0;i<game->num_peripherals;i++) {
                RecompLauncherCPeripheral* slot=&game->peripherals[i];
                if(slot->keyboard_kind<=0 || slot->config.kind!=slot->keyboard_kind)continue;
                RecompLauncherCPeripheralConfig off={.read_only=1};
                if(game->peripheral_apply(game->peripheral_ctx,i,&off,slot->error,sizeof slot->error))
                    slot->config=off;
                else settings.skip_launcher=0;
            }
        }
    }
    recomp_launcher_set_preserve_sdl(1);
}
static bool launch_devices_ready(const RecompLauncherCGameInfo* game) {
    for(int i=0;game->peripherals && i<game->num_peripherals;++i)
        if(!game->peripherals[i].ready)return false;
    return true;
}

/* Every launcher window, including the title policy's and the in-session one,
 * shows the engine mod catalog (recomp-mod-core) before the title's own mods.
 * The engine's Widescreen package replaces the Settings aspect control. */
/* The catalog targets the original image's SHA-256. A title that accepts
 * exactly one image already holds its verified identity. Otherwise the image
 * is hashed in bounded chunks (disc images are gigabytes) and the digest is
 * kept for this process while the file's path, size and time are unchanged. */
static bool image_identity(const RecompLauncherCGameInfo* game,const char* image,unsigned char sha[32]) {
    static const unsigned char zero[32];
    const bool known=game->known_sha256 && game->num_known_sha256>0 && memcmp(game->known_sha256[0],zero,32);
    if(known && game->num_known_sha256==1){memcpy(sha,game->known_sha256[0],32);return true;}
    SDL_PathInfo info;
    if(!image || !*image || !SDL_GetPathInfo(image,&info) || info.type!=SDL_PATHTYPE_FILE) {
        if(!known)return false;
        memcpy(sha,game->known_sha256[0],32);return true;
    }
    static struct {char path[32768];Uint64 size;SDL_Time modified;unsigned char sha[32];bool valid;} cached;
    if(cached.valid && !strcmp(cached.path,image) && cached.size==info.size && cached.modified==info.modify_time) {
        memcpy(sha,cached.sha,32);return true;
    }
    SDL_IOStream* file=SDL_IOFromFile(image,"rb");
    if(!file)return false;
    static uint8_t chunk[1u<<16];rmod_sha256_state state;rmod_sha256_init(&state);
    size_t count;
    while((count=SDL_ReadIO(file,chunk,sizeof chunk))>0)rmod_sha256_update(&state,chunk,count);
    const bool complete=SDL_GetIOStatus(file)==SDL_IO_STATUS_EOF;
    SDL_CloseIO(file);
    if(!complete)return false;
    rmod_sha256_final(&state,sha);
    if(strlen(image)<sizeof cached.path) {
        strcpy(cached.path,image);cached.size=info.size;cached.modified=info.modify_time;
        memcpy(cached.sha,sha,32);cached.valid=true;
    }
    return true;
}
static bool mod_catalog_target(const RecompLauncherCGameInfo* game,const char* image,
                               char* directory,size_t capacity,char* id,size_t id_capacity,unsigned char sha[32]) {
    if(!game || !game->config_path || !game->name || !*game->name)return false;
    const char* slash=strrchr(game->config_path,'/');const char* back=strrchr(game->config_path,'\\');
    if(back && (!slash || back>slash))slash=back;
    if(!slash || (size_t)(slash-game->config_path)>=capacity)return false;
    memcpy(directory,game->config_path,(size_t)(slash-game->config_path));directory[slash-game->config_path]=0;
    size_t n=0;bool dash=false;
    for(const char* c=game->name;*c && n+1<id_capacity;++c) {
        const char lower=(char)(*c>='A' && *c<='Z'?*c-'A'+'a':*c);
        if((lower>='a' && lower<='z') || (lower>='0' && lower<='9')){id[n++]=lower;dash=false;}
        else if(n && !dash){id[n++]='-';dash=true;}
    }
    while(n && id[n-1]=='-')--n;
    id[n]=0;if(!n)return false;
    return image_identity(game,image,sha);
}
static int launcher_run_window(const char* title,RecompLauncherCSettings* io,
    const RecompLauncherCGameInfo* game,const char* assets,const char* image,char* out,size_t capacity) {
    char directory[32768],id[96];unsigned char sha[32];
    const bool catalog=mod_catalog_target(game,image,directory,sizeof directory,id,sizeof id,sha) &&
        wii_mod_catalog_open(directory,id,sha,game->aspect_labels!=NULL);
    RecompLauncherCGameInfo shown=*game;
#ifdef WIILLR_DISC_PRODUCT
    /* The original capabilities still drive INI validation and persistence.
     * Only Mods presents these controls, including on the F1 screen. */
    shown.has_supersampling=0;shown.has_frame_interp=0;
    shown.internal_resolution_labels=NULL;shown.internal_resolution_values=NULL;
    shown.num_internal_resolutions=0;
#endif
    shown.mods=wii_mod_catalog_provider(game->mods,game->in_session!=0);
    if(catalog) {
        /* Widescreen in Mods owns the view; Settings has no aspect control. */
        shown.aspect_labels=NULL;shown.num_aspect_labels=0;shown.widescreen_supported=0;
        const int view=wii_mod_catalog_view();
        if(view>=0)io->aspect_index=view;
    } else if(game->config_path) {
        fprintf(stderr,"launcher: mod catalog unavailable (%s); title mods only\n",wii_mod_catalog_error());
    }
    const int action=recomp_launcher_run_window(title,io,&shown,assets,image,out,capacity);
    if(catalog) {
        if(action==RECOMP_LAUNCHER_RESULT_LAUNCH)(void)wii_mod_catalog_activate();
        const int view=wii_mod_catalog_view();
        if(view>=0)io->aspect_index=view;
    }
    return action;
}
#define recomp_launcher_run_window launcher_run_window

#include WIILLR_LAUNCHER_POLICY
#if !defined(WIILLR_HAS_WAD_PACKAGE) && !defined(WIILLR_DISC_PRODUCT)
/* Older consumer policies retain their original startup entry. A new engine
 * pin must remain usable before each consumer adopts the WAD policy. */
int wii_launcher_game_package(WiiPackage* package,bool force,bool check_only) {
    (void)package;(void)force;(void)check_only;return -1;
}
#endif
static bool session_review(void* user,bool visible,u32 volume) {
    WiiGx* gx=user;
    if(!product_active(gx) || volume>100)return false;
    if(!visible)session_cursor(false);
    int count=0;SDL_Window** windows=SDL_GetWindows(&count);bool ok=false;
    for(int i=0;windows && i<count;++i) {
        if(strcmp(SDL_GetWindowTitle(windows[i]),game_caption(gx)))continue;
        SDL_Window* window=windows[i];
        if(!visible)ok=SDL_HideWindow(window);
        else {
            SDL_Rect bounds;int w,h;
            if(!SDL_SetWindowFullscreen(window,false) ||
               !SDL_GetDisplayUsableBounds(SDL_GetDisplayForWindow(window),&bounds) ||
               !SDL_GetWindowSize(window,&w,&h) || w<=0 || h<=0)break;
            // Allow for window decorations before the hidden window has a
            // non-client area, then center it on its own display.
            const int max_w=bounds.w-48,max_h=bounds.h-96;
            if(max_w<=0 || max_h<=0)break;
            if(w>max_w){h=(int)((int64_t)h*max_w/w);w=max_w;}
            if(h>max_h){w=(int)((int64_t)w*max_h/h);h=max_h;}
            ok=SDL_SetWindowSize(window,w,h) &&
               SDL_SetWindowPosition(window,bounds.x+(bounds.w-w)/2,bounds.y+(bounds.h-h)/2) &&
               SDL_ShowWindow(window);
        }
        break;
    }
    SDL_free(windows);
    if(!ok || !wii_audio_set_volume(volume))return false;
    char gain[8];snprintf(gain,sizeof gain,"%u",volume);
    if(!set_env("GCNLLR_RENDER_HIDDEN",visible?"0":"1") ||
       !set_env("GCN_AUDIO_VOLUME",gain))return false;
    /* A review may start under the hidden launcher. Hand live input back
     * only after the window and audio have both changed successfully. */
    if(visible) {
        // Retire the scripted launcher before the first in-game Settings
        // action. Later dialogs are interactive and must never replay Play.
        // launcher_debug reads SDL's snapshot while its platform backend
        // reads the process environment. Clear both, including on POSIX
        // where an empty but present variable would still hide the window.
        SDL_Environment* env=SDL_GetEnvironment();
        if(!env ||
           (SDL_getenv("LNG_TEST_HIDDEN") && !SDL_UnsetEnvironmentVariable(env,"LNG_TEST_HIDDEN")) ||
           (SDL_getenv("LNG_SCRIPT") && !SDL_UnsetEnvironmentVariable(env,"LNG_SCRIPT")))return false;
#ifdef _WIN32
        if(!set_env("LNG_TEST_HIDDEN","") || !set_env("LNG_SCRIPT",""))return false;
#else
        if(unsetenv("LNG_TEST_HIDDEN") || unsetenv("LNG_SCRIPT"))return false;
#endif
        if(!set_env("WIILLR_WINDOW","1"))return false;
        SDL_SetHint("GCNLLR_RENDER_HIDDEN","0");
    }
    gx->visible=visible;
    settings.enable_audio=1;settings.volume=(int)volume;
    wii_pacing_reset(&gx->machine->pacing);return true;
}
static bool session_settings_window(void* user) {
    WiiGx* gx=user;wii_gx_release_host_pointer(gx);session_cursor(false);
    /* This callback runs between fields on the simulation/graphics owner.
     * The shared in-session launcher freezes that owner until RESUME. */
    if(!gx->api->drain()) {gx->cpu->halted=true;return false;}
    SDL_Window* gl_window=SDL_GL_GetCurrentWindow();
    SDL_GLContext gl_context=SDL_GL_GetCurrentContext();
    RecompLauncherCGameInfo in_session=game_info;in_session.in_session=1;
    in_session.name=game_caption(gx);
    const RecompLauncherCSettings before=settings;
    product_in_session();
    char selected[32768];
    const int action=recomp_launcher_run_window(game_caption(gx),&settings,
        &in_session,NULL,boot_image,selected,sizeof selected);
    product_mod_finish(&in_session,&before);
    if(gl_context && !SDL_GL_MakeCurrent(gl_window,gl_context))gx->cpu->halted=true;
    if(action==RECOMP_LAUNCHER_RESULT_UNAVAILABLE)return false;
    for(unsigned i=0;i<4;++i)wii_audio_remote_pad(i,0);
    wii_launcher_input_reset();
    char volume[8];snprintf(volume,sizeof volume,"%d",settings.enable_audio?settings.volume:0);
    if(!set_env("GCN_AUDIO_VOLUME",volume) ||
       !wii_audio_set_volume((u32)(settings.enable_audio?settings.volume:0)) ||
       !launcher_window(gx))gx->cpu->halted=true;
    wii_pacing_reset(&gx->machine->pacing);
    input_release=true;
    if(action==RECOMP_LAUNCHER_RESULT_QUIT)gx->quit=true;
    return !gx->cpu->halted;
}

static bool session_settings(void* user) {
    WiiGx* gx=user;
    if(!wii_audio_hold(WII_AUDIO_HOLD_SETTINGS,true)){gx->cpu->halted=true;return false;}
    const bool ok=session_settings_window(user);
    if(!gx->quit && !gx->cpu->halted && !wii_audio_hold(WII_AUDIO_HOLD_SETTINGS,false)) {
        gx->cpu->halted=true;return false;
    }
    return ok;
}

static void session_input(void* user,GcnllrPad* pad) {
    WiiGx* gx=user;
    SDL_Window* focus=SDL_GetKeyboardFocus();
    const bool focused=focus && !strcmp(SDL_GetWindowTitle(focus),game_caption(gx));
    int count=0;const bool* keys=SDL_GetKeyboardState(&count);
    bool pressed=product_active(gx) && focused &&
        keys && count>SDL_SCANCODE_F1 && keys[SDL_SCANCODE_F1];
    static bool held_state;
    const int request=focused && product_active(gx) && keys && count>SDL_SCANCODE_F9 ?
        (keys[SDL_SCANCODE_F5]?1:keys[SDL_SCANCODE_F9]?2:0):0;
    if(request && !held_state && !gx->scripted_input)gx->state_request=request;
    held_state=request!=0;
    const bool open=pressed && !settings_key_held;
    settings_key_held=pressed;
    if(open)(void)session_settings(gx);
    wii_launcher_input_poll(&settings,pad);
    wii_audio_remote_pad(0,!gx->scripted_input && settings.player_src[0]==2?wii_launcher_input_gamepad(0):0);
    const bool controls_held=pressed || pad->buttons || pad->stick_x!=128 ||
        pad->stick_y!=128 || pad->substick_x!=128 || pad->substick_y!=128 ||
        wii_launcher_input_held_actions() || (focused && SDL_GetMouseState(NULL,NULL));
    session_controls_held=controls_held;session_input_releasing=input_release;
    if(input_release && !controls_held)input_release=false;
    gx->host_input_capture=input_release;
    if(input_release) {
        memset(pad,0,sizeof *pad);
        pad->stick_x=pad->stick_y=pad->substick_x=pad->substick_y=128;
    }
#if defined(WIILLR_DISC_ACTIONS) && !WIILLR_DISC_ABSOLUTE_POINTER
    session_cursor(wii_motion_captured() && focused && !input_release && !gx->scripted_input);
#else
    SDL_Window* mouse=SDL_GetMouseFocus();
    session_cursor(product_pointing(gx) && focused && mouse &&
        !strcmp(SDL_GetWindowTitle(mouse),game_caption(gx)) &&
        gx->input.pointing && !input_release && !gx->scripted_input);
#endif
    product_host_actions(product_renderer_active(gx) && !gx->scripted_input && !input_release &&
        !(pad->buttons&0x10)?wii_launcher_input_held_actions():0);
}

static unsigned session_player_input(void* user,unsigned player,GcnllrPad* pad) {
    static bool releasing,held;
    WiiGx* gx=user;
    if(player==0) {
        session_input(user,pad);
        releasing=session_input_releasing;held=session_controls_held;
    } else {
        const unsigned flags=wii_launcher_input_poll_player(&settings,player,pad);
        wii_audio_remote_pad(player,!gx->scripted_input && settings.player_src[player]==2?
                             wii_launcher_input_gamepad(player):0);
        held=held || pad->buttons || pad->stick_x!=128 || pad->stick_y!=128 ||
              pad->substick_x!=128 || pad->substick_y!=128;
        if(player==3) {
            input_release=releasing && held;
            gx->host_input_capture=input_release;
            if(input_release)session_cursor(false);
        }
        return flags;
    }
    return wii_launcher_input_player_flags(0);
}

bool wii_launcher_window(WiiGx* gx) {
    if(!active)return true;
    /* A title is starting: apply the console widescreen setting from Mods
     * before the guest reads its settings. Off returns titles to 4:3. */
    bool widescreen;
    if(!wii_mod_catalog_ready()) {
        /* Skip-launcher starts never opened a window; use the saved choices. */
        char directory[32768],id[96];unsigned char sha[32];
        if(mod_catalog_target(&game_info,boot_image,directory,sizeof directory,id,sizeof id,sha) &&
           wii_mod_catalog_open(directory,id,sha,game_info.aspect_labels!=NULL)) {
            const int view=wii_mod_catalog_view();
            if(view>=0)settings.aspect_index=view;
        }
    }
    if(gx->machine && gx->machine->ios.fs && wii_mod_catalog_console_widescreen(&widescreen)) {
        if(wii_fs_set_console_widescreen(gx->machine->ios.fs,widescreen))
            fprintf(stderr,"launcher: console display set to %s (Mods > Widescreen)\n",widescreen?"16:9":"4:3");
        else
            fprintf(stderr,"launcher: could not apply the console widescreen setting; the title keeps its saved aspect\n");
    }
    return launcher_window(gx);
}
static bool window_interpolation(WiiGx* gx,SDL_Window* window) {
#if defined(WIILLR_DISC_PRODUCT) && defined(GC_WII_NATIVE_INTERPOLATION_ABI)
    /* A missing or out-of-range display rate must not prevent launch or
     * Resume. Keep the saved choice so it applies again on another display. */
    if(!settings.frame_interp)return wii_gx_set_interpolation(gx,0);
    const int fixed=disc_presentation_rate(settings.frame_interp_fps);
    if(fixed)return wii_gx_set_interpolation(gx,(u32)fixed);
    const SDL_DisplayMode* mode=SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window));
    const float hz=mode && isfinite(mode->refresh_rate)?mode->refresh_rate:0.0f;
    const u32 target=hz<30.5f?0u:hz>360.0f?360u:(u32)(hz+0.5f);
    if(!target || hz>360.0f)
        fprintf(stderr,"launcher: display refresh %.2f Hz, effective interpolation target %u Hz\n",hz,target);
    return wii_gx_set_interpolation(gx,target);
#else
    (void)gx;(void)window;
    return true;
#endif
}

#ifdef WIILLR_DISC_ACTIONS
static void session_motion(WiiGx* gx,WiiBluetoothInput* remote,const GcWiiNativePoll* status,bool focused) {
    /* Track relative strokes on the assigned pad only. Lifting a finger
     * leaves the IR cursor where the stick and touch surface put it. */
    static SDL_JoystickID tracking;
    static float last_x,last_y;
    const SDL_JoystickID id=focused && settings.player_src[0]==2?wii_launcher_input_gamepad(0):0;
    SDL_Gamepad* pad=id?SDL_GetGamepadFromID(id):NULL;
    bool down=false;float tx,ty;
    if(pad && SDL_GetNumGamepadTouchpads(pad)>0 &&
       SDL_GetGamepadTouchpadFinger(pad,0,0,&down,&tx,&ty,NULL) && down) {
        if(tracking==id) {
            const WiiPointerCamera tl=wii_gx_mouse_camera(gx,0,0),br=wii_gx_mouse_camera(gx,65535,65535);
            const float px=remote->pointer_x+(tx-last_x)*((int)br.x-tl.x);
            const float py=remote->pointer_y+(ty-last_y)*((int)br.y-tl.y);
            remote->pointer_x=(uint16_t)(SDL_clamp(px,br.x,tl.x)+0.5f);
            remote->pointer_y=(uint16_t)(SDL_clamp(py,tl.y,br.y)+0.5f);
        }
        last_x=tx;last_y=ty;tracking=id;
    } else tracking=0;
    uint16_t x=status->pointer.x,y=status->pointer.y;
    if(wii_motion_apply(remote,gx->cpu,settings.player_src[0]==1,focused,
                        wii_launcher_input_motion_slots(),&x,&y,status->pointer.valid)) {
        const WiiPointerCamera point=wii_gx_mouse_camera(gx,x,y);
        remote->pointing=true;remote->pointer_x=point.x;remote->pointer_y=point.y;
    }
#if WIILLR_MOTION_PLUS
    /* One sample per input field. Prefer the selected pad's gyro. Pointer
     * deltas also support controllers without a sensor and mouse strokes. */
    static SDL_JoystickID sensor;
    static bool have_point;
    static int previous_x,previous_y;
    static int previous_source;
    const bool source_changed=sensor!=id || previous_source!=settings.player_src[0];
    if(source_changed) {
        sensor=id;previous_source=settings.player_src[0];have_point=false;
        if(pad && SDL_GamepadHasSensor(pad,SDL_SENSOR_GYRO))
            SDL_SetGamepadSensorEnabled(pad,SDL_SENSOR_GYRO,true);
    }
    float rate[3];
    if(pad && SDL_GamepadSensorEnabled(pad,SDL_SENSOR_GYRO) &&
       SDL_GetGamepadSensorData(pad,SDL_SENSOR_GYRO,rate,3)) {
        const float axes[3]={rate[0],-rate[2],rate[1]};
        for(unsigned i=0;i<3;++i) {
            const float dps=axes[i]*57.29578f;
            if(isfinite(dps) && fabsf(dps)>1.5f)
                remote->angular[i]=(int16_t)SDL_clamp(dps,-2200.f,2200.f);
        }
        have_point=false;
    } else if(focused && remote->pointing) {
        if(have_point) {
            remote->angular[0]=(int16_t)SDL_clamp(remote->angular[0]+(previous_y-(int)remote->pointer_y)*8,-2200,2200);
            remote->angular[2]=(int16_t)SDL_clamp(((int)remote->pointer_x-previous_x)*8,-2200,2200);
        }
        previous_x=remote->pointer_x;previous_y=remote->pointer_y;have_point=true;
    } else have_point=false;
#endif
}
#endif
static bool launcher_window(WiiGx* gx) {
    wii_audio_remote_fallback(settings.wii_remote_audio_fallback!=0);
    static SDL_WindowID applied_window;
    static int applied_scale,applied_fullscreen,applied_view;
    const bool renderer=product_renderer_active(gx);
    const bool pointing=product_pointing(gx);
    /* Keep the selected resolution while the title's original layout remains
     * active across the in-session settings window. */
    const unsigned raster_scale=(renderer || pointing) && view_supported() && settings.internal_resolution>1?
        (unsigned)settings.internal_resolution/480:1;
    if(gx->resolution) {
        if(!gx->resolution->set_scale(raster_scale))return false;
    } else if(raster_scale!=1) {
        fprintf(stderr,"launcher: this graphics service does not support internal resolution\n");return false;
    }
    int count=0;SDL_Window** windows=SDL_GetWindows(&count);
    SDL_Window* window=NULL;
    for(int i=0;windows && i<count;++i)
        if(!strcmp(SDL_GetWindowTitle(windows[i]),game_caption(gx))){window=windows[i];break;}
    SDL_free(windows);
    if(!window && applied_window) {
        window=SDL_GetWindowFromID(applied_window);
        if(window) {
            fprintf(stderr,"launcher: check=game-window-caption expected=%s retained=%s reason=retained-window-rebind\n",
                game_caption(gx),SDL_GetWindowTitle(window));
            if(!SDL_SetWindowTitle(window,game_caption(gx)))return false;
        }
    }
    if(!window)return false;
    if(pointing) {
        int w=0,h=0;
        if(SDL_GetWindowSize(window,&w,&h))product_extent(gx,w,h,settings.aspect_index==3);
    }
    const SDL_WindowID window_id=SDL_GetWindowID(window);
    if(!window_id)return false;
    /* Title handoffs rebind controls on the retained physical window. Only a
     * new window or an explicit settings edit may replace its geometry. */
    const bool resize=applied_window!=window_id || applied_scale!=settings.window_scale ||
        applied_fullscreen!=settings.fullscreen || applied_view!=settings.aspect_index;
    if(renderer && view_supported() && !product_set_view(gx,settings.aspect_index))return false;
    gx->host_input_user=gx;gx->host_input=session_input;
    gx->host_settings=renderer || pointing?session_settings:NULL;
    gx->host_review=renderer || pointing?session_review:NULL;
    gx->host_input_stop=session_stop;
    if(!wii_gx_set_player_input(gx,session_player_input,gx))return false;
#ifdef WIILLR_DISC_ACTIONS
    /* The common binding copies the initial extension to every Remote.
     * Only P1 uses the disc action map. Leave the other Remotes' Minus
     * button and pointer independent of P1's Nunchuk. */
#ifndef WIILLR_DISC_SIDEWAYS_REMOTE
    gx->input.nunchuk=wii_nunchuk_neutral();
#endif
    if(!wii_gx_set_motion_input(gx,session_motion,wii_motion_release,wii_motion_frame_scale))return false;
#endif
    if(!wii_launcher_peripherals_bind(&gx->machine->ios))return false;
    if(pointing && cursor_owner!=gx) {
        if(cursor_owner)SDL_RemoveEventWatch(session_cursor_event,cursor_owner);
        cursor_owner=NULL;
        if(!SDL_AddEventWatch(session_cursor_event,gx))return false;
        cursor_owner=gx;
    }
    /* Audio/input edits and Resume preserve a manually resized Fit window. */
    if(!resize)return window_interpolation(gx,window);
    const int width=640*settings.window_scale;
    const int height=settings.aspect_index==2?2*((width*9/21+1)/2):
        settings.aspect_index?2*((width*9/16+1)/2):480*settings.window_scale;
    bool ok=false;
    if(settings.fullscreen==2) {
        SDL_DisplayMode mode;
        if(SDL_GetClosestFullscreenDisplayMode(SDL_GetDisplayForWindow(window),
            width,height,0,false,&mode) && SDL_SetWindowFullscreenMode(window,&mode))
            ok=true;
    } else ok=SDL_SetWindowFullscreenMode(window,NULL);
    if(ok) {
        ok=SDL_SetWindowSize(window,width,height) &&
            SDL_SetWindowFullscreen(window,settings.fullscreen!=0);
    }
    if(ok) {
        applied_window=window_id;applied_scale=settings.window_scale;
        applied_fullscreen=settings.fullscreen;applied_view=settings.aspect_index;
    }
    if(!ok)fprintf(stderr,"launcher: unable to apply game window settings: %s\n",SDL_GetError());
    return ok && window_interpolation(gx,window);
}
bool wii_launcher_window_extent(WiiGx* gx,unsigned* w,unsigned* h,bool resize) {
    if(!gx || !w || !h || !SDL_IsMainThread())return false;
    int count=0;SDL_Window** windows=SDL_GetWindows(&count);SDL_Window* window=NULL;
    for(int i=0;windows && i<count;++i)
        if(!strcmp(SDL_GetWindowTitle(windows[i]),game_caption(gx))){window=windows[i];break;}
    SDL_free(windows);if(!window)return false;
    if(resize && (*w<240 || *h<240 || *w>8192 || *h>8192 || !SDL_SetWindowSize(window,*w,*h)))return false;
    int width=0,height=0;if(!SDL_GetWindowSize(window,&width,&height))return false;
    *w=width;*h=height;
    if(product_pointing(gx))product_extent(gx,*w,*h,settings.aspect_index==3);
    return true;
}
