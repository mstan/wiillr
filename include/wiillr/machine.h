/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef WIILLR_MACHINE_H
#define WIILLR_MACHINE_H
#include "cpu/cpu.h"
#include "pi/pi.h"
#include "wiillr/ipc.h"
#include "wiillr/ios.h"
#include "wiillr/ios_lle.h"
#include "wiillr/ave.h"
#include "wiillr/hollywood.h"
#include "mi/mi.h"
#include "vi/vi.h"
#include "wiillr/dsp.h"
#include "ai/ai.h"
#include "exi/exi.h"
#include "di/di.h"
#include "si/si.h"
#include "cp/cp.h"
#include "pe/pe.h"
#include "gp/gp.h"
#include "gc_wii/fifo_reader.h"
#include "gcnllr/device_domains.h"
#include "wiillr/pacing.h"
typedef struct {
    GcnPi pi;
    WiiIpc ipc;
    WiiIosNative ios;
    WiiIosLle* ios_lle; /* optional original-code engine, consumer-owned */
    GcnMi mi;
    GcnVi vi;
    WiiDsp dsp;
    GcnAi ai;
    GcnExi exi;
    GcnDi di;
    GcnSi si;
    u64 last_cycles, fields, clock_advances;
    WiiPacing pacing;
    u32 tb_phase;
    u64 mmio_reads, mmio_writes;
    u32 unsupported_address;
    u64 data_faults,interpreted_data_faults;
    bool executing_interpreted;
    u32 gpio_out,gpio_direction;
    WiiAve ave;
    u32 vi_config; /* HW_VI1CFG bit17: region/VISEL selection latch */
    WiiHollywood hollywood;
    GcnCp cp;
    GcnPe pe;
    GcnGp gp;
    GcnFifoStream gx_stream;
    u64 gx_cpu_gather_writes,gx_cpu_gather_bytes,gx_cpu_gather_rejected;
    u64 gx_typed_writes,gx_typed_bursts,gx_empty_services;
    const char* gx_native_owner;
    int (*gx_fifo)(void* user,const u8* bytes,u32 size);
    /* Ordered raw ARGB/depth sample from the selected provider; NULL stops. */
    int (*gx_peek)(void* user,u32 depth,u16 x,u16 y,u32* value);
    void* gx_user;
    CPUState* cpu;
    GcnDeviceDomains domains;
    u64 domain_max_lateness,renewal_limit;
    u64 domain_max_interval[GCN_DOMAIN_COUNT];
    bool idle_memory_serial;
    /* Arbitrary register observers run on the machine owner, between
     * native instructions. PC, MSR and exception state are always live. */
    void (*observe_cpu)(CPUState*);
    /* Optional bounded JSON fragment for the existing paused fingerprint. */
    int (*execution_sample)(char*,unsigned);
} WiiMachine;
void wii_machine_init(WiiMachine* machine, CPUState* cpu);
/* A verified whole graphics initializer may claim the FIFO-free contract.
 * Earlier CPU ingress or pending legacy work rejects ownership. Owner must
 * outlive the machine. Subsequent CPU gather writes count and stop. */
bool wii_machine_claim_native_graphics(WiiMachine*,const char* owner);
void wii_machine_tick(WiiMachine* machine, CPUState* cpu);
bool wii_machine_consume_fifo(WiiMachine*);
bool wii_machine_private_gather(const WiiMachine*);
void wii_machine_gather_write(WiiMachine*,CPUState*,u32 address,u64 value,u8 width);
bool wii_machine_begin_gather(WiiMachine*,CPUState*);
bool wii_machine_native_register(const WiiMachine* m,u32 address,unsigned width,bool writing);
/* Build-selected event owner. Lockstep keeps its original 64-cycle floor. */
#define WII_MACHINE_EVENT_CAP 16384u
/* Native code yields at a block boundary. The exercised catalog's largest
 * block charge is 997 cycles; leave 1024 cycles inside the delivery cap.
 * Qualifying a new catalog also checks its maximum block and the measured
 * AUDIO/IO service intervals. This is not an arbitrary-code timing proof. */
#define WII_MACHINE_POLL_PERIOD (WII_MACHINE_EVENT_CAP-1024u)
void wii_machine_scheduler_init(WiiMachine*,CPUState*);
u64 wii_machine_deadline(WiiMachine*,u64 now);
u64 wii_machine_clock_deadline(const WiiMachine*);
void wii_machine_observe_register(WiiMachine*,CPUState*,u32 physical);
bool wii_machine_service_domains(WiiMachine*,CPUState*);
#endif
