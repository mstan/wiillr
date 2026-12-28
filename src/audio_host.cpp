// SPDX-License-Identifier: GPL-3.0-or-later
// Host output for the guest AI/DSP stream on the shared recomp-audio-core
// bridge. The guest thread pushes converted PCM under the SDL stream lock; the
// device callback pulls the device's exact request under the same lock.
#include "wiillr/audio_host.h"
#include "remote_speaker.hpp"
#include <recomp_audio.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#endif
#if WIILLR_HOST_AUDIO_SDL3
#include <SDL3/SDL.h>
#endif

namespace {
constexpr int Channels=2;
// Keep at most 4 ms at the normal 32 kHz source rate. A field
// boundary also publishes all accrued PCM before host pacing sleeps.
constexpr uint32_t BatchFrames=128;
// Below this fill an underrun means the bridge's concealment was exhausted.
constexpr double DrainedMs=12.0;

WiiAudioStats stats;
std::atomic<uint32_t> gain{100};
bool unpaced;
std::array<int16_t,BatchFrames*Channels> batch;
uint32_t batch_frames;
#if WIILLR_HOST_AUDIO_SDL3
uint64_t released_frames;
#endif
FILE* capture;
uint64_t capture_limit;

#if WIILLR_HOST_AUDIO_SDL3
SDL_AudioStream* stream;
recomp_audio* bridge;
bool sdl_audio;
uint64_t seen_underruns;
rab_stats past{};
// The stream lock owns these counters. Keep them separate from producer
// stats so a paused observer can take a consistent bridge snapshot.
struct {
    uint64_t total,requested,queued,priming;
    double prime_ms;
    bool primed;
} delivery{};
unsigned holds;

void SDLCALL pull(void*,SDL_AudioStream* output,int additional,int total) {
    // SDL holds the stream lock around this callback.
    std::array<int16_t,1024*Channels> block;
    const uint32_t level=gain.load(std::memory_order_relaxed);
    if(total>0)delivery.total+=uint32_t(total)/uint32_t(sizeof(int16_t)*Channels);
    const int request=additional/int(sizeof(int16_t)*Channels);
    if(request<=0)return;
    delivery.requested+=uint32_t(request);
    for(int frames=request;frames>0;) {
        const int count=std::min(frames,int(block.size()/Channels));
        recomp_audio_pull(bridge,block.data(),count);
        if(!delivery.primed) {
            // The bounded profile latches at the beginning of a pull.
            // last_fill_ms is that exact sample, before consumption. A
            // later dip does not mean silence unless the bridge resets.
            rab_stats now{};recomp_audio_stats(bridge,&now);
            delivery.primed=now.last_fill_ms>=delivery.prime_ms;
            if(!delivery.primed)delivery.priming+=uint32_t(count);
        }
        if(level<100)
            for(int i=0;i<count*Channels;++i)block[i]=int16_t(int32_t(block[i])*int32_t(level)/100);
        if(!SDL_PutAudioStreamData(output,block.data(),count*int(sizeof(int16_t))*Channels))return;
        delivery.queued+=uint32_t(count);
        frames-=count;
    }
}

void accumulate_and_reset() {
    rab_stats now{};recomp_audio_stats(bridge,&now);
    past.pushed_frames+=now.pushed_frames;past.pulled_frames+=now.pulled_frames;
    past.underrun_events+=now.underrun_events;past.overflow_drops+=now.overflow_drops;
    past.stretch_events+=now.stretch_events;past.stretch_frames+=now.stretch_frames;
    recomp_audio_reset(bridge);seen_underruns=0;delivery.primed=false;
}

void observe_locked(WiiAudioStats* out) {
    rab_stats now{};recomp_audio_stats(bridge,&now);
    out->pushed_frames=past.pushed_frames+now.pushed_frames;
    out->pulled_frames=past.pulled_frames+now.pulled_frames;
    out->underrun_events=past.underrun_events+now.underrun_events;
    out->overflow_drops=past.overflow_drops+now.overflow_drops;
    out->stretch_events=past.stretch_events+now.stretch_events;
    out->stretch_frames=past.stretch_frames+now.stretch_frames;
    out->fill_ms=recomp_audio_fill_ms(bridge);
    out->total_frames=delivery.total;
    out->requested_frames=delivery.requested;
    out->queued_frames=delivery.queued;
    out->priming_frames=delivery.priming;
}

bool open_device(uint32_t source_rate) {
    if(!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        std::fprintf(stderr,"wii audio: SDL audio unavailable: %s\n",SDL_GetError());return false;
    }
    sdl_audio=true;
    SDL_AudioSpec preferred{};int frames=0;
    if(!SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK,&preferred,&frames) || preferred.freq<=0) {
        std::fprintf(stderr,"wii audio: no playback device: %s\n",SDL_GetError());return false;
    }
    // The stream carries the device's own rate, so SDL does no resampling;
    // the shared bridge converts the guest rate to it.
    const SDL_AudioSpec spec{SDL_AUDIO_S16,Channels,preferred.freq};
    rab_config config;rab_config_defaults(&config);
    // Bounded concealment: pauses and host menus fade to silence rather than
    // looping the last audio.
    config.delivery_profile=RECOMP_AUDIO_GBA;config.channels=Channels;
    config.source_rate=source_rate;config.host_rate=preferred.freq;
    released_frames=0;holds=0;delivery={};delivery.prime_ms=std::max(config.preroll_ms,config.target_ms);
    bridge=recomp_audio_create(&config);
    if(!bridge) {
        std::fprintf(stderr,"wii audio: the shared audio bridge refused %u Hz -> %d Hz\n",source_rate,preferred.freq);
        return false;
    }
    stream=SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK,&spec,pull,nullptr);
    if(!stream) {
        std::fprintf(stderr,"wii audio: output open failed: %s\n",SDL_GetError());return false;
    }
    stats.device_rate=uint32_t(preferred.freq);
    if(!SDL_ResumeAudioStreamDevice(stream)) {
        std::fprintf(stderr,"wii audio: output start failed: %s\n",SDL_GetError());return false;
    }
    return true;
}

void close_device() {
    wii_speaker_close();
    // Stop the callback before releasing the bridge it reads.
    if(stream){SDL_DestroyAudioStream(stream);stream=nullptr;}
    if(bridge){
        observe_locked(&stats);
        recomp_audio_destroy(bridge);bridge=nullptr;
    }
    if(sdl_audio){SDL_QuitSubSystem(SDL_INIT_AUDIO);sdl_audio=false;}
    holds=0;past={};seen_underruns=0;
}

void deliver(const int16_t* samples,uint32_t frames) {
    if(!stream || !bridge || !frames)return;
    SDL_LockAudioStream(stream);
    rab_stats now{};recomp_audio_stats(bridge,&now);
    if(now.underrun_events!=seen_underruns) {
        seen_underruns=now.underrun_events;
        // A stall that outlasted concealment restarts delivery behind a full
        // startup cushion instead of underrunning until the servo catches up.
        if(recomp_audio_fill_ms(bridge)<DrainedMs){accumulate_and_reset();++stats.recoveries;}
    }
    recomp_audio_push(bridge,samples,int(frames));
    SDL_UnlockAudioStream(stream);
}
#endif

void put_le32(uint8_t* out,uint32_t value){for(unsigned i=0;i<4;++i)out[i]=uint8_t(value>>(i*8));}

bool capture_header() {
    uint8_t header[44]={0};
    std::memcpy(header,"RIFF",4);put_le32(header+4,36u+uint32_t(stats.capture_frames)*4u);
    std::memcpy(header+8,"WAVEfmt ",8);put_le32(header+16,16);
    header[20]=1;header[22]=2;put_le32(header+24,stats.sample_rate);put_le32(header+28,stats.sample_rate*4u);
    header[32]=4;header[34]=16;std::memcpy(header+36,"data",4);put_le32(header+40,uint32_t(stats.capture_frames)*4u);
    return std::fseek(capture,0,SEEK_SET)==0 && std::fwrite(header,1,44,capture)==44;
}
void capture_close() {
    if(!capture)return;
    if(!capture_header())stats.capture_failed=true;
    if(std::fclose(capture))stats.capture_failed=true;
    capture=nullptr;
}
bool capture_start(uint32_t rate) {
    const char* path=std::getenv("GCN_AUDIO_CAPTURE");
    if(!path || !*path)return false;
    const char* limit=std::getenv("GCN_AUDIO_CAPTURE_FRAMES");
    capture_limit=limit && *limit?std::strtoull(limit,nullptr,10):uint64_t(rate)*30u;
    // WAV uses 32-bit lengths. Bound diagnostics to at most ten minutes.
    if(!capture_limit || capture_limit>uint64_t(rate)*600u){stats.capture_failed=true;return false;}
    // Captures are new evidence; never truncate an existing file or save.
#ifdef _WIN32
    const int descriptor=_open(path,_O_WRONLY|_O_CREAT|_O_EXCL|_O_BINARY,_S_IREAD|_S_IWRITE);
    capture=descriptor<0?nullptr:_fdopen(descriptor,"wb");
    if(descriptor>=0 && !capture)_close(descriptor);
#else
    capture=std::fopen(path,"wbx");
#endif
    if(!capture || !capture_header()) {
        stats.capture_failed=true;
        if(capture){std::fclose(capture);capture=nullptr;}
        std::fprintf(stderr,"wii audio: could not create capture %s\n",path);return false;
    }
    return true;
}
void capture_samples(const uint8_t* source,uint32_t bytes) {
    uint8_t converted[1024];
    while(capture && bytes>=4u && stats.capture_frames<capture_limit) {
        uint32_t frames=bytes/4u;
        if(frames>sizeof converted/4u)frames=sizeof converted/4u;
        if(frames>capture_limit-stats.capture_frames)frames=uint32_t(capture_limit-stats.capture_frames);
        for(uint32_t i=0;i<frames;++i) {
            const uint8_t* p=source+i*4u;
            // Guest R/L big-endian -> WAV L/R little-endian.
            converted[i*4u]=p[3];converted[i*4u+1]=p[2];converted[i*4u+2]=p[1];converted[i*4u+3]=p[0];
            bool signal=false;
            for(uint32_t channel=0;channel<2;++channel) {
                const int16_t sample=int16_t(uint16_t(p[channel*2u])<<8|p[channel*2u+1]);
                const uint32_t amplitude=sample<0?uint32_t(-int32_t(sample)):uint32_t(sample);
                if(amplitude>stats.capture_peak)stats.capture_peak=amplitude;
                signal|=sample!=0;
            }
            stats.capture_signal_frames+=signal;
        }
        if(std::fwrite(converted,4,frames,capture)!=frames){stats.capture_failed=true;capture_close();return;}
        stats.capture_frames+=frames;source+=frames*4u;bytes-=frames*4u;
    }
    if(capture && stats.capture_frames==capture_limit)capture_close();
}

void flush_batch() {
#if WIILLR_HOST_AUDIO_SDL3
    deliver(batch.data(),batch_frames);
#endif
    batch_frames=0;
}
}

extern "C" uint32_t wii_audio_convert_be_s16(int16_t* dst,const uint8_t* src,uint32_t bytes) {
    if(!dst || !src)return 0;
    bytes-=bytes%4u;
    for(uint32_t i=0;i<bytes;i+=4u) {
        // Dolphin Mixer::PushSamples: guest input is BE R/L, host output L/R.
        dst[i/2u]=int16_t(uint16_t(src[i+2u])<<8|src[i+3u]);
        dst[i/2u+1u]=int16_t(uint16_t(src[i])<<8|src[i+1u]);
    }
    return bytes;
}

extern "C" bool wii_audio_start(uint32_t sample_rate) {
    capture_close();
    stats={};stats.pcm_hash=14695981039346656037ull;batch_frames=0;
    const char* audio=std::getenv("GCN_AUDIO");const char* window=std::getenv("GCN_WINDOW");
    const bool requested=audio && *audio?*audio!='0':(window && *window && *window!='0');
    stats.enabled=requested;
    const char* mute=std::getenv("GCN_AUDIO_MUTE");
    stats.output_muted=mute && *mute && *mute!='0';
    stats.output_volume=100;
    const char* level=std::getenv("GCN_AUDIO_VOLUME");
    if(level && *level) {
        char* end;const long value=std::strtol(level,&end,10);
        if(*end || value<0 || value>100){std::fprintf(stderr,"wii audio: GCN_AUDIO_VOLUME must be 0..100\n");return false;}
        stats.output_volume=uint32_t(value);
    }
    gain.store(stats.output_muted?0u:stats.output_volume,std::memory_order_relaxed);
    const char* headroom=std::getenv("WIILLR_UNPACED");
    // Unpaced headroom runs have no host clock to match; their PCM is counted
    // and captured but not delivered.
    unpaced=headroom && headroom[0]=='1' && !headroom[1];
    stats.sample_rate=sample_rate;
    const bool capturing=capture_start(sample_rate);
    if(!requested)return capturing;
#if WIILLR_HOST_AUDIO_SDL3
    if(!open_device(sample_rate)){close_device();return false;}
    stats.device_open=true;
    std::fprintf(stdout,"wii audio: output ready (%u Hz guest -> %u Hz device, recomp-audio-core)\n",
        sample_rate,stats.device_rate);
    return true;
#else
    std::fprintf(stderr,"wii audio: this build has no SDL3 host audio output; PCM is counted and captured only\n");
    return capturing;
#endif
}

extern "C" void wii_audio_submit_be_s16(void* user,const uint8_t* samples,uint32_t bytes) {
    if(!samples || bytes<4u)return;
    bytes-=bytes%4u;
    stats.emulated_frames+=bytes/4u;
    for(uint32_t i=0;i<bytes;++i){stats.pcm_hash^=samples[i];stats.pcm_hash*=1099511628211ull;}
    capture_samples(samples,bytes);
    if(!stats.device_open)return;
    if(unpaced){stats.skipped_frames+=bytes/4u;return;}
    while(bytes) {
        const uint32_t frames=std::min(bytes/4u,BatchFrames-batch_frames);
        wii_audio_convert_be_s16(batch.data()+batch_frames*Channels,samples,frames*4u);
        if(user)wii_speaker_mix(*static_cast<WiiBluetooth**>(user),batch.data()+batch_frames*Channels,
                                frames,gain.load(std::memory_order_relaxed));
        batch_frames+=frames;samples+=frames*4u;bytes-=frames*4u;
        if(batch_frames==BatchFrames)flush_batch();
    }
}

extern "C" double wii_audio_release_field(void) {
#if WIILLR_HOST_AUDIO_SDL3
    if(!stream || !bridge || holds || unpaced || stats.emulated_frames==released_frames)return 0;
    released_frames=stats.emulated_frames;
    if(batch_frames)flush_batch();
    SDL_LockAudioStream(stream);
    const double shortfall=delivery.primed ? delivery.prime_ms-recomp_audio_fill_ms(bridge) : 0.;
    SDL_UnlockAudioStream(stream);
    return std::max(0.,shortfall);
#else
    return 0;
#endif
}

extern "C" void wii_audio_get_stats(WiiAudioStats* out) {
    if(!out)return;
    *out=stats;
#if WIILLR_HOST_AUDIO_SDL3
    if(stream && bridge){SDL_LockAudioStream(stream);observe_locked(out);SDL_UnlockAudioStream(stream);}
#endif
}

extern "C" bool wii_audio_hold(WiiAudioHold owner,bool active) {
    if(owner!=WII_AUDIO_HOLD_SIMULATION && owner!=WII_AUDIO_HOLD_SETTINGS)return false;
#if WIILLR_HOST_AUDIO_SDL3
    if(!stream)return true;
    const unsigned next=active ? holds|unsigned(owner) : holds&~unsigned(owner);
    // Same pause contract as recomp_audio_aurora_pause. Do not take the
    // stream lock around a device operation. Keep the resampler, pending
    // producer tail, queued PCM and saved gain intact until the last owner
    // resumes. A session restart destroys the stream instead.
    if(bool(next)!=bool(holds) &&
       !(next ? SDL_PauseAudioStreamDevice(stream) : SDL_ResumeAudioStreamDevice(stream))) {
        std::fprintf(stderr,"wii audio: device %s failed: %s\n",next?"pause":"resume",SDL_GetError());
        return false;
    }
    if(next && !holds && batch_frames)flush_batch();
    if(bool(next)!=bool(holds))wii_speaker_pause(bool(next));
    holds=next;
#else
    (void)active;
#endif
    return true;
}

extern "C" bool wii_audio_set_volume(uint32_t percent) {
    if(percent>100u)return false;
    stats.output_volume=percent;
    gain.store(stats.output_muted?0u:percent,std::memory_order_relaxed);
    return true;
}

extern "C" void wii_audio_stop(void) {
    capture_close();
#if WIILLR_HOST_AUDIO_SDL3
    if(batch_frames)flush_batch();
    close_device();
#endif
    batch_frames=0;
    if(stats.device_open) {
        std::fprintf(stdout,"wii audio: stopped (emulated=%llu pushed=%llu pulled=%llu underruns=%llu "
            "overflow_drops=%llu stretch_events=%llu recoveries=%llu skipped=%llu)\n",
            (unsigned long long)stats.emulated_frames,(unsigned long long)stats.pushed_frames,
            (unsigned long long)stats.pulled_frames,(unsigned long long)stats.underrun_events,
            (unsigned long long)stats.overflow_drops,(unsigned long long)stats.stretch_events,
            (unsigned long long)stats.recoveries,(unsigned long long)stats.skipped_frames);
    }
    stats.device_open=false;
}
