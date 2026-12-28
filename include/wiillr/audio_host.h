/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Host delivery of the guest's real AI/DSP audio DMA stream. The AID supplies
 * interleaved big-endian signed 16-bit R/L PCM. Device-rate resampling, the
 * bounded ring, drift control, the startup gate and stall concealment come
 * from the pinned recomp-audio-core bridge; the SDL3 output stream belongs to
 * this engine. The VI field pacer owns the guest cadence: delivery never
 * blocks the guest, and the bridge absorbs the host/guest clock drift.
 */
#ifndef WIILLR_AUDIO_HOST_H
#define WIILLR_AUDIO_HOST_H
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool enabled;          /* host output requested (GCN_AUDIO / GCN_WINDOW) */
    bool device_open;      /* an SDL output stream and bridge exist */
    bool output_muted;     /* GCN_AUDIO_MUTE: device runs, output is silent */
    uint32_t sample_rate;  /* guest source rate */
    uint32_t device_rate;  /* host device rate the bridge resamples to */
    uint32_t output_volume;/* host gain 0..100; guest PCM is unchanged */
    uint64_t emulated_frames; /* actual AID PCM delivered, including with output off */
    uint64_t pcm_hash;        /* FNV-1a64 of ordered big-endian R/L PCM */
    uint64_t capture_frames,capture_signal_frames;
    uint32_t capture_peak;
    bool capture_failed;
    /* recomp-audio-core bridge counters, accumulated across resets */
    uint64_t pushed_frames,pulled_frames,underrun_events,overflow_drops;
    uint64_t stretch_events,stretch_frames,recoveries,skipped_frames;
    double fill_ms;
    /* Device-rate output, before gain. A pulled frame can be live,
     * concealed, a primed fade/hold, or silence while re-priming. */
    uint64_t total_frames,requested_frames,queued_frames,priming_frames;
} WiiAudioStats;

/* Default-on with GCN_WINDOW=1; default-off for headless/oracle runs.
 * GCN_AUDIO=1 or 0 overrides that policy. GCN_AUDIO_CAPTURE optionally writes
 * bounded WAV evidence of the producer PCM, including with output disabled.
 * GCN_AUDIO_VOLUME=0..100 sets the host gain (default 100). Call start, submit
 * and stop from the producer (guest) thread. */
bool wii_audio_start(uint32_t sample_rate);
void wii_audio_stop(void);
/* Producer-thread owners. These are idempotent holds on a running
 * stream, not a reset or discontinuity. Keep PCM queued on pause. */
typedef enum { WII_AUDIO_HOLD_SIMULATION=1, WII_AUDIO_HOLD_SETTINGS=2 } WiiAudioHold;
bool wii_audio_hold(WiiAudioHold owner,bool active);
/* WiiDsp output sink. Optional user points to the current IOS Bluetooth
 * device pointer. `bytes` is normally one 32-byte AID block. */
void wii_audio_submit_be_s16(void* user,const uint8_t* samples,uint32_t bytes);
/* Producer thread only. Read up to frames of mono 32 kHz PCM for Remote
 * index 0..3 after speaker volume. Return frames consumed, no padding. */
struct WiiBluetooth;
uint32_t wii_bluetooth_read_speaker(struct WiiBluetooth*,uint32_t index,int16_t* mono,uint32_t frames);
/* Big-endian R/L -> native-endian interleaved L/R signed 16-bit. */
uint32_t wii_audio_convert_be_s16(int16_t* dst,const uint8_t* src,uint32_t bytes);
/* Publish the last partial block before a VI wait. Returns the live
 * stream's shortfall from its existing target in ms, zero while idle. */
double wii_audio_release_field(void);
void wii_audio_get_stats(WiiAudioStats* out);
/* Live host gain, 0..100. Never changes guest PCM, capture or counters. */
bool wii_audio_set_volume(uint32_t percent);
/* Producer thread only. Zero pad ID selects the regular audio fallback. */
void wii_audio_remote_fallback(bool allowed);
void wii_audio_remote_pad(uint32_t index,uint32_t id);

#ifdef __cplusplus
}
#endif
#endif
