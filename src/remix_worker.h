/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef WIILLR_REMIX_WORKER_H
#define WIILLR_REMIX_WORKER_H
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
/* One job at a time: start the next only when this one is done. The first three
 * are called by the machine owner thread. */
void wii_remix_worker_start(void (*job)(void));
/* Whether the job has returned. True when there was none. */
bool wii_remix_worker_done(bool wait);
/* Finishes the job, then ends the thread. */
void wii_remix_worker_stop(void);
/* Host milliseconds that never go back. For any thread. */
double wii_remix_worker_clock(void);
/* Tests only: another clock, or NULL for the real one. */
void wii_remix_worker_set_clock(double (*clock)(void));
#ifdef __cplusplus
}
#endif
#endif
