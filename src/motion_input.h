/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "wiillr/bluetooth.h"
#include "recomp_launcher.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Recomp UI slots following the 15 standard Wii controls. */
enum {
    WII_Z=15,WII_C,WII_CAST,WII_TUG,WII_TWIST_LEFT,WII_TWIST_RIGHT,
    WII_PUSH,WII_PULL,WII_LIFT,WII_SLOT_COUNT
};
extern const char* const wii_motion_labels[WII_SLOT_COUNT-WII_Z];
extern bool wii_mouse_enabled;
void wii_motion_defaults(RecompLauncherCSettings*);
void wii_motion_load(const char* directory);
bool wii_motion_save(void);
int wii_motion_option_count(void);
int wii_motion_option(int index,RecompLauncherCModOption*);
int wii_motion_change(const char* option,const char* value);
struct CPUState;
float wii_motion_frame_scale(const struct CPUState*);
void wii_motion_release(void);
bool wii_motion_captured(void);
/* Returns true if there is an absolute/relative aim position to project. */
bool wii_motion_apply(WiiBluetoothInput*,const CPUState*,bool keyboard,
    bool focused,uint32_t slots,uint16_t* x,uint16_t* y,bool pointer_valid);

#ifdef __cplusplus
}
#endif
