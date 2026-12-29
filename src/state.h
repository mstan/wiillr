/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "wiillr/gx.h"
typedef struct {
    u32 messages[64],count,sd_event;
    u64 ready[64];
} WiiStateQueue;
// Snapshot the guest addresses of the compiled catalog in build order.
size_t wii_state_module_count(void);
bool wii_state_queue(WiiIosNative*,WiiStateQueue*,bool);
WiiBluetooth* wii_state_remote(WiiIosNative*,CPUState*);
bool wii_state_code(CPUState*,bool* decrementer,u32* bases,bool load);
size_t wii_bt_checkpoint(WiiBluetooth*,u8*,size_t,bool);
const GcnllrNativeGxCheckpointApi* wii_state_renderer(WiiGx*);
const char* wii_state_directory(void);
bool wii_state_transfer(WiiGx*,bool load,const char* path);