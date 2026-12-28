/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef WIILLR_GX_H
#define WIILLR_GX_H
#include "wiillr/machine.h"
#include "wiillr/pointer.h"
#include "gcnllr/native_gx.h"
#include "gcnllr/native_video.h"
#include "gcnllr/native_presentation.h"
#include "gcnllr/native_resolution.h"
#include "gcnllr/native_display.h"
typedef struct {
    void* library;
    void* output;
    const GcnllrNativeGxApi* api;
    const GcWiiNativeVideoApi* video;
    const GcWiiNativePresentationApi* presentation;
    const GcWiiNativeResolutionApi* resolution;
    WiiMachine* machine;
    CPUState* cpu;
    u64 title;
    u64 copies,scanouts,last_service;
    u32 scanout_address,scanout_width,scanout_height,scanout_stride;
    bool visible,input_sent,mouse_active,quit;
    u64 input_field;
    WiiBluetoothInput input;
    /* Optional host controls; the renderer's mouse IR path remains shared. */
    void* host_input_user;
    void (*host_input)(void*,GcnllrPad*);
    void (*host_input_stop)(void*);
    bool (*host_settings)(void*); /* optional owner-thread in-session UI */
    bool (*host_review)(void*,bool,u32); /* paused test window visibility/volume */
    bool host_input_capture; /* host menu holds input until its controls release */
    bool scripted_input; /* setup owns input until the explicit review handoff */
    /* Last completed eager display-copy destination. Observation metadata only;
     * it does not select VI scanout or publish a presented frame. */
    /* Requests run only after every native continuation has unwound. */
    int state_request,state_result;
    u32 copy_address,copy_width,copy_height,copy_stride;
} WiiGx;
/* Optional four-player host input. The callback returns PRESENT=1/FOCUSED=2;
 * zero is an unassigned/disconnected Remote. P1 mouse remains renderer-owned.
 * Registration is private and retired by stop; WiiGx's layout is unchanged. */
#define WIILLR_GX_INPUT_PRESENT 1u
#define WIILLR_GX_INPUT_FOCUSED 2u
typedef unsigned (*WiiGxPlayerInput)(void*,unsigned,GcnllrPad*);
bool wii_gx_set_player_input(WiiGx*,WiiGxPlayerInput,void*);
/* Optional P1 motion profile owns the pointer and gestures once per field. */
typedef void (*WiiGxMotionInput)(WiiGx*,WiiBluetoothInput*,const GcWiiNativePoll*,bool);
bool wii_gx_set_motion_input(WiiGx*,WiiGxMotionInput,void (*release)(void),float (*scale)(const CPUState*));
void wii_gx_release_host_pointer(WiiGx*);
#ifdef GC_WII_NATIVE_INTERPOLATION_ABI
bool wii_gx_set_interpolation(WiiGx*,u32 hz);
void wii_gx_interpolation_stats(const WiiGx*,GcWiiNativeInterpolationStats*);
#endif
void wii_gx_fit_extent(const WiiGx*,unsigned width,unsigned height);
bool wii_gx_console_view(WiiGx*,bool wide,unsigned ir_width,unsigned ir_height,unsigned center_y,bool absolute);
WiiPointerCamera wii_gx_mouse_camera(const WiiGx*,uint16_t x,uint16_t y);
bool wii_gx_start(WiiGx*,WiiMachine*,CPUState*,const char* library,const char* data,const char* cache);
enum {WII_GX_SERVICE_PERIOD=16384u};
bool wii_gx_tick(WiiGx*);
bool wii_gx_output_totals(WiiGx*,u64* frame,u64* staging,u64* layers);
u64 wii_gx_live_polls(const WiiGx*);
void wii_gx_stop(WiiGx*);
#endif
