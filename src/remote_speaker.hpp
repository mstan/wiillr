// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
struct WiiBluetooth;
void wii_speaker_mix(WiiBluetooth*,int16_t*,uint32_t,uint32_t);
void wii_speaker_pause(bool paused);
void wii_speaker_close();
