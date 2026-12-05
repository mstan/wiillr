/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef WIILLR_GUEST_FAULT_H
#define WIILLR_GUEST_FAULT_H
#include "cpu/cpu.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef void (*WiiGuestCode)(CPUState*,void*);
/* False means a precise guest fault was delivered. All intervening C guest
 * frames require exception propagation; C++ host-service destructors unwind.
 * Nested execution for the same CPU propagates to the outer invocation. */
bool wii_guest_execute(CPUState*,WiiGuestCode,void*);
bool wii_guest_active(const CPUState*);
/* Device callbacks suspend CPU-access attribution. A bus error is recorded
 * on the innermost host operation and returned to its device-specific owner;
 * it never unwinds a C device-domain callback or raises a guest DSI. */
bool wii_host_execute(CPUState*,WiiGuestCode,void*);
bool wii_host_bus_error(CPUState*);
enum {WII_EVENT_DATA_FAULT=0x100};
#if defined(__cplusplus)
[[noreturn]]
#elif defined(_MSC_VER)
__declspec(noreturn)
#else
_Noreturn
#endif
void wii_guest_data_fault(CPUState*,u32 address,u32 cia,bool write);
#ifdef __cplusplus
}
#endif
#endif
