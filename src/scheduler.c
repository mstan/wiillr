/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "wiillr/machine.h"
#include "wiillr/bluetooth.h"
#include "wiillr/guest_fault.h"
#include "cpu/timing.h"
#include "gc_wii/ppc_clock.h"
#include "debug/cost_ring.h"
#include "memory/memory.h"
#include "gc_wii/fifo_reader.h"
#include <limits.h>
#include <stdio.h>

#if WIILLR_IDLE_SKIP
static bool idle_ram(CPUState* cpu,u32 address,void* user) {
    const WiiMachine* m=user;
    const u32 physical=address&0x3fffffffu;
    /* No guest thread is running in the SDK idle context. Device work and
     * memory publication remain on this owner until its armed deadline.
     * Providers with asynchronous RAM writes must revoke this admission. */
    return m->idle_memory_serial && !cpu->halted && !(address&3u) &&
        !read_be32(cpu->ram+0xe4) &&
        ((physical<cpu->ram_size && cpu->ram_size-physical>=4) ||
         (physical>=0x10000000u && physical-0x10000000u<cpu->mem2_size &&
          cpu->mem2_size-(physical-0x10000000u)>=4));
}
#endif

#if WIILLR_SCHED_DEADLINE
static u64 distance(u64 event,u64 cursor) {return event>cursor?event-cursor:1;}
static u64 earlier(u64 a,u64 b) {return a<b?a:b;}

static u64 domain_deadline(void* user,u32 domain,u64 cursor) {
    WiiMachine* m=user;
    switch(domain) {
    case GCN_DOMAIN_VIDEO:
        return gcn_vi_deadline_distance(&m->vi,cursor);
    case GCN_DOMAIN_GPU:
        if(m->gx_stream.size && !gcn_cp_read_pending(&m->cp))return 12288u;
        return gcn_cp_read_pending(&m->cp)?1:WII_MACHINE_POLL_PERIOD;
    case GCN_DOMAIN_AUDIO: {
        /* DSP LLE can assert a mailbox IRQ at any instruction. Until a
         * provider offers an exact next-event query, service within one cap. */
        u64 next=WII_MACHINE_POLL_PERIOD;
        const GcnDsp* dsp=&m->dsp.registers;
        if(dsp->dma_active)next=earlier(next,dsp->dma_cycles_left?dsp->dma_cycles_left:1);
        if(wii_hollywood_audio_clock(&m->hollywood)) {
            if(dsp->aid_int_pending)
                next=earlier(next,dsp->aid_start_cycles?dsp->aid_start_cycles:1);
            if(dsp->aid_ctrl&0x8000u) {
                const u32 rate=(m->ai.control&GCN_AI_CR_AIDFR)?32000u:48000u;
                const u32 period=(u32)(729000000ull*8/rate);
                next=earlier(next,period>dsp->aid_accum?period-dsp->aid_accum:1);
            }
            if((m->ai.control&GCN_AI_CR_PSTAT) && !(m->ai.control&GCN_AI_CR_AIINT)) {
                const u64 count=(u32)(m->ai.int_timing-m->ai.sample_counter);
                const u64 samples=count?count:(1ull<<32);
                const u64 threshold=(m->ai.control&GCN_AI_CR_AISFR)?
                    m->ai.sample_cycles_48:m->ai.sample_cycles_32;
                const u64 total=samples*threshold;
                const u64 scaled=total>m->ai.cycle_accum_x2?total-m->ai.cycle_accum_x2:0;
                next=earlier(next,scaled?(scaled+m->ai.phase_scale-1)/m->ai.phase_scale:1);
            }
        }
        return next;
    }
    case GCN_DOMAIN_IO: {
        u64 next=earlier(WII_MACHINE_POLL_PERIOD,gcn_si_deadline(&m->si,cursor));
        if(m->di.cmd_pending)next=earlier(next,m->di.pending_cycles?m->di.pending_cycles:1);
        if(m->ipc.interrupt_scheduled)next=earlier(next,distance(m->ipc.interrupt_at,cursor));
        if(WIILLR_IOS_NATIVE) {
            if(m->ios.phase && wii_ipc_ready(&m->ipc))next=earlier(next,distance(m->ios.ready_at,cursor));
            if(!m->ios.phase && wii_ipc_ready(&m->ipc)) {
                const u64 request=wii_ios_native_request_deadline(&m->ios,cursor);
                if(request!=UINT64_MAX)next=earlier(next,request);
                else if(m->ipc.x&1)next=1;
            }
            if(m->ios.bluetooth && wii_ipc_ready(&m->ipc))
                next=earlier(next,wii_bluetooth_deadline(m->ios.bluetooth,cursor));
        }
        return next;
    }
    default:return UINT64_MAX;
    }
}

static bool advance_devices(void* user,u32 domain,u64 elapsed,u64 target) {
    WiiMachine* m=user;CPUState* cpu=m->cpu;
    const unsigned prior=gcn_cost_enter(GCN_COST_TIME);
    bool ok=true;
    switch(domain) {
    case GCN_DOMAIN_GPU:
        gcn_cost_enter(GCN_COST_FIFO);
        ok=wii_machine_consume_fifo(m);
        break;
    case GCN_DOMAIN_VIDEO:
        if(!gcn_domains_observe(&m->domains,GCN_DOMAIN_GPU,target)){ok=false;break;}
        gcn_cost_enter(GCN_COST_VIDEO);gcn_vi_tick(target);break;
    case GCN_DOMAIN_AUDIO: {
        const bool clock=wii_hollywood_audio_clock(&m->hollywood);
        const u32 rate=(m->ai.control&GCN_AI_CR_AIDFR)?32000u:48000u;
        gcn_cost_enter(GCN_COST_DSP);
        ok=wii_dsp_tick(&m->dsp,(u32)elapsed,clock?(u32)(729000000ull*8/rate):0);
        const u32 csr=m->dsp.registers.csr;
        gcn_pi_set_interrupt(&m->pi,GCN_PI_INT_DSP,
            ((csr&0x80u)&&(csr&0x100u)) || ((csr&0x20u)&&(csr&0x40u)) ||
            ((csr&GCN_DSP_CSR_AIDINT)&&(csr&GCN_DSP_CSR_AIDMASK)));
        gcn_cost_enter(GCN_COST_AI);if(clock)gcn_ai_tick((u32)elapsed);
        break;
    }
    case GCN_DOMAIN_IO:
        /* Beam polling handles automatic pad samples only. Explicit SI
         * transfers also need their request and reply deadlines served. */
        gcn_si_advance(&m->si,target,NULL);
        gcn_cost_enter(GCN_COST_DI);gcn_di_tick(cpu,(u32)elapsed);
        gcn_cost_enter(GCN_COST_IOS);
        if(WIILLR_IOS_LLE)ok=wii_ios_lle_tick(m->ios_lle,target);
        if(WIILLR_IOS_NATIVE)ok=wii_ios_native_tick(&m->ios,&m->ipc,cpu);
        gcn_cost_enter(GCN_COST_IPC);wii_ipc_tick(&m->ipc,target);
        gcn_pi_set_interrupt(&m->pi,0x4000,wii_ipc_ppc_interrupt(&m->ipc));break;
    default:ok=false;break;
    }
    gcn_cost_leave(prior);
    return ok && !cpu->halted;
}
typedef struct {WiiMachine* machine;u32 domain;u64 elapsed,target;bool ok;} DomainAdvance;
static void service_devices(CPUState* cpu,void* user) {
    (void)cpu;DomainAdvance* request=user;
    request->ok=advance_devices(request->machine,request->domain,request->elapsed,request->target);
}
static bool advance(void* user,u32 domain,u64 elapsed,u64 target) {
    WiiMachine* m=user;DomainAdvance request={m,domain,elapsed,target,false};
    for(unsigned i=0;i<GCN_DOMAIN_COUNT;++i)if(domain==(1u<<i)) {
        if(elapsed>m->domain_max_interval[i])m->domain_max_interval[i]=elapsed;
        const u64 due=m->domains.due[i];
        if(due!=UINT64_MAX && target>due && target-due>m->domain_max_lateness)
            m->domain_max_lateness=target-due;
    }
    /* Clock was published before entering the outer device owner. Nested
     * VI/CP observers must share that timestamp and cannot advance it. */
    if(target!=m->last_cycles) {
        fprintf(stderr,"device domain %08x has stale register time at cycle=%llu pc=%08x\n",
                domain,(unsigned long long)target,m->cpu->pc);
        return false;
    }
    /* The CP has no elapsed-time tick. With no readable chunk there
     * is no callback, memory access or faulting work. A real consume
     * always gets its own bus-error scope even inside another observer. */
    if(domain==GCN_DOMAIN_GPU && !m->gx_stream.size && !gcn_cp_read_pending(&m->cp)) {
        ++m->gx_empty_services;
        return !m->cpu->halted;
    }
    const bool bus_ok=wii_host_execute(m->cpu,service_devices,&request);
    if(!bus_ok || !request.ok)
        fprintf(stderr,"device domain %08x failed at cycle=%llu pc=%08x\n",domain,(unsigned long long)target,m->cpu->pc);
    return bus_ok && request.ok;
}

/* Match the GameCube clock owner. Credit one elapsed interval before
 * device callbacks or explicit register observations, without recursively
 * dispatching a TIME device inside each audio/GPU/IO/VI owner. The CPU
 * clock does not move device cursors and never delivers an exception. */
static bool publish_clock(WiiMachine* m,u64 now) {
    if(m->domains.failed)return false;
    if(now==m->last_cycles)return true;
    if(now<m->last_cycles || m->domains.active)return false;
    const u64 elapsed=now-m->last_cycles;
    m->tb_phase=ppc_native_clock_advance(m->cpu,m->tb_phase,elapsed);
    m->last_cycles=now;
    ++m->clock_advances;
    return true;
}
static void observe_time(CPUState* cpu,void* user,bool changed) {
    /* Every TB/DEC write observes the old value first. The deadline is
     * computed directly from the replacement register and retained phase. */
    if(!changed && !publish_clock(user,cpu->cycles)) {
        fprintf(stderr,"clock observation failed pc=%08x\n",cpu->pc);
        cpu->halted=true;
    }
}
#endif

void wii_machine_scheduler_init(WiiMachine* m,CPUState* cpu) {
    m->cpu=cpu;
    m->idle_memory_serial=true;
#if WIILLR_IDLE_SKIP
    ppc_idle_set_admission(cpu,idle_ram,m);
#else
    ppc_idle_set_admission(NULL,NULL,NULL);
#endif
#if WIILLR_SCHED_DEADLINE
    if(!gcn_domains_init(&m->domains,cpu->cycles,advance,domain_deadline,m)) {
        fprintf(stderr,"device-domain initialization failed pc=%08x\n",cpu->pc);cpu->halted=true;
    }
    ppc_timing_set_observer(cpu,observe_time,m);
#else
    ppc_timing_set_observer(NULL,NULL,NULL);
#endif
}

u64 wii_machine_clock_deadline(const WiiMachine* m) {
    /* The absolute origin is the last register credit, never a later
     * budget query. An EE-masked expiry remains in the real CPU latch. */
    const u64 delta=gc_wii_ppc_clock_distance(m->cpu->spr[22],m->tb_phase);
    return delta>UINT64_MAX-m->last_cycles ? UINT64_MAX : m->last_cycles+delta;
}

u64 wii_machine_deadline(WiiMachine* m,u64 now) {
#if WIILLR_SCHED_DEADLINE
    const u64 devices=gcn_domains_deadline(&m->domains,now);
    const u64 clock=distance(wii_machine_clock_deadline(m),now);
    return now+earlier(WII_MACHINE_POLL_PERIOD,earlier(devices,clock));
#else
    (void)m;return now+64;
#endif
}

bool wii_machine_begin_gather(WiiMachine* m,CPUState* cpu) {
#if WIILLR_SCHED_DEADLINE
    if(publish_clock(m,cpu->cycles) &&
       gcn_domains_begin_write(&m->domains,GCN_DOMAIN_GPU,cpu->cycles))return true;
    fprintf(stderr,"gather observer failed pc=%08x\n",cpu->pc);
    cpu->halted=true;
#else
    (void)m;(void)cpu;
#endif
    return false;
}

void wii_machine_observe_register(WiiMachine* m,CPUState* cpu,u32 physical) {
#if WIILLR_SCHED_DEADLINE
    const u32 p=physical&~0x00800000u;
    u32 mask=0;
    if(p>=0x08000000u && p<0x0c002000u)mask=GCN_DOMAIN_GPU;
    else if(p>=0x0c002000u && p<0x0c003000u)mask=GCN_DOMAIN_VIDEO;
    else if(p>=0x0c003000u && p<0x0c004000u)mask=m->domains.enabled;
    else if(p>=0x0c005000u && p<0x0c006000u)mask=GCN_DOMAIN_AUDIO;
    else if(p>=0x0c008000u && p<0x0c008400u)mask=GCN_DOMAIN_GPU;
    else if(p>=0x0d006c00u && p<0x0d007000u)mask=GCN_DOMAIN_AUDIO;
    else if(p>=0x0d006000u && p<0x0d006c00u)mask=GCN_DOMAIN_IO;
    else if(p>=0x0d000000u && p<0x0d000040u)mask=GCN_DOMAIN_IO;
    else if(p>=0x0d000180u && p<0x0d0001d4u)mask=GCN_DOMAIN_AUDIO;
    if(mask) {
        if(!publish_clock(m,cpu->cycles) ||
           !gcn_domains_observe(&m->domains,mask,cpu->cycles)) {
            fprintf(stderr,"device-register observation failed pc=%08x address=%08x domains=%08x\n",cpu->pc,physical,mask);
            cpu->halted=true;
        }
        /* Reads of mail/status registers can mutate state too. Revoke the
         * selected deadline after observation and before the actual access. */
        gcn_domains_changed(&m->domains,mask);
    }
#else
    (void)m;(void)cpu;(void)physical;
#endif
}

bool wii_machine_service_domains(WiiMachine* m,CPUState* cpu) {
#if WIILLR_SCHED_DEADLINE
    return publish_clock(m,cpu->cycles) && gcn_domains_credit(&m->domains,cpu->cycles);
#else
    (void)m;(void)cpu;return true;
#endif
}
