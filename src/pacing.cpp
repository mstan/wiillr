// SPDX-License-Identifier: GPL-3.0-or-later
#include "wiillr/pacing.h"
#include "debug/cost_ring.h"
#if WIILLR_PACING_FIELD
#include "wiillr/audio_host.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>
#include <cstdlib>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
namespace {
struct FieldTimer {
    // Older hosts can reject the high-resolution flag; retain portable sleep.
    HANDLE handle=CreateWaitableTimerExW(nullptr,nullptr,0x00000002,
                                       TIMER_MODIFY_STATE|SYNCHRONIZE);
    ~FieldTimer(){if(handle)CloseHandle(handle);}
};
}
#endif
#endif

// Only the simulation owner sleeps and samples this counter. Keep its
// monotone value across pauses, where the pacing deadline itself resets.
static uint64_t pacing_sleep_ns,pacing_lost_ns;
uint64_t wii_pacing_lost_ns(void) {return pacing_lost_ns;}
uint64_t wii_pacing_sleep_ns(void) {return pacing_sleep_ns;}

void wii_pacing_reset(WiiPacing* pacing) {
    *pacing={};
}

void wii_pacing_on_field(WiiPacing* pacing,double period_seconds) {
#if WIILLR_PACING_FIELD
    using Clock=std::chrono::steady_clock;
    using namespace std::chrono;
    // Development headroom runs keep guest clocks/fields unchanged and remove
    // only the host sleep. Normal launches retain field pacing by default.
    static const bool unpaced=[](){const char* value=std::getenv("WIILLR_UNPACED");
        return value && value[0]=='1' && !value[1];}();
    if(unpaced)return;
    if(!std::isfinite(period_seconds) || period_seconds<=0 || period_seconds>1) {
        wii_pacing_reset(pacing);
        return;
    }
    constexpr uint64_t nanoseconds_per_second=1000000000ull;
    if(period_seconds!=pacing->period_seconds) {
        // VI may change the field period (mode or interlace changes). Keep the
        // running cadence; only the per-field interval changes.
        const RetroFramePacer running=pacing->pacer;
        retro_frame_pacer_init(&pacing->pacer,nanoseconds_per_second,1.0/period_seconds);
        if(!pacing->pacer.period) {
            wii_pacing_reset(pacing);
            return;
        }
        pacing->pacer.next=running.next;
        pacing->pacer.active=running.active;
        pacing->period_seconds=period_seconds;
    }
    const double missing_ms=wii_audio_release_field();
    const uint64_t now=uint64_t(duration_cast<nanoseconds>(Clock::now().time_since_epoch()).count());
    // Preserve the normal one-field jitter tolerance. On larger overruns
    // a primed stream can use already accrued lateness to refill, never
    // more than its actual missing PCM or 50ms. No additional debt is created by
    // low fill alone. Pausing or changing sessions resets this schedule.
    auto& frame=pacing->pacer;
    uint64_t anchor=now;
    if(frame.active && now>frame.next && now-frame.next>frame.period) {
        const auto late=now-frame.next;
        const auto retain=std::min(late,uint64_t(std::min(missing_ms,50.)*1e6));
#if GCN_COST_RING_ENABLED || WIILLR_DEVELOPMENT
        pacing_lost_ns+=late-retain;
#endif
        if(retain) {
            // Advance the cadence at its corrected phase, bypassing the
            // shared pacer's reset on a full-period overrun. Only the real
            // wall clock below may decide whether to sleep.
            frame.next=now-retain;
            anchor=frame.next;
        }
    }
    const uint64_t deadline=retro_frame_pacer_deadline(&frame,anchor);
    if(deadline<=now)return;
    const Clock::time_point target{duration_cast<Clock::duration>(nanoseconds(deadline))};
#ifdef _WIN32
    static thread_local FieldTimer timer;
    const auto remaining=target-Clock::now();
    if(remaining<=Clock::duration::zero())return;
    const auto ticks=duration_cast<duration<int64_t,std::ratio<1,10000000>>>(remaining).count();
    LARGE_INTEGER due;
    due.QuadPart=-ticks;
    if(timer.handle && ticks>0 && SetWaitableTimer(timer.handle,&due,0,nullptr,nullptr,FALSE)) {
#if GCN_COST_RING_ENABLED || WIILLR_DEVELOPMENT
        const auto wait_started=Clock::now();
#endif
        const DWORD result=WaitForSingleObject(timer.handle,INFINITE);
#if GCN_COST_RING_ENABLED || WIILLR_DEVELOPMENT
        const auto elapsed_ns=uint64_t(duration_cast<nanoseconds>(Clock::now()-wait_started).count());
        pacing_sleep_ns+=elapsed_ns;
#if GCN_COST_RING_ENABLED
        gcn_cost_note_pacing_wait_ns(elapsed_ns);
#endif
#endif
        if(result==WAIT_OBJECT_0)return;
    }
#endif
#if GCN_COST_RING_ENABLED || WIILLR_DEVELOPMENT
    const auto wait_started=Clock::now();
#endif
    std::this_thread::sleep_until(target);
#if GCN_COST_RING_ENABLED || WIILLR_DEVELOPMENT
    const auto elapsed_ns=uint64_t(duration_cast<nanoseconds>(Clock::now()-wait_started).count());
    pacing_sleep_ns+=elapsed_ns;
#if GCN_COST_RING_ENABLED
    gcn_cost_note_pacing_wait_ns(elapsed_ns);
#endif
#endif
#else
    (void)pacing;
    (void)period_seconds;
#endif
}
