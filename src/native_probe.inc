/* SPDX-License-Identifier: GPL-3.0-or-later
 * Development only. The same page selector used for changed DOL bodies
 * sees both direct and indirect native entry without changing game code. */
#include "wiillr/probe.h"
static WiiEntryProbe* entry_probe;
/* The controller admits one batch at a time. A checked instruction may
 * restart the current fiber and discard the entire C stack, including
 * probe_calls. Keep only guest state here, never a host continuation. */
static struct {
    u32 pc,thread,sp;
    unsigned next;
    u32 gpr[32],lr,cr,ctr,xer,fpscr;
    DrNativeFloat fpr[32];
} probe_bank;

static bool probe_select(u32 pc) {
    GcnNativeMachine* m=&runtime;
    const DrNativeEntry* e=function_containing(dr_native_dol_entries,dr_native_dol_count,pc);
    const u32 offset=pc-GC_RAM_BASE;
    if(!e || pc!=e->address || offset>=GC_MAIN_RAM_SIZE || (offset&3u))return false;
    if(m->function_entries && !m->function_code_dirty) {
        if(!m->function_entries[offset>>2])return false;
        function_enter_page(m,pc);
        m->function_cpu.enter=function_enter;
    }
    return true;
}

static int rso_sample(unsigned,char*,unsigned);
void wii_native_probe_bind(WiiControl* control) {
    entry_probe=wii_control_probe(control,probe_select);
    if(entry_probe)entry_probe->module_sample=rso_sample;
}
static void probe_refresh(GcnNativeMachine* m) {
    if(!entry_probe || (!entry_probe->count && !entry_probe->busy))return;
    if(entry_probe->busy)function_enter_page(m,probe_bank.pc);
    for(unsigned i=0;i<entry_probe->count;i++)function_enter_page(m,entry_probe->points[i].pc);
    m->function_cpu.enter=function_enter;
}

static bool probe_owner(GcnNativeMachine* m,u32 thread) {
    return thread && !m->function_interrupt && function_context_address(m)==thread &&
           (!m->function_thread || m->function_thread->context==thread) &&
           function_current_thread(m,thread);
}

static bool probe_save(GcnNativeMachine* m,DrNativeCpu* n,u32 pc,u32 thread) {
    /* One guest ABI frame below the caller. The debugger may populate
     * [old_sp-0x100,old_sp-0x80) at the entry stop for pointer arguments. */
    const u32 sp=n->gpr[1]-0x140u;
    if((sp&7u) || !probe_owner(m,thread) ||
       !function_ram(m,sp-GC_RAM_BASE,0x140u))return false;
    probe_bank.pc=pc;probe_bank.thread=thread;probe_bank.sp=sp;probe_bank.next=0;
    memcpy(probe_bank.gpr,n->gpr,sizeof n->gpr);
    memcpy(probe_bank.gpr+14,n->nonvolatile_gpr,sizeof n->nonvolatile_gpr);
    memcpy(probe_bank.fpr,n->fpr,sizeof n->fpr);
    memcpy(probe_bank.fpr+14,n->nonvolatile_fpr,sizeof n->nonvolatile_fpr);
    probe_bank.lr=n->lr;probe_bank.cr=n->cr;probe_bank.ctr=n->ctr;
    probe_bank.xer=n->xer;probe_bank.fpscr=n->fpscr;
    entry_probe->busy=true;
    return true;
}

static bool probe_return(GcnNativeMachine* m,DrNativeCpu* n) {
    const u8* link=function_ram(m,probe_bank.sp-GC_RAM_BASE,4);
    if(n->resume || n->continue_pc || m->function_code_dirty ||
       n->lr!=probe_bank.pc || n->gpr[1]!=probe_bank.sp ||
       !probe_owner(m,probe_bank.thread) || !link ||
       dr_native_read_be(link,4)!=probe_bank.gpr[1])return false;
    entry_probe->result=n->gpr[3];
    /* Preserve work, service deadlines, memory and device effects. */
    memcpy(n->gpr,probe_bank.gpr,sizeof n->gpr);
    memcpy(n->nonvolatile_gpr,probe_bank.gpr+14,sizeof n->nonvolatile_gpr);
    memcpy(n->fpr,probe_bank.fpr,sizeof n->fpr);
    memcpy(n->nonvolatile_fpr,probe_bank.fpr+14,sizeof n->nonvolatile_fpr);
    n->lr=probe_bank.lr;n->cr=probe_bank.cr;n->ctr=probe_bank.ctr;
    n->xer=probe_bank.xer;n->fpscr=probe_bank.fpscr;
    return true;
}

static bool probe_calls(GcnNativeMachine* m,DrNativeCpu* n) {
    WiiEntryProbe* p=entry_probe;
    while(probe_bank.next<p->queued) {
        const WiiEntryCall* call=&p->calls[probe_bank.next];
        if(call->pc==probe_bank.pc || m->function_code_dirty || !probe_select(call->pc))return false;
        const DrNativeFunction target=m->function_entries[(call->pc-GC_RAM_BASE)>>2];
        u8 back[4];write_be32(back,probe_bank.gpr[1]);
        if(!target || !host_write_ram(m,probe_bank.sp-GC_RAM_BASE,back,sizeof back))return false;
        n->gpr[1]=probe_bank.sp;n->lr=probe_bank.pc;
        memcpy(n->gpr+3,call->args,sizeof call->args);
        /* Commit the cursor before the first instruction can restart. */
        ++probe_bank.next;
        target(n,m->function_memory.base);
        if(!probe_return(m,n))return false;
    }
    p->busy=false;p->returned=true;p->queued=0;
    return true;
}

static void probe_entry(GcnNativeMachine* m,DrNativeCpu* n,u32 pc) {
    WiiEntryProbe* p=entry_probe;
    if(!p || n->continue_pc || n->resume)return;
    /* A restarted callee returns through the dispatch loop. Consume this
     * synthetic entry before any new breakpoint, even if the original
     * stop removed the last point. A nested call on a deeper stack or
     * another thread with a different link is still a real guest entry. */
    if(p->busy && pc==probe_bank.pc &&
       (n->lr==pc || n->gpr[1]==probe_bank.sp ||
        (function_context_address(m)==probe_bank.thread && n->gpr[1]>probe_bank.sp))) {
        if(n->depth!=1 || !probe_return(m,n) || !probe_calls(m,n))goto invalid;
        return;
    }
    if(!p->count)return;
    bool found=false,stop=false;
    for(unsigned i=0;i<p->count;) {
        const WiiEntryPoint point=p->points[i];
        if(point.pc!=pc || (point.lr && point.lr!=n->lr)){++i;continue;}
        found=true;
        if(point.stop && !p->busy){stop=true;p->points[i]=p->points[--p->count];}
        else ++i;
    }
    if(!found)return;
    const u32 thread=dr_native_read_be(m->cpu->ram+0xe4,4);
    if(stop){m->observed=false;function_publish_state(n,pc);}
    if(!wii_control_hit(p,stop,pc,n->lr,thread,n->gpr)) {
        m->quit=true;
        function_fallback(n,pc,pc,DR_NATIVE_MISS_TARGET);
    }
    if(!stop)return;
    m->observed=false;
    n->direct_stores=!m->cpu->reserve_valid;
    if(m->function_code_dirty)function_fallback(n,pc,pc,DR_NATIVE_MISS_CODE);
    if(!p->queued || (probe_save(m,n,pc,thread) && probe_calls(m,n)))return;
invalid:
    fprintf(stderr,"wiillr: invalid scene call or unexpected guest return at %08x lr=%08x sp=%08x thread=%08x\n",
            pc,n->lr,n->gpr[1],function_context_address(m));
    p->busy=false;p->returned=false;p->queued=0;
    m->failed=true;m->cpu->halted=true;
    function_fallback(n,pc,pc,DR_NATIVE_MISS_TARGET);
}
