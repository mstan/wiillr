/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef WIILLR_PROBE_H
#define WIILLR_PROBE_H
#include "wiillr/control.h"
#if WIILLR_DEVELOPMENT
#ifdef __cplusplus
extern "C" {
#endif
/* Owned by the loopback development controller, used synchronously on
 * the simulation thread. Addresses are guest DOL entries only. */
typedef struct {u32 pc,lr;bool stop;} WiiEntryPoint;
typedef struct {u32 pc,args[8];} WiiEntryCall;
typedef struct {
    WiiControl* control;
    bool (*select)(u32 pc);
    int (*module_sample)(unsigned,char*,unsigned);
    WiiEntryPoint points[32];
    WiiEntryCall calls[8];
    unsigned count,queued;
    bool stopped,busy,returned;
    u32 result;
} WiiEntryProbe;
WiiEntryProbe* wii_control_probe(WiiControl*,bool (*select_entry)(u32));
bool wii_control_hit(WiiEntryProbe*,bool stop,u32 pc,u32 lr,u32 thread,const u32* gpr);
void wii_native_probe_bind(WiiControl*);
#ifdef __cplusplus
}
#endif
#endif
#endif
