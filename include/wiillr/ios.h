/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef WIILLR_IOS_H
#define WIILLR_IOS_H
#include "cpu/cpu.h"
#include "wiillr/ipc.h"
#include "di/di.h"
#include "wiillr/fs.h"
#include "wiillr/bluetooth.h"
#include "wiillr/hollywood.h"
#include "wiillr/network.h"
#include "wiillr/keyboard.h"
#include "wiillr/disc.h"
typedef struct {
    u8 descriptors[24],phase;
    u32 message,command;
    s32 result;
    u64 ready_at,operations;
    /* Completed IOS partition transfers only. Excludes boot and host inspection. */
    u64 partition_reads,partition_bytes;
    u64 unsupported_requests,unsupported_devices,unsupported_commands;
    u32 event_message,event_output,event_fd;
    bool event_waiting,event_ready;
    u32 led_mode; /* slot illumination setting: off, dim, bright */
    u32* gpio_out; /* borrowed GPIO latch; off cancels slot illumination */
    u32 kd_rtc;
    u64 kd_rtc_cycles;
    bool kd_rtc_set;
    u64 kd_utc,kd_utc_cycles;
    bool kd_utc_set;
    u32 kd_suspend_count; /* local KD scheduler gate; no network workers installed */
    u32 kd_shutdown_event;
    bool kd_shutdown_requested; /* offline KD has no sockets or worker queue to drain */
    WiiTitleLaunch launch;
    bool launch_pending;
    /* May finalize the owned image before ES accepts. False replies with a
     * guest error and leaves the active title running. */
    bool (*validate_launch)(void*,WiiTitleLaunch*);
    void* launch_user;
    GcnDi* di; /* borrowed device; consumer owns storage, time and disc paths */
    WiiDisc* disc; /* borrowed verified partition for explicit disc discovery */
    bool di_initialized;
    bool di_partition_closed; /* Initial disc boot already owns its game partition. */
    bool di_waiting;
    u8 di_wait_kind; /* 1: command completion, 2: actual cover closure */
    u32 di_message,di_fd;
    bool di_immediate;
    u32 di_output;
    WiiFs* fs; /* borrowed isolated NAND profile */
    u32 fs_handles[24];
    u32 es_uids[24]; /* identity captured when each ES descriptor opens */
    u32 keyboard_messages[24]; /* pending asynchronous USB keyboard reads */
    u32 sd_event_message,sd_event_fd; /* empty slot: pending insert notification */
    bool sd_event_cancelled;
    WiiBluetooth* bluetooth;
    WiiHollywood* hollywood;
    WiiNetwork* network; /* owned by the private IOS request queue */
    u32 ncd_lock,ncd_serial; /* opaque lock survives individual NCD descriptor closes */
    u8 ncd_config[WIILLR_NETWORK_CONFIG_SIZE];
    bool ncd_config_valid;
} WiiIosNative;
/* Native service boundary. Unsupported requests complete with their actual
 * error, counted separately from successful work. False retains an invalid
 * transport or memory contract as a terminal failure. */
void wii_ios_native_init(WiiIosNative*);
void wii_ios_native_destroy(WiiIosNative*);
bool wii_ios_native_tick(WiiIosNative*,WiiIpc*,CPUState*);
/* Latch each PPC submission at the actual mailbox write, independently of
 * subsequent control-register writes and asynchronous completions. */
bool wii_ios_native_request(WiiIosNative*,u32 message,u64 cycles);
/* Broadway cycles until the next captured request, or UINT64_MAX if empty. */
u64 wii_ios_native_request_deadline(const WiiIosNative*,u64 cycles);
bool wii_ios_native_stm_event(WiiIosNative*,CPUState*,u32 event);
/* 1: accepted, 0: bounded queue busy (latest state retained for retry),
 * -1: invalid/unavailable contract. Busy never stops the application. */
int wii_ios_native_keyboard_input(WiiIosNative*,const WiiKeyboardReport*);
#endif
