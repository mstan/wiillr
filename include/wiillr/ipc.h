/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef WIILLR_IPC_H
#define WIILLR_IPC_H
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
    uint32_t ppc_message, arm_message;
    uint32_t ppc_flags, ppc_mask, arm_flags, arm_mask;
    uint8_t x, y, ix, iy;
    uint64_t interrupt_at;
    bool interrupt_scheduled;
} WiiIpc;
void wii_ipc_init(WiiIpc* ipc);
/* Message/control and interrupt flag/mask pairs are mapped for both
 * directions. The gap between them includes other Hollywood registers. */
static inline bool wii_ipc_register(uint32_t offset) {
    return !(offset&3u) && (offset<0x10u || offset-0x30u<0x10u);
}
bool wii_ipc_read(WiiIpc* ipc, uint32_t offset, uint32_t* value);
bool wii_ipc_write(WiiIpc* ipc, uint32_t offset, uint32_t value, uint64_t ppc_cycles);
void wii_ipc_tick(WiiIpc* ipc, uint64_t ppc_cycles);
bool wii_ipc_ppc_interrupt(const WiiIpc* ipc);
bool wii_ipc_arm_interrupt(const WiiIpc* ipc);
/* The receiver must acknowledge both mailbox bits and the latched interrupt
 * before the producer may publish another ACK or reply. */
bool wii_ipc_ready(const WiiIpc* ipc);
#ifdef __cplusplus
}
#endif
#endif
