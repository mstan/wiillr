/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "wiillr/machine.h"
#include "wiillr/guest_fault.h"
#include "debug/cost_ring.h"
#if GCN_COST_RING_ENABLED
#include <math.h>
#endif
#include "cpu/timing.h"
#include "memory/memory.h"
#include "gc_wii/fifo_reader.h"
#ifdef WIILLR_MACHINE_POLICY
#include WIILLR_MACHINE_POLICY
#endif
#include <stdio.h>
#include <string.h>

static inline bool register_CP(u32 physical,unsigned width) {
    return (physical>=0x0c000000u && physical+width<=0x0c000000u+GCN_CP_SIZE &&
       (width==2 || width==4) && !(physical&(width-1)));
}
static inline bool register_PE(u32 physical,unsigned width) {
    return (physical>=0x0c001000u && physical+width<=0x0c001000u+GCN_PE_SIZE &&
       (width==2 || width==4) && !(physical&(width-1)));
}
static inline bool register_SI(u32 physical,unsigned width) {
    return (physical >= 0x0d006400u && physical + width <= 0x0d006400u + GCN_SI_SIZE &&
        width == 4 && !(physical & 3));
}
static inline bool register_DI(u32 physical,unsigned width) {
    return (physical >= 0x0d006000u && physical < 0x0d006028u && width == 4 && !(physical & 3));
}
static inline bool register_EXI(u32 physical,unsigned width) {
    return (physical >= 0x0d006800u && physical + width <= 0x0d006800u + GCN_EXI_REGISTER_BYTES &&
        width == 4 && !(physical & 3));
}
static inline bool register_AI(u32 physical,unsigned width) {
    return (physical >= 0x0d006c00u && physical < 0x0d006c10u && width == 4 && !(physical & 3));
}
static inline bool register_MI(u32 physical,unsigned width) {
    return (physical >= 0x0c004000u && physical + width <= 0x0c004000u + GCN_MI_SIZE &&
        (width == 1 || width == 2 || width == 4) && !(physical & (width - 1)));
}
static inline bool register_VI(u32 physical,unsigned width) {
    return (physical >= 0x0c002000u && physical + width <= 0x0c002000u + GCN_VI_SIZE &&
        (width == 1 || width == 2 || width == 4) && !(physical & (width - 1)));
}
static inline bool register_PI(u32 physical,unsigned width,bool writing) {
    return (!writing || width==4u) && (physical >= 0x0c003000u && physical < 0x0c003000u + GCN_PI_SIZE &&
        (width == 1 || width == 2 || width == 4) && !(physical & (width - 1)));
}

static inline bool register_EFB(const WiiMachine* m,u32 p,unsigned width) {
    return p>=0x08000000u && p<0x0c000000u && width==4 && !(p&3u) &&
           !(p&0x00800000u) && m->gx_peek;
}

/* These same predicates guard both the actual bus transfer and admission
 * from a generated body. The GPU still drains at the pixel observation,
 * while the live CPU call waits for its result. */
bool wii_machine_native_register(const WiiMachine* m,u32 address,unsigned width,bool writing) {
    const u32 p=address&0x3fffffffu;
    if(!writing && register_EFB(m,p,width))
        return (p&0x00400000u) || (m->pe.reg[GCN_PE_ALPHAREAD>>1]&3u)!=3u;
    if(p>=0x0c008000u && p<0x0c008000u+GCN_GP_SIZE)
        return writing && wii_machine_private_gather(m) && p+width<=0x0c008000u+GCN_GP_SIZE &&
            (width==1 || width==2 || width==4 || width==8) && !(address&(width-1u));
    if(p>=0x0c005000u && p<0x0c005000u+GCN_DSP_SIZE)
        return wii_dsp_native_register(&m->dsp,p-0x0c005000u,width,writing);
    if(p>=0x0d000000u && p<0x0d000040u)
        return width==4 && wii_ipc_register(p-0x0d000000u);
    return register_CP(p,width) || register_PE(p,width) || register_VI(p,width) ||
           register_PI(p,width,writing) || register_MI(p,width) || register_DI(p,width) ||
           register_SI(p,width) || register_EXI(p,width) || register_AI(p,width);
}

enum WiiMmioDevice {
    WII_MMIO_NONE, WII_MMIO_CP, WII_MMIO_PE, WII_MMIO_VI, WII_MMIO_PI,
    WII_MMIO_MI, WII_MMIO_DSP, WII_MMIO_GP, WII_MMIO_IPC, WII_MMIO_DI,
    WII_MMIO_SI, WII_MMIO_EXI, WII_MMIO_AI
};

#if WIILLR_MMIO_INDEXED
/* One entry per 1 KiB register page. Each selected handler still validates
 * the exact register extent, transfer width and alignment. */
static unsigned mmio_device(u32 physical) {
    static const u8 flipper[]={
        WII_MMIO_CP,0,0,0, WII_MMIO_PE,0,0,0,
        WII_MMIO_VI,0,0,0, WII_MMIO_PI,0,0,0,
        WII_MMIO_MI,0,0,0, WII_MMIO_DSP,0,0,0,
        0,0,0,0, 0,0,0,0, WII_MMIO_GP
    };
    static const u8 hollywood[]={
        WII_MMIO_IPC,0,0,0, 0,0,0,0,
        0,0,0,0, 0,0,0,0,
        0,0,0,0, 0,0,0,0,
        WII_MMIO_DI,WII_MMIO_SI,WII_MMIO_EXI,WII_MMIO_AI
    };
    const u32 page=physical>>10;
    if(page>=0x0c000000u/1024u && page-0x0c000000u/1024u<sizeof flipper)
        return flipper[page-0x0c000000u/1024u];
    if(page>=0x0d000000u/1024u && page-0x0d000000u/1024u<sizeof hollywood)
        return hollywood[page-0x0d000000u/1024u];
    return WII_MMIO_NONE;
}
#define WII_MMIO_CASE(device) break; case WII_MMIO_##device:
#else
#define WII_MMIO_CASE(device)
#endif

typedef struct {u32 address;u64 value;u8 width;bool mapped;} DeviceAccess;
static u64 read_mapped(CPUState* cpu,DeviceAccess* access) {
    const u32 address=access->address;const u8 width=access->width;
    WiiMachine* m = cpu->external_user_data;
    ++m->mmio_reads;
    /* The Wii reset-vector memory keeps its full physical address. The
     * normal register decoder's alias mask would destroy this high window.
     * CPU ROM reads precede this callback, so original IOS rejects a stale
     * GameCube ROM mapping when its context is created. */
    u32 boot_value;
    if(WIILLR_IOS_LLE && wii_ios_lle_read_ppc_boot(m->ios_lle,address,width,&boot_value))return boot_value;
    u32 physical = address & 0x3fffffffu;
    wii_machine_observe_register(m,cpu,physical);
    /* GXPeekARGB/GXPeekZ address the EFB, not main RAM. The selected
     * provider retires preceding GX work before returning a raw ARGB/depth
     * sample. PE's alpha-read policy belongs to the CPU-facing aperture. */
    if(register_EFB(m,physical,width)) {
        const u16 x=(u16)((physical>>2)&0x3ffu),y=(u16)((physical>>12)&0x3ffu);
        const u32 depth=(physical>>22)&1u;
        const u32 alpha=m->pe.reg[GCN_PE_ALPHAREAD>>1]&3u;
        if(x>=640 || y>=528)return 0;
        u32 value;
        if(depth || alpha!=3) {
            if(!m->gx_peek(m->gx_user,depth,x,y,&value)) {
                fprintf(stderr,"GPU pixel read failed x=%u y=%u depth=%u\n",x,y,depth);
                cpu->halted=true;
                return 0;
            }
            if(!depth && alpha==0)value&=0x00ffffffu;
            else if(!depth && alpha==1)value|=0xff000000u;
            return value;
        }
    }
    const u32 gpio=physical&~0x00800000u;
    u32 hollywood_value;
    if(width==4 && wii_hollywood_read(&m->hollywood,physical,&hollywood_value))return hollywood_value;
    if(width==4 && gpio==0x0d000018u)return m->vi_config;
    if(width==4 && gpio==0x0d0000c0u)return m->gpio_out;
    if(width==4 && gpio==0x0d0000c4u)return m->gpio_direction;
    if(width==4 && gpio==0x0d0000c8u)
        return (m->gpio_out&m->gpio_direction&0x0320u)|wii_ave_pins(&m->ave)|
               (m->di.disc_present?0x80u:0);
#if WIILLR_MMIO_INDEXED
    switch(mmio_device(physical)) { default:
#endif
    WII_MMIO_CASE(CP)
    if(register_CP(physical,width))
        return gcn_cp_read(&m->cp,cpu,physical|0xc0000000u,width);
    WII_MMIO_CASE(PE)
    if(register_PE(physical,width))
        return gcn_pe_read(&m->pe,cpu,physical|0xc0000000u,width);
    WII_MMIO_CASE(SI)
    if (register_SI(physical,width))
        return gcn_si_read(&m->si, cpu, GCN_SI_BASE + physical - 0x0d006400u, width);
    WII_MMIO_CASE(DI)
    if (register_DI(physical,width))
        return gcn_di_read(&m->di, cpu, GCN_DI_BASE + physical - 0x0d006000u, width);
    WII_MMIO_CASE(EXI)
    if (register_EXI(physical,width))
        return gcn_exi_read(&m->exi, cpu, GCN_EXI_BASE + physical - 0x0d006800u, width);
    WII_MMIO_CASE(AI)
    if (register_AI(physical,width))
        return gcn_ai_read(&m->ai, cpu, GCN_AI_BASE + physical - 0x0d006c00u, width);
    WII_MMIO_CASE(DSP)
    if (physical >= 0x0c005000u && physical + width <= 0x0c005000u + GCN_DSP_SIZE) {
        u64 value;
        if (wii_dsp_read(&m->dsp, physical - 0x0c005000u, width, &value)) return value;
    }
    WII_MMIO_CASE(MI)
    if (register_MI(physical,width))
        return gcn_mi_read(&m->mi, cpu, physical | 0xc0000000u, width);
    WII_MMIO_CASE(VI)
    if (register_VI(physical,width))
        return gcn_vi_read(&m->vi, cpu, physical | 0xc0000000u, width);
    WII_MMIO_CASE(IPC)
    if (physical >= 0x0d000000u && physical < 0x0d000040u && width == 4 && !(address & 3)) {
        u32 value;
        wii_ipc_tick(&m->ipc, cpu->cycles);
        if (wii_ipc_read(&m->ipc, physical - 0x0d000000u, &value)) return value;
    }
    WII_MMIO_CASE(PI)
    if (register_PI(physical,width,false)) {
        u32 value = gcn_pi_read(&m->pi, cpu, (physical | 0xc0000000u) & ~3u, 4);
        return width == 4 ? value : (value >> ((4 - width - (address & 3)) * 8)) &
                                           ((1u << (width * 8)) - 1);
    }
#if WIILLR_MMIO_INDEXED
    }
#endif
    access->mapped=false;return 0;
}

/* The typed native gather and checked bus share the exact publication
 * path after observing earlier CP work at the instruction timestamp. */
void wii_machine_gather_write(WiiMachine* m,CPUState* cpu,u32 address,u64 value,u8 width) {
#ifdef WIILLR_MACHINE_POLICY
    if(product_gather(m,cpu,address,value,width))return;
#endif
    ++m->gx_cpu_gather_writes;m->gx_cpu_gather_bytes+=width;
    if(m->gx_native_owner) {
        ++m->gx_cpu_gather_rejected;
        fprintf(stderr,"Native graphics owner %s rejected CPU gather write pc=%08x lr=%08x address=%08x width=%u\n",m->gx_native_owner,cpu->pc,cpu->lr,address,width);
        cpu->halted=true;return;
    }
    u32 available;
    if(m->gp.count+width>=32 && (!gcn_mem_resolve(cpu,m->pi.reg[GCN_PI_FIFO_WPTR>>2],&available) || available<32)) {
        fprintf(stderr,"invalid GX gather address=%08x\n",m->pi.reg[GCN_PI_FIFO_WPTR>>2]);cpu->halted=true;return;
    }
    if(width==8) {gcn_gp_write(&m->gp,cpu,address,(u32)(value>>32),4);gcn_gp_write(&m->gp,cpu,address+4,(u32)value,4);}
    else gcn_gp_write(&m->gp,cpu,address,(u32)value,width);
}

static void write_mapped(CPUState* cpu,DeviceAccess* access) {
    const u32 address=access->address;const u64 value=access->value;const u8 width=access->width;
    WiiMachine* m = cpu->external_user_data;
    ++m->mmio_writes;
    u32 physical = address & 0x3fffffffu;
    wii_machine_observe_register(m,cpu,physical);
    const u32 gpio=physical&~0x00800000u;
#if WIILLR_MMIO_INDEXED
    if((physical>>10)==(0x0c008000u>>10))goto gather_pipe;
#endif
    if(width==4 && value<=0xffffffffu && wii_hollywood_write(&m->hollywood,physical,(u32)value))return;
    /* HW_VI1CFG: preserve the documented region-select latch. Other bits have
     * no implemented contract and must not disappear into a no-op write. */
    if(width==4 && gpio==0x0d000018u && !(value&~0x20000ull)) {m->vi_config=(u32)value;return;}
    /* GPIO1B controls only PPC-owned pins. The AV encoder sees actual clock,
     * data and direction transitions, with a pulled-up released SDA line.
     * Ownership: fail0verflow/mini gpio.h GP_OWNER_PPC. */
    if(width==4 && gpio==0x0d0000c4u) {
        m->gpio_direction=(m->gpio_direction&~0xc3a0u)|((u32)value&0xc3a0u);
        if(wii_ave_gpio(&m->ave,m->gpio_out,m->gpio_direction))return;
        fprintf(stderr,"unimplemented AVE read register=%02x\n",m->ave.index);cpu->halted=true;return;
    }
    if(width==4 && gpio==0x0d0000c0u && !(value&0x200u)) {
        m->gpio_out=(m->gpio_out&~0xc3a0u)|((u32)value&0xc3a0u);
        if(wii_ave_gpio(&m->ave,m->gpio_out,m->gpio_direction))return;
        fprintf(stderr,"unimplemented AVE read register=%02x\n",m->ave.index);cpu->halted=true;return;
    }
#if WIILLR_MMIO_INDEXED
    switch(mmio_device(physical)) { default:
#endif
    WII_MMIO_CASE(CP)
    if(register_CP(physical,width)) {
        gcn_cp_write(&m->cp,cpu,physical|0xc0000000u,(u32)value,width);return;
    }
    WII_MMIO_CASE(PE)
    if(register_PE(physical,width)) {
        gcn_pe_write(&m->pe,cpu,physical|0xc0000000u,(u32)value,width);return;
    }
    WII_MMIO_CASE(GP)
#if WIILLR_MMIO_INDEXED
    gather_pipe:
#endif
    if(physical>=0x0c008000u && physical+width<=0x0c008000u+GCN_GP_SIZE &&
       (width==1 || width==2 || width==4 || width==8) && !(address&(width-1))) {
        wii_machine_gather_write(m,cpu,address,value,width);
        return;
    }
    WII_MMIO_CASE(SI)
    if (register_SI(physical,width)) {
        gcn_si_write(&m->si, cpu, GCN_SI_BASE + physical - 0x0d006400u, (u32)value, width);
        return;
    }
    WII_MMIO_CASE(DI)
    if (register_DI(physical,width)) {
        gcn_di_write(&m->di, cpu, GCN_DI_BASE + physical - 0x0d006000u, (u32)value, width);
        return;
    }
    WII_MMIO_CASE(EXI)
    if (register_EXI(physical,width)) {
        gcn_exi_write_clock(&m->exi, cpu, GCN_EXI_BASE + physical - 0x0d006800u,
                            (u32)value, width, GCN_RTC_WII_CORE_CLOCK_HZ);
        return;
    }
    WII_MMIO_CASE(AI)
    if (register_AI(physical,width)) {
        gcn_ai_write(&m->ai, cpu, GCN_AI_BASE + physical - 0x0d006c00u, (u32)value, width);
        return;
    }
    WII_MMIO_CASE(DSP)
    if (physical >= 0x0c005000u && physical + width <= 0x0c005000u + GCN_DSP_SIZE &&
        wii_dsp_write(&m->dsp, physical - 0x0c005000u, width, value)) return;
    WII_MMIO_CASE(MI)
    if (register_MI(physical,width)) {
        gcn_mi_write(&m->mi, cpu, physical | 0xc0000000u, (u32)value, width);
        return;
    }
    WII_MMIO_CASE(VI)
    if (register_VI(physical,width)) {
        gcn_vi_write(&m->vi, cpu, physical | 0xc0000000u, (u32)value, width);
        return;
    }
    WII_MMIO_CASE(IPC)
    if (physical >= 0x0d000000u && physical < 0x0d000040u && width == 4 && !(address & 3) &&
        wii_ipc_write(&m->ipc, physical - 0x0d000000u, (u32)value, cpu->cycles)) {
        if(WIILLR_IOS_NATIVE && physical==0x0d000004u && (value&1) &&
           !wii_ios_native_request(&m->ios,m->ipc.ppc_message,cpu->cycles)) {
            fprintf(stderr,"native IOS request queue unavailable\n");cpu->halted=true;
        }
        wii_machine_observe_register(m,cpu,physical);
        if (!WIILLR_IOS_NATIVE && !(WIILLR_IOS_LLE && m->ios_lle) && (m->ipc.x & 1)) {
            /* Discovery stops at the real service boundary until an IOS
             * implementation is attached. Never acknowledge or invent success. */
            fprintf(stderr, "IOS request awaiting provider pc=%08x message=%08x\n",
                    cpu->pc, m->ipc.ppc_message);
            cpu->halted = true;
        }
        return;
    }
    WII_MMIO_CASE(PI)
    if (register_PI(physical,width,true)) {
        gcn_pi_write(&m->pi, cpu, physical | 0xc0000000u, (u32)value, width);
        return;
    }
#if WIILLR_MMIO_INDEXED
    }
#endif
    access->mapped=false;
}
static void mapped_read(CPUState* cpu,void* user) {
    DeviceAccess* access=user;access->value=read_mapped(cpu,access);
}
static void mapped_write(CPUState* cpu,void* user){write_mapped(cpu,user);}
static u64 read_device(CPUState* cpu,u32 address,u8 width) {
    WiiMachine* m=cpu->external_user_data;
    DeviceAccess access={address,0,width,true};
    if(!wii_host_execute(cpu,mapped_read,&access)) {
        fprintf(stderr,"device register read failed pc=%08x address=%08x width=%u\n",cpu->pc,address,width);
        cpu->halted=true;return 0;
    }
    if(access.mapped)return access.value;
    m->unsupported_address=address;
    if(!wii_guest_active(cpu)) {
        fprintf(stderr,"unimplemented host/device bus read pc=%08x address=%08x width=%u\n",cpu->pc,address,width);
        if(!wii_host_bus_error(cpu))cpu->halted=true;
        return 0;
    }
    ++m->data_faults;if(m->executing_interpreted)++m->interpreted_data_faults;
    wii_guest_data_fault(cpu,address,cpu->pc,false);
}
static void write_device(CPUState* cpu,u32 address,u64 value,u8 width) {
    WiiMachine* m=cpu->external_user_data;
    DeviceAccess access={address,value,width,true};
    if(!wii_host_execute(cpu,mapped_write,&access)) {
        fprintf(stderr,"device register write failed pc=%08x address=%08x width=%u\n",cpu->pc,address,width);
        cpu->halted=true;return;
    }
    if(access.mapped)return;
    m->unsupported_address=address;
    if(!wii_guest_active(cpu)) {
        fprintf(stderr,"unimplemented host/device bus write pc=%08x address=%08x width=%u value=%llx\n",
            cpu->pc,address,width,(unsigned long long)value);
        if(!wii_host_bus_error(cpu))cpu->halted=true;
        return;
    }
    ++m->data_faults;if(m->executing_interpreted)++m->interpreted_data_faults;
    wii_guest_data_fault(cpu,address,cpu->pc,true);
}

static void vi_interrupt(void* user, int asserted) {
    gcn_pi_set_interrupt(user, GCN_PI_INT_VI, asserted);
}
static void vi_field(void* user, double period) {
    WiiMachine* m=user;
    ++m->fields;
#if GCN_COST_RING_ENABLED
    /* VI announces the interval starting here; the ring carries its phase. */
    gcn_cost_note_vi_boundary(isfinite(period) && period>0 ? (u64)(period*1000000000.0+0.5):0);
#endif
    wii_pacing_on_field(&m->pacing,period);
}
static void ai_interrupt(void* user, int asserted) {
    gcn_pi_set_interrupt(user, GCN_PI_INT_AI, asserted);
}
static void exi_interrupt(void* user, int asserted) {
    gcn_pi_set_interrupt(user, GCN_PI_INT_EXI, asserted);
}
static void di_interrupt(void* user, int asserted) {
    gcn_pi_set_interrupt(user, GCN_PI_INT_DI, asserted);
}
static void si_interrupt(void* user, int asserted) {
    gcn_pi_set_interrupt(user, GCN_PI_INT_SI, asserted);
}
static void cp_interrupt(void* user,int asserted) {gcn_pi_set_interrupt(user,GCN_CP_INT_CAUSE,asserted);}
static void pe_interrupt(void* user,u32 cause,int asserted) {gcn_pi_set_interrupt(user,cause,asserted);}

bool wii_machine_claim_native_graphics(WiiMachine* m,const char* owner) {
    if(!m || !owner || !*owner || m->gx_native_owner || m->gx_cpu_gather_writes ||
       m->gp.count || gcn_cp_fifo_rw_distance(&m->cp))return false;
    m->gx_native_owner=owner;return true;
}

void wii_machine_init(WiiMachine* m, CPUState* cpu) {
    memset(m, 0, sizeof *m);
    wii_hollywood_init(&m->hollywood);
    wii_ave_init(&m->ave);
    gcn_pi_init_model(&m->pi, true);
    gcn_cp_init_model(&m->cp,true);gcn_cp_set_irq(&m->cp,cp_interrupt,&m->pi);
    gcn_pe_init(&m->pe);gcn_pe_set_irq(&m->pe,pe_interrupt,&m->pi);
    gcn_gp_init(&m->gp,&m->pi,&m->cp);gcn_pi_set_fifo_reset_hook(&m->pi,gcn_gp_reset);
    wii_ipc_init(&m->ipc);
    wii_ios_native_init(&m->ios);
    gcn_mi_init(&m->mi);
    gcn_vi_init_model(&m->vi, true);
    gcn_vi_set_irq(&m->vi, vi_interrupt, &m->pi);
    gcn_vi_set_field_hook(&m->vi, vi_field, m);
    gcn_ai_init_model(&m->ai, true);
    gcn_ai_set_irq(&m->ai, ai_interrupt, &m->pi);
    gcn_exi_init(&m->exi);
    gcn_exi_set_irq(&m->exi, exi_interrupt, &m->pi);
    gcn_di_init_model(&m->di, true);
    m->ios.di=&m->di;
    m->ios.gpio_out=&m->gpio_out;
    m->ios.hollywood=&m->hollywood;
    gcn_di_set_irq(&m->di, di_interrupt, &m->pi);
    gcn_si_init(&m->si);
    gcn_si_set_irq(&m->si, si_interrupt, &m->pi);
    gcn_vi_set_si_poll_hook(&m->vi, gcn_si_beam_poll, &m->si);
    m->last_cycles = cpu->cycles;
    cpu->external_user_data = m;
    cpu->external_read = read_device;
    cpu->external_write = write_device;
    wii_machine_scheduler_init(m,cpu);
}

bool wii_machine_private_gather(const WiiMachine* m) {
#if defined(WIILLR_MACHINE_POLICY) || !WIILLR_SCHED_DEADLINE
    (void)m;
    return false;
#else
    return !m->gx_native_owner && m->idle_memory_serial;
#endif
}

static bool ingest_fifo(void* user,u32 address) {
    WiiMachine* m=user;
    u32 available;
    const u8* data=gcn_mem_resolve(m->cpu,address,&available);
    if(data && available>=GCN_CP_GATHER_PIPE_SIZE && m->gx_fifo &&
       m->gx_fifo(m->gx_user,data,GCN_CP_GATHER_PIPE_SIZE))return true;
    fprintf(stderr,"GX FIFO consumer unavailable/failed address=%08x\n",address);
    return false;
}

bool wii_machine_consume_fifo(WiiMachine* m) {
    if(!gcn_fifo_stream_submit(&m->gx_stream,m->gx_user,m->gx_fifo))return false;
    return gcn_cp_consume_pending(&m->cp,m,ingest_fifo,NULL);
}

void wii_machine_tick(WiiMachine* m, CPUState* cpu) {
#if WIILLR_SCHED_DEADLINE
    if(!wii_machine_service_domains(m,cpu)) {
        fprintf(stderr,"device-domain service failed pc=%08x active=%08x\n",cpu->pc,m->domains.active);
        cpu->halted=true;
    }
    ppc_deliver_decrementer(cpu);
    gcn_pi_deliver_external(cpu);
#else
    const unsigned previous=gcn_cost_enter(GCN_COST_TIME);
    u64 elapsed = cpu->cycles - m->last_cycles;
    u64 delta = elapsed + m->tb_phase;
    u32 ticks = (u32)(delta / 12);
    m->tb_phase = (u32)(delta % 12);
    m->last_cycles = cpu->cycles;
    cpu->timebase += ticks;
    gcn_cost_enter(GCN_COST_FIFO);
    if(!wii_machine_consume_fifo(m))cpu->halted=true;
    gcn_cost_enter(GCN_COST_TIME);
    ppc_decrementer_tick(cpu, ticks);
    const u32 audio_rate=(m->ai.control&GCN_AI_CR_AIDFR)?32000u:48000u;
    const bool audio_clock=wii_hollywood_audio_clock(&m->hollywood);
    gcn_cost_enter(GCN_COST_DSP);
    if (!wii_dsp_tick(&m->dsp, (u32)elapsed,audio_clock?(u32)(729000000ull*8/audio_rate):0)) {
        fprintf(stderr,"DSP service failed pc=%08x\n",cpu->pc);cpu->halted=true;
    }
    u32 csr=m->dsp.registers.csr;
    gcn_pi_set_interrupt(&m->pi, GCN_PI_INT_DSP,
                         ((csr & 0x80u) && (csr & 0x100u)) || ((csr & 0x20u) && (csr & 0x40u)) ||
                         ((csr & GCN_DSP_CSR_AIDINT) && (csr & GCN_DSP_CSR_AIDMASK)));
    gcn_cost_enter(GCN_COST_VIDEO);
    gcn_vi_tick(cpu->cycles);
    gcn_cost_enter(GCN_COST_AI);
    if(audio_clock)gcn_ai_tick((u32)elapsed);
    gcn_cost_enter(GCN_COST_DI);
    gcn_si_advance(&m->si,cpu->cycles,NULL);
    gcn_di_tick(cpu, (u32)elapsed);
    gcn_cost_enter(GCN_COST_IOS);
    if(WIILLR_IOS_LLE && !wii_ios_lle_tick(m->ios_lle,cpu->cycles)) {
        fprintf(stderr,"original IOS stopped: %s\n",wii_ios_lle_error(m->ios_lle));
        cpu->halted=true;
    }
    if(WIILLR_IOS_NATIVE && !wii_ios_native_tick(&m->ios,&m->ipc,cpu)) {
        fprintf(stderr,"native IOS transport or memory contract failed pc=%08x message=%08x\n",
                cpu->pc,m->ipc.ppc_message);
        cpu->halted=true;
    }
    gcn_cost_enter(GCN_COST_IPC);
    wii_ipc_tick(&m->ipc, cpu->cycles);
    gcn_pi_set_interrupt(&m->pi, 0x4000, wii_ipc_ppc_interrupt(&m->ipc));
    ppc_deliver_decrementer(cpu);
    gcn_pi_deliver_external(cpu);
    gcn_cost_leave(previous);
#endif
}
