/* SPDX-License-Identifier: GPL-3.0-or-later
 * Timed frame-slot wait, following gcnllr's frame_wait_impl. A loaded
 * title declares the call and the bodies that make this a yield-only
 * loop. VI, GPU and the guest itself remain the owners of the slot. */
static const struct {
    u32 yield_pc,return_pc,pending,aborted,scheduler,callback,idle_callback,sda;
} frame_wait={WIILLR_FRAME_WAIT_DATA};

static bool frame_wait_bound(GcnNativeMachine* m) {
    static const struct {u32 pc;u64 digest;} pins[]={WIILLR_FRAME_WAIT_CODE};
    bool caller=false,yield=false;
    for(size_t i=0;i<sizeof pins/sizeof *pins;i++) {
        const u32 pc=pins[i].pc,offset=pc-GC_RAM_BASE;
        const DrNativeEntry* e=function_containing(dr_native_dol_entries,dr_native_dol_count,pc);
        if(!e || offset>=m->cpu->ram_size || (offset&3u) || e->address!=pc ||
           e->digest!=pins[i].digest || m->function_entries[offset>>2]!=e->run)return false;
        if(pc==frame_wait.yield_pc)yield=true;
        if(frame_wait.return_pc-4u-pc<e->size)caller=true;
    }
    return caller && yield;
}

/* Polling must never cause a readback. The current OSThread can live in
 * either Wii bank. Decline any cross-page or non-resident observation. */
static const u8* frame_wait_span(GcnNativeMachine* m,u32 addr,u32 length) {
    const u8* p=dr_native_direct_span(&m->function_cpu,addr,length,false);
    return p && function_poll_readable(m,addr) ? p : NULL;
}

static bool frame_wait_eligible(DrNativeCpu* n) {
    GcnNativeMachine* m=n->host;
    const CPUState* cpu=m->cpu;
    if(!m->frame_bound || n->lr!=frame_wait.return_pc || n->resume || n->continue_pc ||
       !m->machine->idle_memory_serial || m->function_code_dirty || m->function_interrupt ||
       !(cpu->msr&PPC_MSR_EE) || !(cpu->msr&PPC_MSR_RI) || cpu->reserve_valid ||
       cpu->exception || cpu->halted || !gcn_native_irq_quiet(&m->irqs,cpu))return false;
    /* This loop keeps the abort and pending pointers in r24/r25 and
     * the starting timebase in r27:r26 across the SDK call. */
    if(n->gpr[13]!=frame_wait.sda || n->nonvolatile_gpr[10]!=frame_wait.aborted ||
       n->nonvolatile_gpr[11]!=frame_wait.pending)return false;
    const u8* low=frame_wait_span(m,GC_RAM_BASE+0xd4,20);
    if(!low)return false;
    const u32 thread=dr_native_read_be(low+16,4);
    if(!function_valid_context(m,thread) || dr_native_read_be(low,4)!=thread)return false;
    const u8* state=frame_wait_span(m,thread+0x2c8,12);
    const u8* run=frame_wait_span(m,frame_wait.scheduler,12);
    if(!state || dr_native_read_be(state,2)!=2 || dr_native_read_be(state+4,4) ||
       !run || dr_native_read_be(run,4) || dr_native_read_be(run+4,4))return false;
    /* SelectThread appends the current thread to its own FIFO. An equal
     * or higher priority peer can run ahead of it. A lower one cannot. */
    const u32 priority=dr_native_read_be(state+8,4);
    if(priority>=32 || (dr_native_read_be(run+8,4)>>(31u-priority)))return false;
    const u8* callback=frame_wait_span(m,frame_wait.callback,4);
    const u8* pending=frame_wait_span(m,frame_wait.pending,4);
    const u8* stop=frame_wait_span(m,frame_wait.aborted,1);
    return callback && dr_native_read_be(callback,4)==frame_wait.idle_callback &&
           pending && (int32_t)dr_native_read_be(pending,4)>0 && stop && !*stop;
}

/* Called inside the generated yield prologue's ordinary service point.
 * The caller has already committed current work. Advance elapsed device
 * time only, never retired instructions. Each service re-enters the normal
 * scheduler and can run handlers, switch fibers, pause or leave entirely.
 * Returning executes the real SDK yield and the guest's timeout test. */
static void frame_wait_service(DrNativeCpu* n,u32 pc) {
    GcnNativeMachine* m=n->host;
    CPUState* cpu=m->cpu;
    while(frame_wait_eligible(n)) {
        const u8* bus=frame_wait_span(m,GC_RAM_BASE+0xf8,4);
        if(!bus || cpu->cycles<m->machine->last_cycles || n->work>=n->deadline)return;
        const GcWiiPpcClockStep now=gc_wii_ppc_clock_step(cpu->timebase,0,m->machine->tb_phase,
                                                       cpu->cycles-m->machine->last_cycles);
        const u64 started=((u64)n->nonvolatile_gpr[13]<<32)|n->nonvolatile_gpr[12];
        const u64 elapsed=now.timebase-started;
        /* Stop at 250ms. The original guest computes whole milliseconds
         * and performs any abort or GPU recovery on its own. */
        const u64 limit=(u64)(dr_native_read_be(bus,4)/4000u)*250u;
        if(elapsed>=limit)return;
        u64 delta=machine_device_deadline(m);
        const u64 remaining=(limit-elapsed)*12u-now.phase;
        if(delta>remaining)delta=remaining;
        if(delta>n->deadline-n->work)delta=n->deadline-n->work;
        if(!delta || delta>UINT64_MAX-cpu->cycles)return;
        cpu->cycles+=delta;
        m->elapsed+=delta;
        m->function_idle.skipped+=delta;
        m->function_idle.frame_skipped+=delta;
        ppc_idle_note_cycles(delta);
        function_service(n,pc);
    }
}
