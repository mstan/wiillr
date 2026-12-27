/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef WIILLR_NATIVE_H
#define WIILLR_NATIVE_H
#include "cpu/cpu.h"
#include "cpu/overlay_module.h"
void wii_native_install(void);
#if WIILLR_FUNCTIONS
/* Return false when this PC belongs to the ordinary checked page owner. */
bool wii_native_session(CPUState*,bool (*renew)(void*),bool (*step)(void*,u32),void* host);
#endif
const GcnOverlayModule* wii_native_module(void);
bool wii_native_call(CPUState* cpu,u32 address);
/* Restore native dispatch bookkeeping after an escaped guest data fault. */
void wii_native_fault_unwind(void);
void wii_native_set_stop_pc(u32);
u64 wii_native_chained_dispatches(void);
#if WIILLR_PAGE_COST
void wii_native_page_boundary(const CPUState*,bool enter);
#endif
void wii_native_summary(void);
#endif
