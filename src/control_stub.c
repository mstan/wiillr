/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Ordinary player builds have no diagnostic transport or listener. */
#include "wiillr/control.h"

WiiControl* wii_control_start(CPUState* cpu,WiiMachine* machine,WiiGx* gx,
                            WiiBluetoothInput* input,bool* pending,
                            const GcnOverlayModule* native_module) {
  (void)cpu;(void)machine;(void)gx;(void)input;(void)pending;(void)native_module;
  return 0;
}
u64 wii_control_deadline(const WiiControl* control,u64 deadline) {
  (void)control;return deadline;
}
u64 wii_control_next_poll(const WiiControl* control) {
  (void)control;return UINT64_MAX;
}
bool wii_control_poll(WiiControl* control) {(void)control;return true;}
bool wii_control_quit_requested(WiiControl* control) {(void)control;return false;}
void wii_control_stop(WiiControl* control) {(void)control;}
