/* SPDX-License-Identifier: GPL-3.0-or-later */
/* RSO v1 and REL v3. The game links imports, allocates BSS and calls the relocated
 * prolog. No assumptions about the arena or the order of loaded objects. */
#include "gc_wii/execution/module.inc"

static bool rso_matches(GcnNativeMachine* m,size_t index,u32 base) {
    const WiiRso* r=rso_catalog+index;
    const DrNativeRelCode* c=dr_native_rel_codes[index];
    const u32 start=base-GC_RAM_BASE;
#ifdef WIILLR_REL_V3
    // OSLink rebases the section table and entry points. Its linked-list
    // neighbours, import tail and BSS location can change independently.
    if((start&3u) || start>=m->cpu->ram_size ||
       r->text+c->size>m->cpu->ram_size-start)return false;
    const u8* file=m->cpu->ram+start;
    const u32 address=base+r->text;
    if(dr_native_read_be(file,4)!=c->module_id ||
       dr_native_read_be(file+12,4)!=r->sections ||
       dr_native_read_be(file+16,4)!=base+76 ||
       dr_native_read_be(file+28,4)!=3 ||
       dr_native_read_be(file+32,4)!=r->bss_size ||
       dr_native_read_be(file+52,4)!=address+r->prolog ||
       dr_native_read_be(file+56,4)!=address+r->epilog ||
       dr_native_read_be(file+60,4)!=address+r->unresolved ||
       dr_native_read_be(file+84,4)!=(address|1u) ||
       dr_native_read_be(file+88,4)!=c->size)return false;
    // The emitter fixes opcode and register fields. function_publish_module
    // binds the remaining operands from the linked instructions, including
    // imports resolved against other RELs. Never assume a fixed load order.
    for(u32 off=0;off<c->size;off+=4) {
        const u32 word=dr_native_read_be(file+r->text+off,4);
        if((word^c->words[off/4]) & c->masks[off/4])return false;
    }
    return true;
#else
    if((start&3u) || start>=m->cpu->ram_size || r->text+c->size>m->cpu->ram_size-start ||
       r->count!=c->operand_count)return false;
    const u8* file=m->cpu->ram+start;
    const u32 address=base+r->text;
    /* Loaders can retain the internal relocations or discard them after
     * linking. In either case validate every resolved instruction below. */
    const u32 internal_size=dr_native_read_be(file+52,4);
    if(dr_native_read_be(file+8,4)!=r->sections || dr_native_read_be(file+12,4)!=base+0x58 ||
       dr_native_read_be(file+24,4)!=1 || dr_native_read_be(file+28,4)!=r->bss_size ||
       dr_native_read_be(file+32,4)!=(0x01010100u|r->bss) ||
       dr_native_read_be(file+36,4)!=address+r->prolog ||
       dr_native_read_be(file+40,4)!=address+r->epilog ||
       dr_native_read_be(file+44,4)!=address+r->unresolved ||
       (internal_size && internal_size!=r->internal_size))return false;
    u32 sections[7]={0};
    for(u32 j=1;j<=r->bss;++j) {
        sections[j]=dr_native_read_be(file+0x58+j*8,4);
        if(j!=r->bss && sections[j]!=base+r->offsets[j])return false;
    }
    if(dr_native_read_be(file+0x64,4)!=c->size ||
       dr_native_read_be(file+0x5c+8*r->bss,4)!=r->bss_size ||
       !function_ram(m,sections[r->bss]-GC_RAM_BASE,r->bss_size))return false;
    /* Check every linked word, including all relocated bits. The masks
     * alone would accept a different callee or a patched data address. */
    size_t next=0;
    for(u32 offset=0;offset<c->size;offset+=4) {
        const u32 mask=c->masks[offset/4];
        u32 expected=c->words[offset/4]&mask;
        if(mask!=UINT32_MAX) {
            if(next>=r->count || offset!=c->operand_offsets[next])return false;
            const WiiRsoFixup* fix=r->fixups+next++;
            const u32 value=sections[fix->section]+fix->addend;
            if(fix->kind==10) {
                const u32 delta=value-(address+offset);
                if((delta&3) || delta+0x02000000u>=0x04000000u)return false;
                expected|=delta&~mask;
            } else if(fix->kind==6)expected|=(value+0x8000u)>>16;
            else if(fix->kind==4)expected|=value&0xffffu;
            else return false;
        }
        if(dr_native_read_be(file+r->text+offset,4)!=expected)return false;
    }
    return next==r->count;
#endif
}

static bool rso_overlap(size_t i,u32 base,u32 address,u32 size) {
    return base && (u64)address+size>base && address<base+rso_catalog[i].text+dr_native_rel_codes[i]->size;
}

#ifndef WIILLR_REL_V3
static void rso_watch_exit(GcnNativeMachine* m,size_t i) {
    const WiiRso* r=rso_catalog+i;
    function_enter_page(m,m->rso[i].base+r->text+r->epilog);
    m->function_cpu.enter=function_enter;
}

#endif

static bool rso_publish(GcnNativeMachine* m,size_t i,u32 base) {
    const WiiRso* r=rso_catalog+i;
    const DrNativeRelCode* code=dr_native_rel_codes[i];
    const u32 address=base+r->text;
    if(!rso_matches(m,i,base) || !function_module_available(m,code,address))return false;
    for(size_t j=0;j<dr_native_dol_code_count;++j) {
        const DrNativeCodeSection* s=dr_native_dol_code+j;
        if(rso_overlap(i,base,s->address,s->size))return false;
    }
    for(size_t j=0;j<dr_native_rel_code_count;++j)
        if(rso_overlap(j,m->rso[j].base,base,r->text+code->size))return false;
    gcn_native_code_watch(base,r->text+code->size);
    function_publish_module(m,code,address,true);
    m->rso[i].base=base;
    m->rso[i].repair=0;
#ifndef WIILLR_REL_V3
    rso_watch_exit(m,i);
#endif
#if WIILLR_DEVELOPMENT
    ++m->rso[i].links;
    if(m->rso[i].links<=4)fprintf(stderr,"rso-link %u %08x %08x lr=%08x entries=%zu\n",
        code->module_id,base,address,m->function_cpu.lr,code->entry_count);
#endif
    return true;
}

/* A miss can be a new module only at its verified prolog. A modified
 * live object may be repaired at the same mapping, never after unlink. */
static DrNativeFunction rso_start(GcnNativeMachine* m,u32 pc) {
    if(m->function_code_dirty || (pc&3) || pc-GC_RAM_BASE>=m->cpu->ram_size)return NULL;
    /* The continuation map is published and withdrawn with its owning code.
     * A new module cannot overlap it. Avoid reading unrelated RAM as headers
     * on every return into a live body. */
    const u32 offset=pc-GC_RAM_BASE;
    if(m->function_points && (m->function_points[offset>>7]&(1u<<((offset>>2)&31u))))return NULL;
    for(size_t i=0;i<dr_native_rel_code_count;++i) {
        const WiiRso* r=rso_catalog+i;
        if(m->rso[i].repair && pc==m->rso[i].repair+r->text+r->epilog)
            m->rso[i].repair=0;
        if(!m->rso[i].base && rso_publish(m,i,pc-r->text-r->prolog))
            return m->function_entries[(pc-GC_RAM_BASE)/4];
    }
    return NULL;
}

static void rso_withdraw(GcnNativeMachine* m,size_t i,bool repair) {
    const DrNativeRelCode* code=dr_native_rel_codes[i];
    const u32 base=m->rso[i].base;
    function_publish_module(m,code,base+rso_catalog[i].text,false);
    m->rso[i].base=0;
    m->rso[i].repair=repair ? base : 0;
#if WIILLR_DEVELOPMENT
    if(m->rso[i].links<=4)fprintf(stderr,"rso-withdraw %u %08x repair=%u\n",code->module_id,base,repair);
#endif
}

#ifdef WIILLR_REL_V3
/* The shared emitter reports successful SDK returns. Direct stores by
 * OSUnlink can bypass page invalidation, and the arena may still contain
 * the old bytes long after the allocation ceased to be executable. */
static void rel_transition(DrNativeCpu* native,u32 pc,u32 header,bool loading) {
    GcnNativeMachine* m=native->host;
    const u8* file=function_ram(m,header-GC_RAM_BASE,4);
    const u32 id=file ? dr_native_read_be(file,4) : 0;
    bool found=false;
    for(size_t i=0;i<dr_native_rel_code_count;++i) {
        if(dr_native_rel_codes[i]->module_id!=id)continue;
        WiiRsoLive* live=m->rso+i;
        if(loading)found=rso_publish(m,i,header);
        else if((!live->base || live->base==header) && (!live->repair || live->repair==header)) {
            if(live->base)rso_withdraw(m,i,false);
            live->repair=0;
            found=true;
        }
        break;
    }
    if(!found) {
        fprintf(stderr,"REL %s rejected id=%u header=%08x at %08x\n",
                loading ? "link" : "unlink",id,header,pc);
        return;
    }
    /* A late import may change an already linked module's operands.
     * Publish from the live section, including unresolved-handler routes. */
    for(size_t i=0;i<dr_native_rel_code_count;++i) {
        const u32 base=m->rso[i].base;
        if(!base || base==header)continue;
        const DrNativeRelCode* code=dr_native_rel_codes[i];
        const u8* text=m->cpu->ram+(base-GC_RAM_BASE)+rso_catalog[i].text;
        for(size_t j=0;j<code->operand_count;++j)
            code->operands[j]=dr_native_read_be(text+code->operand_offsets[j],4);
    }
}
#endif

/* Invalidate the whole native stack even if the write occurred while
 * another fiber owned the processor. Never move bias under a live frame. */
typedef enum { RSO_PROBE, RSO_WRITE, RSO_INVALIDATE } RsoChange;
static bool rso_written(GcnNativeMachine* m,u32 offset,u32 size,RsoChange change) {
    const u32 address=GC_RAM_BASE+offset;
    bool changed=false;
    for(size_t i=0;i<dr_native_rel_code_count;++i) {
        WiiRsoLive* live=m->rso+i;
        const u32 base=live->base ? live->base : live->repair;
        if(!rso_overlap(i,base,address,size))continue;
#ifdef WIILLR_REL_V3
        // Inserting a sibling changes only OSModuleInfo.next/prev. The
        // linked text stays live through its native epilog. OSUnlink
        // withdraws it when it rewrites the section table.
        if(address>=base+4 && (u64)address+size<=base+12)continue;
#endif
        if(change==RSO_PROBE)return true;
        const u32 text=base+rso_catalog[i].text;
        bool code_only=address>=text;
#ifdef WIILLR_REL_V3
        // OSLink flushes a sibling's executable section after resolving a
        // late import. icbi rounds the first address down to a 32-byte
        // line, which may also cover the end of the section table.
        // Still withdraw all entries. Permit rso_publish to revalidate
        // the same mapping, as for any other text invalidation. An actual
        // header write or unlink still cancels the repair.
        if(change==RSO_INVALIDATE && size==32 && address==(text&~31u))
            code_only=true;
#endif
        if(live->base)rso_withdraw(m,i,code_only);
        else if(!code_only)live->repair=0;
        changed=true;
    }
    return changed;
}

static void rso_refresh(GcnNativeMachine* m) {
    for(size_t i=0;i<dr_native_rel_code_count;++i) {
#ifndef WIILLR_REL_V3
        if(m->rso[i].base)rso_watch_exit(m,i);
#endif
        if(m->rso[i].repair)rso_publish(m,i,m->rso[i].repair);
    }
}

#ifndef WIILLR_REL_V3
static void rso_check_exit(GcnNativeMachine* m,DrNativeCpu* native,u32 pc) {
    for(size_t i=0;i<dr_native_rel_code_count;++i) {
        const WiiRso* r=rso_catalog+i;
        if(m->rso[i].base && pc==m->rso[i].base+r->text+r->epilog) {
            /* Execute the real epilog via the checked owner. Drop any
             * suspended returns before the guest frees this allocation. */
            rso_withdraw(m,i,false);
            m->function_code_dirty=true;
            ++m->withdrawals;
            function_fallback(native,pc,pc,DR_NATIVE_MISS_CODE);
        }
    }
}

#endif

#if WIILLR_DEVELOPMENT
/* Read-only wrapper observations. No replacement call, guest instruction,
 * or counter reset during a sample. Match a return only on its own stack. */
static void rso_observe(DrNativeCpu* native,u32 event) {
    GcnNativeMachine* m=native->host;
    const u32 pc=event&~1u;
    if(native->depth>=192)return;
    WiiRsoTrace* trace=m->rso_trace+native->depth;
    if(event&1) {
        if(trace->pc==pc && trace->lr==native->lr && trace->sp==native->gpr[1] &&
           trace->thread==m->function_thread && trace->irq==m->function_interrupt) {
            ++trace->sample->returns;
            if(m->function_services!=trace->service)++trace->sample->services;
        }
        trace->pc=0;
        return;
    }
    trace->pc=0;
    for(size_t i=0;i<dr_native_rel_code_count;++i) {
        const DrNativeRelCode* code=dr_native_rel_codes[i];
        const u32 offset=pc-m->rso[i].base-rso_catalog[i].text;
        if(!m->rso[i].base || offset>=code->size || !m->rso[i].samples)continue;
        const DrNativeEntry* e=function_containing(code->entries,code->entry_count,code->canonical+offset);
        if(!e || e->address!=code->canonical+offset)return;
        WiiRsoSample* s=m->rso[i].samples+(e-code->entries);
        ++s->calls;
        s->caller=native->lr;
        *trace=(WiiRsoTrace){pc,native->lr,native->gpr[1],m->function_thread,m->function_interrupt,
                              m->function_services,s};
        return;
    }
}

static void rso_checked(GcnNativeMachine* m,u32 pc) {
    for(size_t i=0;i<dr_native_rel_code_count;++i) {
        const DrNativeRelCode* c=dr_native_rel_codes[i];
        const u32 offset=pc-m->rso[i].base-rso_catalog[i].text;
        if(!m->rso[i].base || offset>=c->size || !m->rso[i].samples)continue;
        const DrNativeEntry* e=function_containing(c->entries,c->entry_count,c->canonical+offset);
        if(e)++m->rso[i].samples[e-c->entries].checked;
    }
}
#endif
