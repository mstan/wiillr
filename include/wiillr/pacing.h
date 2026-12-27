/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef WIILLR_PACING_H
#define WIILLR_PACING_H
#include <stdint.h>
#include <retro_presentation/pacing.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Host-only state. VI supplies the period; guest clocks remain untouched.
 * The shared recomp-presentation-core frame pacer owns the deadlines. */
typedef struct {
    RetroFramePacer pacer;
    double period_seconds;
} WiiPacing;
void wii_pacing_reset(WiiPacing*);
uint64_t wii_pacing_sleep_ns(void);
uint64_t wii_pacing_lost_ns(void);
void wii_pacing_on_field(WiiPacing*, double period_seconds);

#ifdef __cplusplus
}
#endif
#endif
