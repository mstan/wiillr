/* SPDX-License-Identifier: GPL-3.0-or-later
 * Wii bindings for the shared PowerPC function and SDK execution owner.
 * This translation unit also owns the checked page catalog. A failed
 * admission returns there with no partially executed memory operation. */
#include "memory/reservation.h"
#include "gcnllr/native_share.h"
#include "gcnllr/native_fiber.h"
#include "debug/rings.h"
#include "cpu/native_boundary.h"
#include "cpu/timing.h"
#include "gc_wii/ppc_clock.h"
#include "gc_wii/execution/resume_events.h"
#include <setjmp.h>
#include <time.h>
#define DOLRECOMP_TYPES_H
#include WIILLR_FUNCTION_ABI
_Static_assert(DR_NATIVE_FUNCTION_ABI_VERSION==9,"Update Wii native register bindings");
_Static_assert(DR_NATIVE_DIRECT_PAGE_VALUE==GCN_NATIVE_STORE_DIRTY,"Direct store admission changed");
_Static_assert(DR_NATIVE_WRITE_ONLY_MASK==(GCN_NATIVE_STORE_DIRTY|GCN_NATIVE_STORE_OBSERVED),
               "Readable RAM page metadata changed");
#if DR_NATIVE_STORE_MAP_ONLY
_Static_assert(GCN_NATIVE_STORE_MAP_READ_FLAGS==0u &&
               GCN_NATIVE_STORE_MAP_MASK==DR_NATIVE_WRITE_ONLY_MASK,
               "A page observer requires the general read barrier");
#endif
extern const DrNativeEntry dr_native_dol_entries[];
extern const size_t dr_native_dol_count;
extern const u32 dr_native_thread_load_rfi;
extern const DrNativeCodeSection dr_native_dol_code[];
extern const size_t dr_native_dol_code_count;
#if defined(WIILLR_RSO_CATALOG)
typedef struct {u32 kind,section,addend;} WiiRsoFixup;
typedef struct {
    u32 text,sections,bss_size,bss,prolog,epilog,unresolved,count,internal_size,offsets[7];
    const WiiRsoFixup* fixups;
} WiiRso;
#include WIILLR_RSO_CATALOG
#define RSO_COUNT (sizeof rso_catalog/sizeof *rso_catalog)
static const size_t dr_native_rel_code_count=RSO_COUNT;
typedef struct {u32 calls,returns,caller,services,checked;} WiiRsoSample;
typedef struct {
    u32 pc,lr,sp;
    const void *thread,*irq;
    u64 service;
    WiiRsoSample* sample;
} WiiRsoTrace;
typedef struct {
    u32 base,repair;
#if WIILLR_DEVELOPMENT
    u32 links;
    WiiRsoSample* samples;
#endif
} WiiRsoLive;
#else
static const DrNativeRelCode* const* const dr_native_rel_codes=NULL;
static const size_t dr_native_rel_code_count=0;
#endif
extern const u8* dr_native_mem1_read_span(const DrNativeCpu*,u32,unsigned);

#define GCN_DEV(statement) do {} while(0)
#define GC_WII_EXTENDED_CONTEXTS 1
#define GC_WII_CHECKED_LEAF 1
enum {
    PPC_MSR_RI=2u,PPC_MSR_DR=0x10u,PPC_MSR_IR=0x20u,PPC_MSR_EE=0x8000u,
    NATIVE_TIME_SERVICE,NATIVE_TIME_SHUTDOWN,NATIVE_TIME_OPERATION,NATIVE_TIME_MEMORY
};
#include "gc_wii/execution/sdk.inc"
#include "gc_wii/execution/frame.inc"

typedef struct {
    CPUState* cpu;
    WiiMachine* machine;
    bool (*renew)(void*);
    bool (*step)(void*,u32);
    bool function_force_page,checked_failure;
    u64 checked_pages,checked_targets,checked_cycles,checked_returns,ends[4];
    struct GcnNativeThread* landing_owner;
    void (*landing_profile)(DrNativeCpu*);
    bool landing_irq;
    u64 landings[2],landing_failures,rejected_tokens;
    void* host;
    GcnNativeBoundary irqs;
    bool failed,quit,redirected;
    u64 gather_noted,spent_gpu,observations;
    bool observed;
    u32 observed_pc;
    struct {u8* base;} function_memory;
    struct {u64 skipped,no_thread,task_checks,task_skipped,frame_checks,frame_skipped;} function_idle;
    bool task_bound,frame_bound;
#if defined(WIILLR_JUT_PROFILE)
    struct {bool bound,solid,frustum;u32 caller_sp,header,bytes,page,heap,capacity,reported;} jut;
#endif
#if defined(WIILLR_RSO_CATALOG)
    WiiRsoLive rso[RSO_COUNT];
#if WIILLR_DEVELOPMENT
    WiiRsoTrace rso_trace[192];
#endif
#endif
    u32* function_enter_pages;
    size_t function_invalid_entries;
    u8 function_vectors;
#if defined(WIILLR_SECONDARY_DOL)
    unsigned program;
#endif
    u64 function_fp_deliveries,native_dispatches;
    u64 interrupts,interrupt_retries,misses[5],retired,issued,withdrawals,elapsed;
#include "gc_wii/execution/owner.inc"
} GcnNativeMachine;
static GcnNativeMachine runtime;
#if defined(WIILLR_SECONDARY_DOL)
extern const DrNativeEntry secondary_dr_native_dol_entries[];
extern const size_t secondary_dr_native_dol_count;
extern const u32 secondary_dr_native_thread_load_rfi;
extern const DrNativeCodeSection secondary_dr_native_dol_code[];
extern const size_t secondary_dr_native_dol_code_count;
typedef struct {
    const DrNativeEntry* entries;
    const size_t* count;
    const DrNativeCodeSection* code;
    const size_t* sections;
    const u32* rfi;
} WiiProgram;
static const WiiProgram programs[]={
    {dr_native_dol_entries,&dr_native_dol_count,dr_native_dol_code,
     &dr_native_dol_code_count,&dr_native_thread_load_rfi},
    {secondary_dr_native_dol_entries,&secondary_dr_native_dol_count,secondary_dr_native_dol_code,
     &secondary_dr_native_dol_code_count,&secondary_dr_native_thread_load_rfi}
};
#define dr_native_dol_entries (programs[runtime.program].entries)
#define dr_native_dol_count (*programs[runtime.program].count)
#define dr_native_dol_code (programs[runtime.program].code)
#define dr_native_dol_code_count (*programs[runtime.program].sections)
#define dr_native_thread_load_rfi (*programs[runtime.program].rfi)
#endif

static u64 gcn_frame_now(void){return (u64)clock();}
static _Noreturn void function_fallback(DrNativeCpu*,u32,u32,DrNativeMiss);
static _Noreturn void function_unsupported(DrNativeCpu*,u32,u32);
static void function_refresh_entries(GcnNativeMachine*);
static void function_enter(DrNativeCpu*,u32);
static u32 function_checked_step(GcnNativeMachine*,u32);

static u8* function_ram(GcnNativeMachine* m,u32 offset,u32 size) {
    if(offset>=m->cpu->ram_size &&
       (offset<0x10000000u || offset-0x10000000u>=m->cpu->mem2_size))return NULL;
    u32 available=0;
    u8* p=gcn_mem_resolve(m->cpu,offset,&available);
    return p && size<=available ? p : NULL;
}

/* OSSetCurrentContext stores a cached pointer at D4 and its physical
 * address at C0. OSThread embeds this context as its first member. */
static bool function_valid_context(GcnNativeMachine* m,u32 context) {
    return !(context&3u) && context>=GC_RAM_BASE &&
        function_ram(m,context-GC_RAM_BASE,FUNCTION_OS_CONTEXT_SIZE)!=NULL;
}
static bool function_current_thread(GcnNativeMachine* m,u32 context) {
    if(context!=dr_native_read_be(m->cpu->ram+0xe4,4))return false;
    const u8* state=function_ram(m,context-GC_RAM_BASE+0x2c8u,2);
    return state && dr_native_read_be(state,2)==2u;
}

/* The SDK can save a suspended thread after marking it ready, waiting or
 * dead. E4 still identifies that thread until the loader selects another. */
static bool function_saving_thread(GcnNativeMachine* m,u32 context) {
    return context==dr_native_read_be(m->cpu->ram+0xe4,4) &&
           context==dr_native_read_be(m->cpu->ram+0xd4,4) &&
           function_ram(m,context-GC_RAM_BASE,0x2cau)!=NULL;
}

static bool image_writing(GcnNativeMachine* m,u32 offset,u32 size) {
    if(!function_ram(m,offset,size))return false;
    gcn_reservation_written(m->cpu,offset,size);
    return true;
}
static bool dma_memory_written(GcnNativeMachine* m,u32 offset,u32 size) {
    gcn_native_code_note_store(offset,size);
    return !m->function_code_dirty;
}
static bool host_write_ram(GcnNativeMachine* m,u32 offset,const u8* bytes,u32 size) {
    if(!image_writing(m,offset,size) || !dma_memory_written(m,offset,size))return false;
    memcpy(function_ram(m,offset,size),bytes,size);
    return true;
}

#include "gc_wii/execution/registers.inc"
#if defined(WIILLR_RSO_CATALOG)
static DrNativeFunction rso_start(GcnNativeMachine*,u32);
#define GC_WII_TRY_MODULE rso_start
#endif
#include "gc_wii/execution/dispatch.inc"
#include "gc_wii/execution/digest.inc"
#include "gc_wii/execution/vectors.inc"
#include "gc_wii/execution/interrupt.inc"
#include "gc_wii/execution/handlers.inc"

static void function_enter_page(GcnNativeMachine* m,u32 address) {
    const u32 page=(address-GC_RAM_BASE)>>12;
    m->function_enter_pages[page>>5]|=1u<<(page&31u);
}
#if defined(WIILLR_RSO_CATALOG)
#include "native_rso.inc"
#endif
#include "gc_wii/execution/refresh_dol.inc"
#include "gc_wii/execution/check_code.inc"
#if WIILLR_DEVELOPMENT
#include "native_probe.inc"
#endif

static bool function_poll_readable(GcnNativeMachine*,u32);
#if defined(WIILLR_JUT_PROFILE)
#include "native_jut.inc"
#endif
#if defined(WIILLR_FRAME_WAIT_DATA)
static u64 machine_device_deadline(GcnNativeMachine*);
static void function_service(DrNativeCpu*,u32);
#include "native_frame_wait.inc"
#endif
#if defined(WIILLR_TASK_POLL_DATA)
#include "gc_wii/execution/task_poll.inc"
static const GcnTaskPoll task_poll={WIILLR_TASK_POLL_DATA};
#endif

#if defined(WIILLR_SECONDARY_DOL)
/* A chain load replaces the address space. Never identify the executable
 * by its entry PC alone. The SDK and startup addresses can be identical. */
static void function_select_program(GcnNativeMachine* m) {
    const WiiProgram* next=&programs[m->program^1u];
    if(!*next->sections)return;
    for(size_t i=0;i<*next->sections;++i) {
        const DrNativeCodeSection* s=next->code+i;
        if(!s->size || s->address<GC_RAM_BASE ||
           (u64)s->address+s->size>GC_RAM_BASE+m->cpu->ram_size ||
           !function_code_matches(m,s->address-GC_RAM_BASE,s->size,s->digest))return;
    }
    for(size_t i=0;i<*next->count;++i) {
        const DrNativeEntry* e=next->entries+i;
        if(!e->size || (e->address&3u) || e->address<GC_RAM_BASE ||
           (u64)e->address+e->size>GC_RAM_BASE+m->cpu->ram_size)return;
    }
#if defined(WIILLR_RSO_CATALOG)
    for(size_t i=0;i<RSO_COUNT;++i) {
        if(m->rso[i].base)rso_withdraw(m,i,false);
        m->rso[i].repair=0;
        *dr_native_rel_codes[i]->bias=0;
    }
#endif
    memset(m->function_entries,0,m->cpu->ram_size/4u*sizeof(*m->function_entries));
    memset(m->function_points,0,m->cpu->ram_size/128u*sizeof(u32));
    m->function_vectors=0;
    m->program^=1u;
    for(size_t i=0;i<dr_native_dol_code_count;++i)
        gcn_native_code_watch(dr_native_dol_code[i].address,dr_native_dol_code[i].size);
    for(size_t i=0;i<dr_native_dol_count;++i)
        function_points_mark(m,dr_native_dol_entries[i].continuations,0,true);
#if WIILLR_DEVELOPMENT
    fprintf(stderr,"native program %u selected\n",m->program);
#endif
}
#endif

static void function_refresh_entries(GcnNativeMachine* m) {
    if(!m->function_code_dirty)return;
    m->function_code_dirty=false;
    const u32 pages=m->function_cpu.enter_page_count;
    memset(m->function_enter_pages,0,((pages+31u)>>5)*sizeof(u32));
#if defined(WIILLR_SECONDARY_DOL)
    function_select_program(m);
#endif
    function_refresh_dol(m);
    /* A direct call can bypass the linked table. Mark those entry
     * pages too, including a body that crosses a transformed page. */
    for(size_t i=0;i<dr_native_dol_count;i++) {
        const DrNativeEntry* e=dr_native_dol_entries+i;
        const u32 offset=e->address-GC_RAM_BASE;
        for(u32 page=offset>>12;page<=(offset+e->size-1u)>>12;page++) {
            if(!hook_pages[page])continue;
            m->function_entries[offset>>2]=NULL;
            function_enter_page(m,e->address);
            ++m->function_invalid_entries;
            break;
        }
    }
#if defined(WIILLR_TASK_POLL_DATA)
    m->task_bound=function_task_bound(m,&task_poll);
#endif
    m->function_cpu.enter_pages=m->function_enter_pages;
    m->function_cpu.enter=m->function_invalid_entries ? function_enter : NULL;
#if defined(WIILLR_RSO_CATALOG)
    rso_refresh(m);
#ifdef WIILLR_REL_UNLINK_ENTRY
    function_enter_page(m,WIILLR_REL_UNLINK_ENTRY);
    m->function_cpu.enter=function_enter;
#endif
#endif
#if defined(WIILLR_JUT_PROFILE)
    m->jut.frustum=jut.frustum.reg>=14 && jut.frustum.reg<32 &&
        jut_view_matches(m,jut.frustum.owner,jut.frustum.owner_hash) &&
        jut_view_matches(m,jut.frustum.callee,jut.frustum.callee_hash);
    if(m->jut.frustum) {
        function_enter_page(m,jut.frustum.callee);
        m->function_cpu.enter=function_enter;
    }
    m->jut.bound=jut_verified(m);
    if(m->jut.bound) {
        function_enter_page(m,jut.constructor);
        function_enter_page(m,jut.exp_alloc);
        if(jut.solid_alloc)function_enter_page(m,jut.solid_alloc);
        function_enter_page(m,jut.store_image);
        if(jut.raw_tail.alloc)function_enter_page(m,jut.raw_tail.alloc);
        m->function_cpu.enter=function_enter;
    }
#endif
#if defined(WIILLR_FRAME_WAIT_DATA)
    m->frame_bound=frame_wait_bound(m);
    if(m->frame_bound) {
        function_enter_page(m,frame_wait.yield_pc);
        m->function_cpu.enter=function_enter;
    }
#endif
#if WIILLR_DEVELOPMENT
    probe_refresh(m);
#endif
}
static void function_enter(DrNativeCpu* native,u32 pc) {
    GcnNativeMachine* m=native->host;
    const u32 offset=(pc&~0x40000000u)-GC_RAM_BASE;
    if(m->function_code_dirty || offset>=m->cpu->ram_size ||
       !m->function_entries[offset>>2])function_fallback(native,pc,pc,DR_NATIVE_MISS_CODE);
#if WIILLR_DEVELOPMENT
    probe_entry(m,native,pc);
#endif
#if defined(WIILLR_REL_UNLINK_ENTRY)
    /* The epilog has returned. Retire the binding before the SDK mutates
     * text. A write barrier can transfer control out of the generated
     * unlink routine before it reaches the normal return notification. */
    if(!native->continue_pc && pc==WIILLR_REL_UNLINK_ENTRY)
        rel_transition(native,pc,native->gpr[3],false);
#elif defined(WIILLR_RSO_CATALOG)
    if(!native->continue_pc)rso_check_exit(m,native,pc);
#endif
#if defined(WIILLR_JUT_PROFILE)
    // Widen the horizontal clipping planes only. The renderer already
    // expands the projection, and the ordinary camera must not change.
    if(m->jut.frustum && !native->continue_pc && pc==jut.frustum.callee && native->lr==jut.frustum.link) {
        const float width=wii_gx_visible_width(m->machine->gx_user);
        if(width>1.f) {
            DrNativeFloat* aspect=&native->nonvolatile_fpr[jut.frustum.reg-14];
            aspect->lane[0]=(float)(aspect->lane[0]*width);
#if WIILLR_DEVELOPMENT
            static bool reported;
            if(!reported){fprintf(stderr,"view: clipping aspect %.4f\n",aspect->lane[0]);reported=true;}
#endif
        }
    }
    if(m->jut.bound && !native->continue_pc)jut_entry(m,native,pc);
#endif
#if defined(WIILLR_FRAME_WAIT_DATA)
    /* Bring the generated service boundary forward. It can safely
     * return a resume token, unlike an entry notification. */
    if(pc==frame_wait.yield_pc && native->lr==frame_wait.return_pc && !native->continue_pc) {
        ++m->function_idle.frame_checks;
        if(native->work<native->deadline && frame_wait_eligible(native))native->deadline=native->work;
    }
#endif
}

static void function_dirty(GcnNativeMachine* m) {
    if(m->function_code_dirty)return;
    ++m->withdrawals;
    m->function_code_dirty=true;
    m->function_cpu.enter_pages=NULL;
    m->function_cpu.enter=function_enter;
    m->function_cpu.deadline=0;
}

#if defined(WIILLR_RSO_CATALOG)
static void function_module_write(u32 offset,u32 size) {
    GcnNativeMachine* m=&runtime;
    if(m->function_entries && size && offset<GC_MAIN_RAM_SIZE && rso_written(m,offset,size,RSO_WRITE))
        function_dirty(m);
}
#endif

static void function_invalidate(u32 address,u32 size) {
    GcnNativeMachine* m=&runtime;
    if(!m->function_entries || !size)return;
    const u32 offset=address&0x3fffffffu;
    if(offset<0xd00u)m->function_vectors=0;
    if(offset>=GC_MAIN_RAM_SIZE)return;
#if defined(WIILLR_RSO_CATALOG)
    if(rso_written(m,offset,size,RSO_INVALIDATE))function_dirty(m);
#endif
    if(m->function_code_dirty)return;
    for(size_t i=0;i<dr_native_dol_code_count;++i) {
        const DrNativeCodeSection* s=dr_native_dol_code+i;
        const u32 begin=s->address-GC_RAM_BASE;
        if((u64)offset+size<=begin || offset>=begin+s->size)continue;
        function_dirty(m);
        return;
    }
}

/* CPU work is monotone across all contexts. The Wii device domains
 * remain the only owner of elapsed device time. MMIO can observe that
 * coordinate between host turns, without ticking any device twice. */
static void function_clock_commit(GcnNativeMachine* m,int origin) {
    DrNativeCpu* native=&m->function_cpu;
    /* Publish the start of an observed instruction, as the page owner
     * does. Do not precharge later work that can still be handed back to
     * the guarded owner, including a rejected second bus operation. */
    if(origin==NATIVE_TIME_MEMORY) {
        /* Slow device callbacks may report a fault before the next
         * service poll. Keep their diagnostic bank at this operation. */
        m->cpu->pc=native->instruction_pc;
        m->cpu->lr=native->lr;
    }
    const u64 suffix=origin==NATIVE_TIME_MEMORY ? native->address_suffix :
                     origin==NATIVE_TIME_OPERATION ? native->unretired : 0;
    const u64 through=native->work-suffix;
    if(through>m->function_work) {
        const u64 delta=through-m->function_work;
        m->cpu->cycles+=delta;
        m->elapsed+=delta;
        m->function_work=through;
    }
    const u64 private_stores=native->gather.stores-m->gather_noted;
    m->machine->gx_cpu_gather_writes+=private_stores;
    m->machine->mmio_writes+=private_stores;
    m->gather_noted=native->gather.stores;
    /* A device access may see a precharged block. Count instructions
     * only after its suffix has either retired or been refunded. */
    if(origin==NATIVE_TIME_OPERATION || origin==NATIVE_TIME_MEMORY)return;
    const u64 retired=native->instructions-m->issued;
    m->issued=native->instructions;
    m->retired+=retired;
    gcn_native_retired_instructions+=retired;
}

static _Noreturn void function_fallback(DrNativeCpu* native,u32 site,u32 pc,DrNativeMiss why) {
    GcnNativeMachine* m=native->host;
    ++m->misses[why];
    const bool recoverable=!m->function_code_dirty && !m->failed && !m->quit &&
        !m->cpu->exception && !m->cpu->halted && !m->checked_failure;
    if(why==DR_NATIVE_MISS_RETURN && recoverable)function_restart(native,site,pc);
    if(native->unretired)native->instructions-=native->unretired_instructions;
    dr_native_publish_frame(native);
    if(recoverable && (why==DR_NATIVE_MISS_INSTRUCTION || why==DR_NATIVE_MISS_FP_STATE ||
        (why==DR_NATIVE_MISS_TARGET && native->depth>=native->depth_limit))) {
        /* Only the current C stack is stale. Other scheduled contexts
         * retain their suspended native frames and interrupt chains. */
        m->function_force_page=true;
        if(why==DR_NATIVE_MISS_INSTRUCTION || why==DR_NATIVE_MISS_FP_STATE)
            function_retry_interrupt(native,pc);
        function_restart(native,site,pc);
    }
    ++m->ends[m->function_code_dirty || why==DR_NATIVE_MISS_CODE ? 1 :
        m->failed || m->cpu->halted || m->checked_failure ? 2 : 3];
    function_clock_commit(m,NATIVE_TIME_SHUTDOWN);
    function_publish_state(native,pc);
    m->function_fallback_requested=true;
    function_leave(m);
}
static _Noreturn void function_unsupported(DrNativeCpu* native,u32 pc,u32 detail) {
    (void)detail;
    function_fallback(native,pc,pc,DR_NATIVE_MISS_INSTRUCTION);
}
static u64 machine_device_deadline(GcnNativeMachine* m) {
    CPUState* cpu=m->cpu;
    if(cpu->cycle_deadline<=cpu->cycles || !gcn_native_irq_quiet(&m->irqs,cpu))return 0;
    return cpu->cycle_deadline-cpu->cycles;
}
static u64 function_deadline_after(DrNativeCpu*,u64);
/* The active bank is authoritative across routine device service. The
 * host sees PC, LR and clock/exception registers at each boundary. Only
 * an actual request for the full bank pays to publish it. Repeated paused
 * commands see each other's edits. No control callback crosses a longjmp. */
static void function_observe_cpu(CPUState* cpu) {
    GcnNativeMachine* m=&runtime;
    if(!m->function_running || m->cpu!=cpu || m->observed)return;
    ++m->observations;
    m->observed=true;
    m->observed_pc=cpu->pc;
    function_publish_state(&m->function_cpu,cpu->pc);
}

static bool function_bank_edited(const GcnNativeMachine* m) {
    const CPUState* cpu=m->cpu;
    const DrNativeCpu* n=&m->function_cpu;
    if(m->observed_pc!=cpu->pc || cpu->lr!=n->lr || cpu->ctr!=n->ctr ||
       cpu->cr!=n->cr || cpu->xer!=n->xer || cpu->fpscr!=n->fpscr ||
       memcmp(cpu->gpr,n->gpr,sizeof n->gpr) ||
       memcmp(cpu->gpr+14,n->nonvolatile_gpr,sizeof n->nonvolatile_gpr))return true;
    for(unsigned i=0;i<32;++i) {
        const DrNativeFloat* f=i<14 ? n->fpr+i : n->nonvolatile_fpr+i-14;
        if(memcmp(&cpu->fpr[i],&f->lane[0],sizeof f->lane[0]) ||
           memcmp(&cpu->ps1[i],&f->lane[1],sizeof f->lane[1]))return true;
    }
    return false;
}

static void function_poll_host(DrNativeCpu* native,u32 pc) {
    GcnNativeMachine* m=native->host;
    CPUState* cpu=m->cpu;
    cpu->lr=native->lr;
    m->observed=false;
    const bool renewed=m->renew(m->host);
    if(m->observed && function_bank_edited(m)) {
        /* The observer owns the new bank. Superseded C frames cannot
         * consume its return address or alias an earlier saved token. */
        ++m->ends[renewed ? 3 : 0];
        m->quit=!renewed;
        m->function_fallback_requested=true;
        function_leave(m);
    }
    if(!renewed) {
        function_publish_state(native,cpu->pc);
        ++m->ends[0];
        m->quit=true;
        m->function_fallback_requested=true;
        function_leave(m);
    }
    native->direct_stores=!cpu->reserve_valid;
    if(cpu->exception) {
        const bool external=cpu->exception==PPC_EXC_EXTERNAL;
        if(!external && cpu->exception!=PPC_EXC_DECREMENTER)
            function_fallback(native,pc,cpu->pc,DR_NATIVE_MISS_TARGET);
        ++m->interrupts;
        /* The host already took this interrupt and armed the next horizon.
         * Do not service it a second time because of the dispatcher latch.
         * SRR0/SRR1 and the vector PC identify the architectural delivery. */
        cpu->exception=0;
        if(m->function_code_dirty)function_fallback(native,pc,cpu->pc,DR_NATIVE_MISS_CODE);
        native->deadline=function_deadline_after(native,machine_device_deadline(m));
        function_dispatch_vector(native,pc,external);
    }
}

#include "wiillr/gx_output.h"
static bool function_poll_readable(GcnNativeMachine* m,u32 address) {
    /* A guest load may materialize resident graphics bytes, but a
     * speculative poll may not. Include page-sharing padding. */
    return !m->machine->gx_user ||
        !wii_gx_output_pending(m->machine->gx_user,address&~4095u,4096u);
}
#include "gc_wii/execution/service.inc"
#include "gc_wii/execution/session.inc"

static void function_service_generated(DrNativeCpu* native,u32 pc) {
    GcnNativeMachine* m=native->host;
    ++m->function_generated_services;
    function_service(native,pc);
#if defined(WIILLR_FRAME_WAIT_DATA)
    if(pc==frame_wait.yield_pc && native->lr==frame_wait.return_pc) {
        frame_wait_service(native,pc);
        return;
    }
#endif
    if(m->machine->idle_memory_serial && !native->resume &&
       (m->cpu->msr&PPC_MSR_EE)) {
        const u64 before=m->function_idle.skipped;
#if defined(WIILLR_TASK_POLL_DATA)
        if(pc==task_poll.walker+0x28u || pc==task_poll.dispatcher+0x1cu)
            function_task_poll(native,pc,&task_poll);
        else
#endif
            function_poll_wait(native,pc);
        if(m->function_idle.skipped!=before) {
            const u64 delta=m->function_idle.skipped-before;
            ppc_idle_note_cycles(delta);
            if(!dr_native_read_be(m->cpu->ram+0xe4,4))m->function_idle.no_thread+=delta;
        }
    }
}

/* Only wholly resident operations and registers with an unconditional
 * matching bus handler can run with a local bank. An unsupported register,
 * faultable span or mixed-width boundary goes to the checked page before
 * the first lane is consumed. */
static bool function_admit(DrNativeCpu* native,u32 ea,unsigned bytes,bool writing) {
    GcnNativeMachine* m=native->host;
    u32 available=0;
    if(!bytes || bytes-1u>UINT32_MAX-ea)return false;
    if(gcn_mem_resolve(m->cpu,ea,&available)) {
        if(bytes>available)return false;
        if(writing && (ea&0x3fffffffu)<GC_MAIN_RAM_SIZE) {
            const u32 offset=ea&0x3fffffffu;
            if((gcn_native_store_pages[offset>>12] |
                gcn_native_store_pages[(offset+bytes-1u)>>12])&GCN_NATIVE_STORE_OBSERVED) {
#if defined(WIILLR_RSO_CATALOG)
                if(rso_written(m,offset,bytes,RSO_PROBE))return false;
#endif
                for(size_t i=0;i<dr_native_dol_code_count;++i) {
                    const DrNativeCodeSection* section=dr_native_dol_code+i;
                    const u32 begin=section->address-GC_RAM_BASE;
                    if((u64)offset+bytes>begin && offset<begin+section->size)return false;
                }
            }
        }
        return true;
    }
    return wii_machine_native_register(m->machine,ea,bytes,writing);
}

/* Only a consumed GPU deadline can be replaced. The original work
 * coordinate must name this exact due cycle, with no coincident observer,
 * interrupt, shutdown or invalidation. A precharged suffix is still
 * refundable, so compare with committed work, not native->work. */
static bool function_spent_gpu(GcnNativeMachine* m) {
    _Static_assert(GCN_DOMAIN_GPU==(1u<<1),"GPU deadline index");
    const GcnDeviceDomains* d=&m->machine->domains;
    const u64 due=m->cpu->cycle_deadline,now=m->cpu->cycles;
    if(!due || due>now || due!=d->due[1] || d->dirty || d->active || d->failed ||
       m->machine->renewal_limit<=now || m->function_code_dirty ||
       !m->function_cpu.deadline || now-due>m->function_work ||
       m->function_cpu.deadline!=m->function_work-(now-due) ||
       !gcn_native_irq_quiet(&m->irqs,m->cpu))return false;
    for(unsigned i=0;i<GCN_DOMAIN_COUNT;i++)if(i!=1 && d->due[i]<=now)return false;
    /* A coincident DEC edge belongs to the CPU, even when EE is masked. */
    return wii_machine_clock_deadline(m->machine)>now;
}
static void function_rearm(DrNativeCpu* native,bool gpu_candidate) {
    GcnNativeMachine* m=native->host;
    CPUState* cpu=m->cpu;
    const u64 next=wii_machine_deadline(m->machine,cpu->cycles);
    if(gpu_candidate) {
        const GcnDeviceDomains* d=&m->machine->domains;
        if(d->now==cpu->cycles && d->cursor[1]==cpu->cycles && d->next_due>cpu->cycles &&
           !d->failed && !d->active && !d->dirty && !m->function_code_dirty &&
           !m->quit && !m->failed && gcn_native_irq_quiet(&m->irqs,cpu)) {
            const u64 host=m->machine->renewal_limit;
            cpu->cycle_deadline=next<host ? next:host;
            native->deadline=m->function_work+(cpu->cycle_deadline-cpu->cycles);
            ++m->spent_gpu;
        }
    }
    if(next<cpu->cycle_deadline)cpu->cycle_deadline=next;
    /* The remaining device time is relative to committed time, even
     * while the local work register includes a later block suffix. */
    function_limit_deadline_from(m,native,m->function_work);
    if(cpu->halted) {
        m->failed=true;
        function_fallback(native,cpu->pc,cpu->pc,DR_NATIVE_MISS_TARGET);
    }
}
static u32 function_read(DrNativeCpu* native,u32 ea,unsigned width) {
    GcnNativeMachine* m=native->host;
    CPUState* cpu=m->cpu;
    if(width!=1 && width!=2 && width!=4)function_unsupported(native,native->instruction_pc,width);
    const u8* p=gcn_mem_resolve(cpu,ea,NULL);
    if(p)return dr_native_read_be(p,width);
    function_clock_commit(m,NATIVE_TIME_MEMORY);
    const u32 pc=native->instruction_pc;
    const u32 value=width==4 ? mem_read32(cpu,ea,pc) :
                    width==2 ? mem_read16(cpu,ea,pc) : mem_read8(cpu,ea,pc);
    function_rearm(native,false);
    return value;
}
static void function_write(DrNativeCpu* native,u32 ea,unsigned width,u32 value) {
    GcnNativeMachine* m=native->host;
    CPUState* cpu=m->cpu;
    if(width!=1 && width!=2 && width!=4)function_unsupported(native,native->instruction_pc,width);
    const bool device=!gcn_mem_resolve(cpu,ea,NULL);
    if(device)function_clock_commit(m,NATIVE_TIME_MEMORY);
    const bool spent=device && ((ea&0x3fffffffu)-0x0c008000u<GCN_GP_SIZE) &&
        native->gather.observe && function_spent_gpu(m);
    const u32 pc=native->instruction_pc;
    if(width==4)mem_write32(cpu,ea,value,pc);
    else if(width==2)mem_write16(cpu,ea,(u16)value,pc);
    else mem_write8(cpu,ea,(u8)value,pc);
    if(device)function_rearm(native,spent);
}

/* As in gcnllr's function_gather, this is the typed observer for a first
 * word, a completed burst or an elapsed deadline. The shared CPU handles
 * private middle stores. A linked FIFO can publish the original RAM block
 * and transfer command ownership without scheduling a second RAM read. */
static void function_gather(DrNativeCpu* native,u32 ea,unsigned width,u32 value) {
    GcnNativeMachine* m=native->host;
    WiiMachine* machine=m->machine;
    CPUState* cpu=m->cpu;
    if(gcn_watch_len || cpu->halted || m->failed || m->quit ||
       machine->domains.active || machine->domains.failed ||
       !wii_machine_private_gather(machine) ||
       (width!=1 && width!=2 && width!=4) || (ea&(width-1u)) ||
       (ea&0x3fffffffu)-0x0c008000u>GCN_GP_SIZE-width ||
       (width==4 && value==0x45000002u)) {
        function_write(native,ea,width,value);
        return;
    }
    /* Like the GameCube owner, publish time when starting GPU work.
     * A linked stream already has an armed service deadline. Ordinary
     * producer stores inside that interval need no device turn. */
    if(machine->gx_stream.size && machine->gx_stream.size<sizeof(machine->gx_stream.data) &&
       machine->gp.stream && native->work<native->deadline &&
       machine->cp.gp_link_enable && machine->cp.gp_read_enable && !gcn_cp_at_breakpoint(&machine->cp) &&
       !gcn_cp_fifo_rw_distance(&machine->cp) &&
       gcn_cp_fifo_read_pointer(&machine->cp)==machine->pi.reg[GCN_PI_FIFO_WPTR>>2]) {
        const bool burst=machine->gp.count+width>=GCN_GP_GATHER_SIZE;
        ++machine->mmio_writes;
        ++machine->gx_typed_writes;
        wii_machine_gather_write(machine,cpu,ea,value,(u8)width);
        if(burst)++machine->gx_typed_bursts;
        if(cpu->halted || !gcn_native_irq_quiet(&m->irqs,cpu))native->deadline=native->work;
        return;
    }
    function_clock_commit(m,NATIVE_TIME_MEMORY);
    const bool spent=function_spent_gpu(m);
    ++machine->mmio_writes;
    if(wii_machine_begin_gather(machine,cpu)) {
        ++machine->gx_typed_writes;
        const bool burst=machine->gp.count+width>=GCN_GP_GATHER_SIZE;
        wii_machine_gather_write(machine,cpu,ea,value,(u8)width);
        if(burst && !cpu->halted)++machine->gx_typed_bursts;
    }
    function_rearm(native,spent);
}

/* As in gcnllr, a synchronous transfer between ordinary RAM and the
 * locked cache does not unwind its caller. Resolve the whole range before
 * touching either bank. Device accesses and code writes stay checked. */
static bool function_locked_dma(DrNativeCpu* native,u32 lower) {
    GcnNativeMachine* m=native->host;
    CPUState* cpu=m->cpu;
    const u32 upper=cpu->spr[922],address=upper&~31u;
    const u32 lines=((upper&31u)<<2)|((lower>>2)&3u);
    const u32 bytes=(lines?lines:128u)*32u;
    const bool load=(lower&16u)!=0;
    u32 available=0;
    u8* ram=gcn_mem_resolve(cpu,address,&available);
    if(!ram || bytes>available || address>=GCN_L1_CACHE_BASE ||
       !native->locked_cache || native->locked_cache_size!=GCN_L1_CACHE_SIZE ||
       !function_admit(native,address,bytes,!load))return false;
    const u32 offset=lower&((GCN_L1_CACHE_SIZE-1u)&~31u);
    const u32 left=GCN_L1_CACHE_SIZE-offset;
    const u32 first=bytes<left?bytes:left;
    u8* cache=native->locked_cache;
    cpu->spr[923]=lower&~2u;
    if(load) {
        gcn_reservation_written(cpu,GCN_L1_CACHE_BASE+offset,first);
        memcpy(cache+offset,ram,first);
        if(bytes>first) {
            gcn_reservation_written(cpu,GCN_L1_CACHE_BASE,bytes-first);
            memcpy(cache,ram+first,bytes-first);
        }
    } else {
        gcn_reservation_written(cpu,address,bytes);
        gcn_native_code_note_store(address,bytes);
        memcpy(ram,cache+offset,first);
        if(bytes>first)memcpy(ram+first,cache,bytes-first);
    }
    return true;
}

static u32 function_system(DrNativeCpu* native,u32 pc,DrNativeSystemOp op,u32 selector,u32 value) {
    GcnNativeMachine* m=native->host;
    CPUState* cpu=m->cpu;
    const bool clock_access=op==DR_NATIVE_TB_READ ||
        ((op==DR_NATIVE_SPR_READ || op==DR_NATIVE_SPR_WRITE) &&
         (selector==22 || selector==268 || selector==269 || selector==284 || selector==285));
    if(op==DR_NATIVE_SPR_WRITE && selector==923u && (value&2u)) {
        if(!function_locked_dma(native,value))
            function_fallback(native,pc,pc,DR_NATIVE_MISS_INSTRUCTION);
        if(m->function_code_dirty)function_fallback(native,pc,pc+4u,DR_NATIVE_MISS_CODE);
        return 0;
    }
    if((op==DR_NATIVE_DC_ZERO || op==DR_NATIVE_LC_ZERO) &&
       (!gcn_mem_resolve(cpu,value&~31u,NULL) || !function_admit(native,value&~31u,32u,true)))
        function_fallback(native,pc,pc,DR_NATIVE_MISS_INSTRUCTION);
    if(clock_access)function_clock_commit(m,NATIVE_TIME_OPERATION);
#if WIILLR_SCHED_DEADLINE
    /* Reading TB inside the active horizon observes the instruction
     * start. function_clock_commit already subtracted the block suffix.
     * Only project through the elapsed CPU time since the register credit.
     * The next device observer still advances DEC and TB together. */
    if(op==DR_NATIVE_TB_READ && (selector==268u || selector==269u) &&
       native->work<native->deadline && cpu->cycles<cpu->cycle_deadline &&
       cpu->cycles>=m->machine->last_cycles && !cpu->exception && !cpu->halted &&
       !m->machine->domains.active && !m->machine->domains.failed &&
       gcn_native_irq_quiet(&m->irqs,cpu)) {
        return gc_wii_ppc_clock_read(cpu->timebase,m->machine->tb_phase,
                                     cpu->cycles-m->machine->last_cycles,selector==269u);
    }
#endif
    u32 result=0;
    switch(op) {
    case DR_NATIVE_SPR_READ:result=ppc_mfspr(cpu,(u16)selector,pc);break;
    case DR_NATIVE_SPR_WRITE:ppc_mtspr(cpu,(u16)selector,value,pc);break;
    case DR_NATIVE_TB_READ:result=ppc_mftb(cpu,(u16)selector,pc);break;
    case DR_NATIVE_MSR_READ:return cpu->msr;
    case DR_NATIVE_MSR_WRITE:cpu->msr=value;break;
    case DR_NATIVE_FENCE:ppc_memory_fence();break;
    /* Wii RAM is coherent. Keep explicit instruction invalidation. */
    case DR_NATIVE_DC_FLUSH:case DR_NATIVE_DC_STORE:case DR_NATIVE_DC_INVALIDATE:break;
    case DR_NATIVE_DC_ZERO:ppc_dcbz(cpu,value,pc);break;
    case DR_NATIVE_LC_ZERO:ppc_dcbz_l(cpu,value,pc);break;
    case DR_NATIVE_IC_INVALIDATE:
        ppc_icbi(cpu,value);
        function_check_code(native,pc+4u);
        break;
    case DR_NATIVE_SYSTEM_CALL: {
        ppc_system_call_exception(cpu,pc);
        const u32 vector=cpu->pc;
        if(vector!=PPC_VECTOR_SYSTEM_CALL)function_fallback(native,pc,vector,DR_NATIVE_MISS_TARGET);
        function_verify_vector(native,pc,vector,28u,0xe50fc2ad9661115aull,FUNCTION_CHECKED_CACHE_SYNC);
        native->gpr[9]=ppc_mfspr(cpu,1008,vector);
        native->gpr[10]=native->gpr[9]|8u;
        ppc_memory_fence();
        ppc_rfi(cpu,vector);
        break;
    }
    case DR_NATIVE_RFI:
        ppc_rfi(cpu,pc);
        if(cpu->exception)function_fallback(native,pc,cpu->pc,DR_NATIVE_MISS_TARGET);
        if(!gcn_native_irq_quiet(&m->irqs,cpu))native->deadline=native->work;
        if(m->function_code_dirty)function_fallback(native,pc,cpu->pc,DR_NATIVE_MISS_CODE);
        if(function_return_context(native,pc))return 0;
        if(cpu->pc==(native->lr&~3u))break;
        if(!(cpu->msr&PPC_MSR_IR) && cpu->pc<cpu->ram_size)result=cpu->pc|GC_RAM_BASE;
        else function_restart(native,pc,cpu->pc);
        break;
    case DR_NATIVE_WAIT_TB_LOW:
        function_unsupported(native,pc,selector);
    }
    if(cpu->exception)function_fallback(native,pc,cpu->pc,DR_NATIVE_MISS_TARGET);
    if(clock_access && op==DR_NATIVE_SPR_WRITE)function_rearm(native,false);
    if(!gcn_native_irq_quiet(&m->irqs,cpu))native->deadline=native->work;
    return result;
}

/* Run one ordinary checked page outside C++ fault frames. A one-cycle
 * horizon requests a bounded block. It must not replace an earlier event
 * or consume the enclosing host turn. */
static u32 function_checked_step(GcnNativeMachine* m,u32 pc) {
    DrNativeCpu* native=&m->function_cpu;
    CPUState* cpu=m->cpu;
    if(native->work>=native->deadline) {
        function_service_owned(native,pc,false);
        if(native->resume)return pc;
    }
    function_clock_commit(m,NATIVE_TIME_OPERATION);
    function_publish_state(native,pc);
    const u64 before=cpu->cycles,deadline=cpu->cycle_deadline;
    const u32 owner=dr_native_read_be(cpu->ram+0xe4,4);
    if(deadline>before+1u)cpu->cycle_deadline=before+1u;
#if defined(WIILLR_RSO_CATALOG) && WIILLR_DEVELOPMENT
    rso_checked(m,pc);
#endif
    ++m->checked_pages;
    u32 rfi=UINT32_MAX;
    const bool watch=m->function_interrupt || m->function_thread;
    if(watch)gcn_native_watch_rfi(cpu,&rfi);
    const bool ok=m->step(m->host,pc);
    if(watch)gcn_native_watch_rfi(NULL,NULL);
    cpu->cycle_deadline=deadline;
    function_import_state(m);
    native->direct_stores=!cpu->reserve_valid;
    m->checked_cycles+=cpu->cycles-before;
    native->work+=cpu->cycles-before;
    m->function_work=native->work;
    if(!ok || cpu->halted || cpu->exception ||
       (before==cpu->cycles && pc==cpu->pc) ||
       owner!=dr_native_read_be(cpu->ram+0xe4,4)) {
        m->checked_failure=true;
        function_fallback(native,pc,cpu->pc,DR_NATIVE_MISS_TARGET);
    }
    if(m->function_code_dirty)function_fallback(native,pc,cpu->pc,DR_NATIVE_MISS_CODE);
    function_rearm(native,false);
    if(rfi!=UINT32_MAX) {
        ++m->checked_returns;
        /* A page can contain several instructions before its RFI. Admit
         * a thread transfer only from the actual, verified SDK loader.
         * The page and its C++ guest-fault guard have now both returned. */
        if(rfi==dr_native_thread_load_rfi) {
            const DrNativeEntry* body=function_containing(dr_native_dol_entries,dr_native_dol_count,rfi);
            if(!body || !function_code_matches(m,body->address-GC_RAM_BASE,body->size,body->digest))
                function_fallback(native,rfi,cpu->pc,DR_NATIVE_MISS_CODE);
        }
        if(!function_return_context(native,rfi) && cpu->pc!=(native->lr&~3u))
            function_restart(native,rfi,cpu->pc);
    }
    return cpu->pc;
}

/* An ordinary indirect call into the page catalog can finish under its
 * native caller. Re-enter native code as soon as a verified body is reached,
 * retaining the calling fiber. A nonlocal return restarts that fiber. */
static void function_checked_target(DrNativeCpu* native,u8* memory) {
    GcnNativeMachine* m=native->host;
    const u32 expected=native->lr&~3u;
    const u32 entry_sp=native->gpr[1],entry_owner=dr_native_read_be(m->cpu->ram+0xe4,4);
    const u8* link=function_ram(m,entry_sp-GC_RAM_BASE,4);
    const u32 caller_sp=link ? dr_native_read_be(link,4) : 0;
    const GcnNativeThread* thread=m->function_thread;
    const GcnNativeInterruptFrame* interrupt=m->function_interrupt;
    const u32 site=native->checked_pc;
    u32 pc=site;
    if(m->function_code_dirty)function_fallback(native,pc,pc,DR_NATIVE_MISS_CODE);
    u32 start=0;
    DrNativeFunction run=function_native_at(m,pc,&start);
    /* Discovery can bind a prolog during lookup. Dispatch the new entry
     * directly. A continuation still needs the caller and unwind checks. */
    if(run && !start) {
        ++m->native_dispatches;
        run(native,memory);
        return;
    }
    ++m->checked_targets;
    ++native->depth;
    for(;;) {
        if(run) {
            native->continue_pc=start;
            ++m->native_dispatches;
            if(start)++m->function_continuations;
            run(native,memory);
            if(native->resume)break;
            pc=native->lr&~3u;
        } else {
            pc=function_checked_step(m,pc);
            if(native->resume)break;
        }
        /* A nested callback can hit the same link address on a deeper
         * guest stack. Only this activation can return to our C caller.
         * Do not consume an IRQ or SDK token on this generic path. */
        if((thread && m->function_thread!=thread) ||
           entry_owner!=dr_native_read_be(m->cpu->ram+0xe4,4) ||
           m->function_interrupt!=interrupt) {
            m->checked_failure=true;
            function_fallback(native,site,pc,DR_NATIVE_MISS_TARGET);
        }
        const u32 sp=native->gpr[1];
        if(sp==entry_sp && pc==expected) {
            if((native->lr&~3u)==expected)break;
            function_restart(native,site,pc);
        }
        /* The caller's backchain is a bound on this downward-growing
         * stack. If it too has unwound, discard this fiber's stale C
         * frames, retaining the current guest bank and every other fiber.
         * A callback using another stack is not by itself an unwind. */
        if(link && caller_sp>entry_sp && sp==caller_sp &&
           function_ram(m,caller_sp-GC_RAM_BASE,4) && pc==(native->lr&~3u))
            function_restart(native,site,pc);
        if(m->function_code_dirty)function_fallback(native,pc,pc,DR_NATIVE_MISS_CODE);
        run=function_native_at(m,pc,&start);
    }
    --native->depth;
}

static void function_dispose(void) {
    GcnNativeMachine* m=&runtime;
#if defined(WIILLR_RSO_CATALOG)
    gcn_native_code_set_content_observer(NULL);
    for(size_t i=0;i<RSO_COUNT;++i) {
        *dr_native_rel_codes[i]->bias=0;
#if WIILLR_DEVELOPMENT
        free(m->rso[i].samples);
#endif
    }
#endif
    free(m->function_entries);free(m->function_points);free(m->function_enter_pages);
    *m=(GcnNativeMachine){0};
}
static int function_sample(char*,unsigned);
static bool function_install(CPUState* cpu) {
    GcnNativeMachine* m=&runtime;
    m->cpu=cpu;m->machine=cpu->external_user_data;
    m->irqs.decrementer_pending=ppc_native_decrementer_pending();
    m->irqs.bound=m->irqs.decrementer_pending && gcn_pi_native_boundary(&m->irqs);
    if(!m->irqs.bound || !m->machine || cpu->ram_size!=GC_MAIN_RAM_SIZE ||
       cpu->mem2_size>WII_MEM2_SIZE || (cpu->mem2_size && !cpu->mem2))return false;
    const u32 pages=cpu->ram_size>>12;
    m->function_entries=calloc(cpu->ram_size/4u,sizeof(*m->function_entries));
    m->function_points=calloc(cpu->ram_size/128u,sizeof(u32));
    m->function_enter_pages=calloc((pages+31u)>>5,sizeof(u32));
    if(!m->function_entries || !m->function_points || !m->function_enter_pages)return false;
    for(size_t i=0;i<dr_native_dol_code_count;i++) {
        const DrNativeCodeSection* s=dr_native_dol_code+i;
        if(!s->size || s->address<GC_RAM_BASE ||
           (u64)s->address+s->size>GC_RAM_BASE+cpu->ram_size)return false;
        gcn_native_code_watch(s->address,s->size);
    }
    gcn_native_code_watch(0,4096);
    for(size_t i=0;i<dr_native_dol_count;++i) {
        const DrNativeEntry* e=dr_native_dol_entries+i;
        if(!e->size || (e->address&3u) || e->address<GC_RAM_BASE ||
           (u64)e->address+e->size>GC_RAM_BASE+cpu->ram_size)return false;
        function_points_mark(m,e->continuations,0,true);
    }
#if defined(WIILLR_RSO_CATALOG) && WIILLR_DEVELOPMENT
    for(size_t i=0;i<RSO_COUNT;++i)
        m->rso[i].samples=calloc(dr_native_rel_codes[i]->entry_count,sizeof(WiiRsoSample));
#endif
#if defined(WIILLR_RSO_CATALOG)
    gcn_native_code_set_content_observer(function_module_write);
#endif
    m->function_memory.base=cpu->ram;
    m->function_cpu=(DrNativeCpu){
        .host=m,.linked=m->function_entries,.msr=&cpu->msr,.gqr=cpu->gqr,
        .mem1=cpu->ram,.mem1_size=cpu->ram_size,.memory_pages=gcn_native_store_pages,
        .mem2=cpu->mem2,.mem2_size=cpu->mem2_size,
        .mem2_pages=gcn_native_store_pages+(0x10000000u>>12),
        .enter_base=GC_RAM_BASE,.enter_page_count=pages,
#if defined(WIILLR_RSO_CATALOG) && WIILLR_DEVELOPMENT
        .observe_entry=rso_observe,
#endif
#ifdef WIILLR_REL_V3
        .rel_transition=rel_transition,
#endif
        .checked_target=function_checked_target,
        .admit=function_admit,.read=function_read,.write=function_write,
        .system=function_system,.thread_save=function_thread_save,
        .service=function_service_generated,.fp_unavailable=function_fp_unavailable,
        .fallback=function_fallback,.unsupported=function_unsupported,.depth_limit=192
    };
#if DR_NATIVE_RAM_VIEW
    if(!dr_native_bind_ram_view(&m->function_cpu,sizeof gcn_native_store_pages / sizeof gcn_native_store_pages[0]))return false;
#endif
    /* Locked-cache DMA is synchronous in cpu_glue. Its guest command
     * goes through the checked owner before any direct access can resume. */
    m->function_cpu.locked_cache=gcn_mem_locked_l1(cpu,&m->function_cpu.locked_cache_size);
    m->function_code_dirty=true;
    m->machine->execution_sample=function_sample;
    m->machine->observe_cpu=function_observe_cpu;
    return true;
}

bool wii_native_session(CPUState* cpu,bool (*renew)(void*),bool (*step)(void*,u32),void* host) {
    GcnNativeMachine* m=&runtime;
    if(!bindings_ready || chain_stop || gcn_watch_len || cpu->exception || cpu->halted ||
       !cpu->external_user_data || cpu->pc-GC_RAM_BASE>=cpu->ram_size ||
       (cpu->pc&3u) || !cpu->cycle_deadline || cpu->cycles>=cpu->cycle_deadline)return false;
    /* A fresh provider or a restored allocation cannot inherit a view,
     * code identity, or a continuation from the old backing. In-place
     * restores retain the same pointers and the live invalidation map. */
    if(m->function_running)return false;
    if(m->function_entries && m->cpu==cpu &&
       (m->function_cpu.mem1!=cpu->ram || m->function_cpu.mem1_size!=cpu->ram_size ||
        m->function_cpu.mem2!=cpu->mem2 || m->function_cpu.mem2_size!=cpu->mem2_size))
        function_dispose();
    if(!m->function_entries && !function_containing(dr_native_dol_entries,dr_native_dol_count,cpu->pc))return false;
    if(!m->function_entries && !function_install(cpu)) {
        function_dispose();
        fprintf(stderr,"Could not bind the native function owner\n");
        cpu->halted=true;return true;
    }
    if(m->cpu!=cpu)return false;
    function_refresh_entries(m);
    if(!function_native_at(m,cpu->pc,NULL))return false;
    m->host=host;m->renew=renew;m->step=step;
    m->checked_failure=false;m->function_force_page=false;
    DrNativeCpu* native=&m->function_cpu;
    native->work=m->function_work;
    native->deadline=function_deadline_after(native,machine_device_deadline(m));
    native->frame=NULL;native->resume=NULL;native->resume_landed=NULL;
    native->unretired=0;native->continue_pc=0;native->depth=0;
    native->direct_stores=!cpu->reserve_valid;
    /* Private middle stores never publish a burst. The typed observer
     * owns first and crossing writes, including all PI and CP effects. */
    WiiMachine* machine=m->machine;
    /* A successful first store or a retained partial burst excludes a
     * new native graphics claim. The serial RAM capability is fixed at
     * renderer startup. Only this binding permits direct GP admission. */
    _Static_assert(GCN_GP_SIZE==32u && GCN_GP_GATHER_SIZE==32u,"Unexpected GP layout");
    native->gather.observe=wii_machine_private_gather(machine) ? function_gather : NULL;
    native->gather.data=machine->gp.stage;native->gather.size=&machine->gp.count;
    native->gather.bytes=&machine->gx_cpu_gather_bytes;
    native->gather.failed=&m->failed;native->gather.device_failed=&m->quit;
    native->gather.redirected=&m->redirected;native->gather.reserve_first=true;
    m->function_fallback_requested=false;m->quit=false;m->failed=false;
    function_import_state(m);
    ++m->function_entries_run;
    m->function_running=true;
    function_session_run(m);
#if WIILLR_DEVELOPMENT
    if(entry_probe && entry_probe->busy) {
        fprintf(stderr,"wiillr: development call escaped its native context\n");
        cpu->halted=true;
    }
#endif
    function_session_close(m);
    m->landing_owner=NULL;
    m->landing_profile=NULL;
    return true;
}

static int function_sample(char* buffer,unsigned capacity) {
    const GcnNativeMachine* m=&runtime;
    return snprintf(buffer,capacity,"\"shared_functions\":{\"sessions\":%llu,\"dispatches\":%llu,\"instructions\":%llu,"
           "\"cycles\":%llu,\"skipped\":%llu,\"skipped_no_thread\":%llu,\"services\":%llu,\"interrupts\":%llu,"
           "\"frame_checks\":%llu,\"frame_skipped\":%llu,"
           "\"task_checks\":%llu,\"task_skipped\":%llu,\"fp_traps\":%llu,\"saves\":%llu,\"switches\":%llu,\"resumes\":%llu,"
           "\"restarts\":%llu,\"continuations\":%llu,\"withdrawals\":%llu,"
           "\"saved_landed\":%llu,\"irq_landed\":%llu,\"landing_failures\":%llu,\"rejected_tokens\":%llu,"
           "\"checked_pages\":%llu,\"checked_targets\":%llu,\"checked_cycles\":%llu,\"checked_rfi\":%llu,\"irq_returns\":%llu,\"irq_retries\":%llu,"
           "\"terminal\":%llu,\"invalidated\":%llu,\"fault\":%llu,\"context\":%llu,"
           "\"private_gather_stores\":%llu,\"spent_gpu\":%llu,\"observations\":%llu,\"misses\":[%llu,%llu,%llu,%llu,%llu]}",
#define COUNT(x) (unsigned long long)m->x
        COUNT(function_entries_run),COUNT(native_dispatches),COUNT(retired),COUNT(elapsed),
        COUNT(function_idle.skipped),COUNT(function_idle.no_thread),COUNT(function_services),COUNT(interrupts),
        COUNT(function_idle.frame_checks),COUNT(function_idle.frame_skipped),
        COUNT(function_idle.task_checks),COUNT(function_idle.task_skipped),COUNT(function_fp_deliveries),COUNT(function_resume_events[GCN_RESUME_THREAD_SAVE]),
        COUNT(function_switches),COUNT(function_resume_events[GCN_RESUME_AFTER_FIBER_SWITCH]),
        COUNT(function_restarts),COUNT(function_continuations),COUNT(withdrawals),
        COUNT(landings[0]),COUNT(landings[1]),COUNT(landing_failures),COUNT(rejected_tokens),
        COUNT(checked_pages),COUNT(checked_targets),COUNT(checked_cycles),COUNT(checked_returns),
        COUNT(function_resume_events[GCN_RESUME_RFI_INTERRUPT]),COUNT(interrupt_retries),
        COUNT(ends[0]),COUNT(ends[1]),COUNT(ends[2]),COUNT(ends[3]),
        COUNT(function_cpu.gather.stores),COUNT(spent_gpu),COUNT(observations),COUNT(misses[0]),COUNT(misses[1]),
        COUNT(misses[2]),COUNT(misses[3]),COUNT(misses[4]));
#undef COUNT
}


#if WIILLR_DEVELOPMENT
/* Paused, read-only diagnostics for a declared module slot. Never publish
 * a candidate from the debug interface, even after a successful match. */
static int rso_sample(unsigned slot,char* output,unsigned size) {
#if defined(WIILLR_RSO_CATALOG)
    GcnNativeMachine* m=&runtime;
    if(slot>=RSO_COUNT || !m->function_entries)return 0;
    WiiRsoLive* state=m->rso+slot;
    const DrNativeRelCode* c=dr_native_rel_codes[slot];
    const u32 base=state->base ? state->base : state->repair;
    const u32 text=base ? base+rso_catalog[slot].text : 0;
    unsigned published=0,points=0;
    if(text)for(size_t j=0;j<c->entry_count;++j) {
        const DrNativeEntry* e=c->entries+j;
        const u32 pc=text+e->address-c->canonical;
        published+=m->function_entries[(pc-GC_RAM_BASE)/4]==e->run;
        if(e->continuations)for(size_t k=0;k<e->continuations->count;++k) {
            const u32 off=text+e->continuations->points[k]-c->canonical-GC_RAM_BASE;
            points+=(m->function_points[off>>7]>>(off>>2&31))&1u;
        }
    }
    int n=snprintf(output,size,"{\"ok\":true,\"base\":%u,\"text\":%u,\"links\":%u,"
        "\"matches\":%u,\"entries\":%u,\"points\":%u,\"samples\":[",base,text,state->links,
        (unsigned)(base && rso_matches(m,slot,base)),published,points);
    bool first=true;
    for(size_t j=0;state->samples && j<c->entry_count;++j) {
        const WiiRsoSample* s=state->samples+j;
        if(!s->calls && !s->checked)continue;
        if(n<0 || (size_t)n>=size)return 0;
        int written=snprintf(output+n,size-n,"%s[%u,%u,%u,%u,%u,%u]",first?"":",",
            c->entries[j].address-c->canonical,s->calls,s->returns,s->caller,s->services,s->checked);
        if(written<0)return 0;
        n+=written;
        first=false;
    }
    if(n<0 || (size_t)n+3>size)return 0;
    memcpy(output+n,"]}",3);
    return n+2;
#else
    (void)slot;(void)output;(void)size;
    return 0;
#endif
}
#endif

static void function_summary(void) {
    char buffer[1200];
    const int n=function_sample(buffer,sizeof buffer);
    if(n>0 && (unsigned)n<sizeof buffer)printf("{%s}\n",buffer);
    function_dispose();
}
