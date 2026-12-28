/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Maintained DSP engine with shared ARAM and paced audio-DMA state machines.
 * PCM retirement is counted; the consumer may attach the shared host sink. */
#include "wiillr/dsp.h"
#include "gc_wii/dsp_clock.h"
#include "cpu/native_code.h"
#include "memory/reservation.h"
#include "debug/cost_ring.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#if WIILLR_DSP_TRACE
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif
static unsigned trace_left;
static u16 trace_cpu_high,trace_dsp_high;
static void trace_event(const WiiDsp* d,const char* event,u32 value) {
    if(!trace_left)return;
    --trace_left;
    char line[192];
    const int size=snprintf(line,sizeof line,"[wii-dsp-contract] {\"event\":\"%s\",\"cycles\":%llu,\"value\":%u,\"csr\":%u}\n",
        event,(unsigned long long)d->cpu->cycles,value,d->registers.csr);
    if(size<=0 || size>=(int)sizeof line){trace_left=0;return;}
    /* One low-level write keeps the record whole beside foreign GPU loggers. */
#ifdef _WIN32
    if(_write(_fileno(stderr),line,(unsigned)size)!=size)trace_left=0;
#else
    if(write(fileno(stderr),line,(size_t)size)!=size)trace_left=0;
#endif
}
#else
#define trace_event(...) ((void)0)
#endif

static bool prepare(void* user, u32 offset, u32 size, bool writing) {
    WiiDsp* d = user;
    (void)writing;
    if(offset>=0x10000000u && offset-0x10000000u<=d->cpu->mem2_size)
        return size<=d->cpu->mem2_size-(offset-0x10000000u);
    return offset <= d->cpu->ram_size && size <= d->cpu->ram_size - offset;
}
static bool written(void* user, u32 offset, u32 size) {
    WiiDsp* d = user;
    if (!prepare(user, offset, size, true)) return false;
    gcn_reservation_written(d->cpu,offset,size);
    gcn_native_code_invalidate(offset, size);
    return true;
}
static u64 timebase(void* user) { return ((WiiDsp*)user)->cpu->timebase; }
static void interrupt(void* user) {
    WiiDsp* d=user;d->registers.csr |= GCN_DSP_CSR_DSPINT;
    trace_event(d,"irq",GCN_DSP_CSR_DSPINT);
}
static void audio(void* user,const u8* samples,u32 bytes) {
    WiiDsp* d=user;d->audio_frames+=bytes/4;
    for(u32 n=0;n<bytes;n++)if(samples[n])++d->audio_nonzero_bytes;
    if(d->output_sink)d->output_sink(d->output_user,samples,bytes);
}

bool wii_dsp_start(WiiDsp* d, CPUState* cpu, const u8* irom, const u8* coef) {
    memset(d, 0, sizeof *d);
    gcn_dsp_reset_registers(&d->registers);
    d->cpu = cpu;
#if WIILLR_DSP_TRACE
    trace_left=512;trace_cpu_high=trace_dsp_high=0;
#endif
    d->registers.audio_sink=audio;d->registers.audio_user=d;
    d->aram = calloc(1, 0x1000000);
    if (!d->aram) return false;
    GcnDspEngineConfig config = {0};
    config.mem1=cpu->ram; config.mem1_size=cpu->ram_size;
    config.aram=d->aram; config.aram_size=0x1000000;
    config.irom=irom; config.irom_size=irom?8192:0;
    config.coef=coef; config.coef_size=coef?4096:0;
    config.user=d; config.prepare=prepare; config.written=written;
    config.timebase=timebase; config.interrupt=interrupt;
    config.wii=true; config.mem2=cpu->mem2; config.mem2_size=cpu->mem2_size;
    d->engine = gcn_dsp_engine_create(&config);
    if (!d->engine) { free(d->aram); d->aram=NULL; return false; }
    return true;
}
void wii_dsp_stop(WiiDsp* d) {
    if (d->engine) gcn_dsp_engine_destroy(d->engine);
    free(d->aram);
    d->engine=NULL; d->aram=NULL;
}
static bool register_span(const WiiDsp* d,u32 offset,unsigned size) {
    return d->engine && (size==2 || size==4) && !(offset&(size-1u)) && offset<=GCN_DSP_SIZE-size;
}

/* The host task service owns these complete transactions. Its failure is
 * terminal, not an unmapped guest register that can be tried a second time.
 * Never admit a CPU write to the DSP-owned side or a mixed control span. */
static bool task_register(u32 offset,unsigned width,bool writing) {
#if WIILLR_PACKAGE_DSP_HLE
    return (offset<8 && (!writing || offset<4)) ||
           (offset==GCN_DSP_CSR && width==2);
#else
    (void)offset;(void)width;(void)writing;
    return false;
#endif
}
static void task_failure(WiiDsp* d,u32 offset,bool writing) {
    fprintf(stderr,"DSP host task %s failed at register %04x\n",writing?"write":"read",offset);
    d->cpu->halted=true;
}
bool wii_dsp_native_register(const WiiDsp* d,u32 offset,unsigned width,bool writing) {
    if(!register_span(d,offset,width))return false;
    if(task_register(offset,width,writing))return true;
    /* Mail/control and ARAM transfer can reject after entering the DSP.
     * Keep the whole operation, including both halves, under its fault
     * guard. The remaining registers have unconditional bus handlers. */
    for(unsigned i=0;i<width;i+=2u) {
        const u32 at=offset+i;
        if(at<=6 || at==GCN_DSP_CSR || (writing && at==GCN_DSP_AR_CNT_LO))return false;
    }
    return true;
}

static bool read16(WiiDsp* d, u32 offset, u16* value) {
    if (offset <= 6) {
        const bool ok=gcn_dsp_engine_read_mail(d->engine,offset<4,(offset&2)!=0,value);
#if WIILLR_DSP_TRACE
        if(ok && offset==4)trace_dsp_high=*value;
        if(ok && offset==6 && (trace_dsp_high&0x8000u))
            trace_event(d,"dsp-mail",(u32)trace_dsp_high<<16|*value);
#endif
        return ok;
    }
    if (offset == GCN_DSP_CSR) {
        u16 control;
        if (!gcn_dsp_engine_read_control(d->engine, &control)) return false;
        *value=(control & GCN_DSP_CONTROL_MASK) | d->registers.csr |
               (d->registers.dma_active ? GCN_DSP_CSR_DMA:0);
        return true;
    }
    if(offset>=GCN_DSP_AID_START_HI && offset<=GCN_DSP_AID_BLOCKS_LEFT) {
        *value=gcn_dsp_aid_read16(&d->registers,offset);return true;
    }
    *value=gcn_dsp_reg_read16(&d->registers, offset);
    return true;
}
bool wii_dsp_read(WiiDsp* d, u32 offset, u8 size, u64* value) {
    if(!register_span(d,offset,size))return false;
    const unsigned previous=gcn_cost_enter(GCN_COST_DSP);
    u16 high, low;
    bool ok=read16(d, offset, &high);
    if (ok && size == 2) *value=high;
    else if(ok) {
        ok=read16(d, offset+2, &low);
        if(ok)*value=(u32)high<<16 | low;
    }
    gcn_cost_leave(previous);
    if(!ok && task_register(offset,size,false)) {
        task_failure(d,offset,false);
        *value=0;
        return true;
    }
    return ok;
}
static bool write16(WiiDsp* d, u32 offset, u16 value) {
    if (offset < 4) {
        const bool ok=gcn_dsp_engine_write_mail(d->engine,offset==2,value);
#if WIILLR_DSP_TRACE
        if(ok && offset==0)trace_cpu_high=value;
        if(ok && offset==2)trace_event(d,"cpu-mail",(u32)trace_cpu_high<<16|value);
#endif
        return ok;
    }
    if (offset == 4 || offset == 6) return false; /* DSP-owned mailbox */
    if (offset == GCN_DSP_CSR) {
        if (!gcn_dsp_engine_write_control(d->engine, value & GCN_DSP_CONTROL_MASK)) return false;
        /* Interrupt masks are writable; interrupt status is W1C. */
        d->registers.csr=(d->registers.csr & 0xa8u & ~value) | (value & 0x150u);
        trace_event(d,"control",value);
        return true;
    }
    if(offset>=GCN_DSP_AID_START_HI && offset<=GCN_DSP_AID_BLOCKS_LEFT) {
        gcn_dsp_aid_write16(&d->registers,offset,value,true);return true;
    }
    gcn_dsp_reg_write16(&d->registers, offset, value);
    if(offset==GCN_DSP_AR_CNT_LO)
        return gcn_dsp_aram_transfer(&d->registers,d->cpu,d->cpu->mem2,d->cpu->mem2_size);
    return true;
}
bool wii_dsp_write(WiiDsp* d, u32 offset, u8 size, u64 value) {
    if(!register_span(d,offset,size))return false;
    /* HLE tasks can mix synchronously while receiving a mailbox write.  The
     * outer device tick alone therefore does not cover the DSP's host work. */
    const unsigned previous=gcn_cost_enter(GCN_COST_DSP);
    const bool ok=size == 2 ? write16(d, offset, (u16)value) :
        write16(d, offset, (u16)(value >> 16)) && write16(d, offset+2, (u16)value);
    gcn_cost_leave(previous);
    if(!ok && task_register(offset,size,true)) {
        task_failure(d,offset,true);
        return true;
    }
    return ok;
}
bool wii_dsp_tick(WiiDsp* d, u32 cpu_cycles,u32 audio_period) {
    if(audio_period && d->output_sink && d->output_rate!=(u32)(729000000ull*8/audio_period)) {
        fprintf(stderr,"host audio sample-rate change unsupported rate=%u\n",(unsigned)(729000000ull*8/audio_period));return false;
    }
    if(audio_period && !gcn_dsp_aid_advance(&d->registers,d->cpu,cpu_cycles,audio_period)) {
        fprintf(stderr,"invalid audio DMA address=%08x\n",d->registers.aid_cur_addr);return false;
    }
    gcn_dsp_aram_advance(&d->registers,cpu_cycles);
    d->cycle_phase+=cpu_cycles;
    if(!d->engine){d->cycle_phase%=6u;return true;}
    if(d->cycle_phase<6u)return true;
    /* The authoritative latch includes mailbox reads that defer an IRQ,
     * uploads, control writes and restored state. Never infer idleness
     * from empty DMA or the absence of PCM. */
    bool pending=gcn_dsp_engine_update_pending(d->engine);
    ++d->engine_slots;
    return gcn_dsp_flush_budget(d->engine,&d->cycle_phase,&pending,
                                &d->cycle_budget,&d->engine_updates);
}
