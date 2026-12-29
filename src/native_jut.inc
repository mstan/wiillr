/* SPDX-License-Identifier: GPL-3.0-or-later
 * JUTTexture allocates a ResTIMG and its data in one block. A PAGE_NOACCESS
 * image must not share its first page with the header read by JUT or share
 * its last page with the next object. Preserve the original allocator,
 * returned pointer, texture dimensions, deletion and cache operations. */
#include "wiillr/gx_output.h"
static const struct {
    u32 constructor,allocation_return,store_image,store_return;
    u32 exp_alloc,exp_return,exp_vtable,solid_alloc,solid_return,solid_vtable;
    struct {u32 pc;u64 digest;} code[12];
    u32 sizes[16];
    /* A direct constructor publishes a pair of (header, pixels) pointers
     * instead of calling storeTIMG. Observe it at the next bound call. */
    u32 published_pair;
    struct {u32 alloc,link,caller,bytes;} raw_tail;
    struct {u32 owner;u64 owner_hash;u32 callee;u64 callee_hash;u32 link,reg;} frustum;
} jut={
#include WIILLR_JUT_PROFILE
};

extern float wii_gx_visible_width(const WiiGx*);
static bool jut_view_matches(GcnNativeMachine* m,u32 pc,u64 hash) {
    const DrNativeEntry* e=function_containing(dr_native_dol_entries,dr_native_dol_count,pc);
    return e && e->address==pc && e->digest==hash && pc-GC_RAM_BASE<m->cpu->ram_size &&
           m->function_entries[(pc-GC_RAM_BASE)>>2]==e->run;
}
static bool jut_verified(GcnNativeMachine* m) {
    if(!m->machine || !m->machine->gx_user ||
       wii_gx_output_allocation_alignment(m->machine->gx_user)<=32)return false;
    for(size_t i=0;i<sizeof jut.code/sizeof jut.code[0] && jut.code[i].pc;i++) {
        const u32 pc=jut.code[i].pc,offset=pc-GC_RAM_BASE;
        const DrNativeEntry* e=function_containing(dr_native_dol_entries,dr_native_dol_count,pc);
        if(!e || pc!=e->address || offset>=m->cpu->ram_size || (offset&3) ||
           e->digest!=jut.code[i].digest || m->function_entries[offset>>2]!=e->run)return false;
    }
    return true;
}

static void jut_entry(GcnNativeMachine* m,DrNativeCpu* n,u32 pc) {
    /* The two locked allocation helpers both see a 32-byte wrapper
     * frame. Its saved link identifies the constructor across dispatch. */
    const u32 sp=n->gpr[1];
    if(jut.raw_tail.alloc && pc==jut.raw_tail.alloc) {
        /* The locked reverse allocator already negated the alignment.
         * Its first fit rounds the start down, retaining the gap above
         * the image. Only change a request with space for both ends. */
        const u32 heap=n->gpr[3],bytes=n->gpr[4];
        if(n->lr!=jut.raw_tail.link || bytes!=jut.raw_tail.bytes || n->gpr[5]!=32)return;
        const u8* frame=function_ram(m,sp-GC_RAM_BASE,40);
        const u8* object=function_ram(m,heap-GC_RAM_BASE,128);
        if(!frame || dr_native_read_be(frame,4)!=sp+32 ||
           dr_native_read_be(frame+36,4)!=jut.raw_tail.caller ||
           !object || dr_native_read_be(object,4)!=jut.exp_vtable)return;
        const u32 page=wii_gx_output_allocation_alignment(m->machine->gx_user);
        if(page<=32 || (page&(page-1)) || bytes>UINT32_MAX-(page-1))return;
        const u32 padded=(bytes+page-1)&~(page-1);
        u32 block=dr_native_read_be(object+0x7c,4);
        for(unsigned i=0;block && i<1024;i++) {
            const u8* entry=function_ram(m,block-GC_RAM_BASE,16);
            if(!entry)return;
            const u32 capacity=dr_native_read_be(entry+4,4);
            if(capacity>=padded && function_ram(m,block+16-GC_RAM_BASE,capacity) &&
               ((block+16+capacity-padded)&~(page-1))>=block+16) {
                n->gpr[4]=padded;
                n->gpr[5]=page;
                return;
            }
            block=dr_native_read_be(entry+8,4);
        }
        return;
    }
    if(pc==jut.constructor) {m->jut.header=0;return;}
    if(pc==jut.store_image) {
        if(n->lr!=jut.store_return || !m->jut.header || sp!=m->jut.caller_sp)return;
        const u32 header=m->jut.header;
        m->jut.header=0;
        if(header&(m->jut.page-1))return;
        if(jut.published_pair) {
            const u8* pair=function_ram(m,jut.published_pair-GC_RAM_BASE,8);
            if(!pair || dr_native_read_be(pair,4)!=header ||
               dr_native_read_be(pair+4,4)!=header+32)return;
        } else if(n->gpr[4]!=header || n->gpr[5] || n->nonvolatile_gpr[17]!=m->jut.bytes)return;
        const u32 offset=header-GC_RAM_BASE;
        const u8* image=function_ram(m,offset,m->jut.capacity);
        if(!image || dr_native_read_be(image+28,4)!=32)return;
        /* Recheck the real allocation. Never depend solely on a prediction
         * of the guest's free-list selection or its thread interleaving. */
        if(m->jut.solid) {
            const u8* heap=function_ram(m,m->jut.heap-GC_RAM_BASE,0x78);
            if(!heap || dr_native_read_be(heap+0x70,4)!=header+m->jut.capacity ||
               dr_native_read_be(heap+0x74,4)<header+m->jut.capacity)return;
        } else {
            const u8* block=function_ram(m,offset-16,16);
            if(!block || dr_native_read_be(block,2)!=0x484d ||
               dr_native_read_be(block+4,4)<m->jut.capacity)return;
        }
        /* JUT stores the relative payload offset in its own header.
         * Unchanged offset remains valid if a context switch, unsupported
         * allocation, or a changed binding invalidated the placement. */
        const u32 page=m->jut.page;
        const u8 be[4]={(u8)(page>>24),(u8)(page>>16),(u8)(page>>8),(u8)page};
        if(jut.published_pair) {
            /* Validate both writes before exposing either. The header
             * remains the heap handle and all consumers see the same data. */
            const u32 dest=jut.published_pair+4-GC_RAM_BASE;
            if(!image_writing(m,dest,4) || !dma_memory_written(m,dest,4) ||
               !host_write_ram(m,offset+28,be,sizeof be))return;
            const u32 address=header+page;
            const u8 ptr[4]={(u8)(address>>24),(u8)(address>>16),(u8)(address>>8),(u8)address};
            memcpy(function_ram(m,dest,4),ptr,4);
        } else if(!host_write_ram(m,offset+28,be,sizeof be))return;
#if WIILLR_DEVELOPMENT
        if(m->jut.reported++<16)
            fprintf(stderr,"[jut-placement] heap=%08x solid=%u header=%08x payload=%08x bytes=%u end=%08x\n",
                    m->jut.heap,(unsigned)m->jut.solid,header,header+page,m->jut.bytes,header+m->jut.capacity);
#endif
        return;
    }
    const bool solid=pc==jut.solid_alloc;
    if((!solid && pc!=jut.exp_alloc) || n->gpr[5]!=32 ||
       n->lr!=(solid?jut.solid_return:jut.exp_return))return;
    const u32 bytes=n->gpr[4]-32;
    bool match=false;
    for(size_t i=0;i<sizeof jut.sizes/sizeof jut.sizes[0] && jut.sizes[i];i++)
        if(bytes==jut.sizes[i]) {match=true;break;}
    if(!match || (sp&7))return;
    const u8* frame=function_ram(m,sp-GC_RAM_BASE,40);
    if(!frame || dr_native_read_be(frame,4)!=sp+32 ||
       dr_native_read_be(frame+36,4)!=jut.allocation_return)return;
    const u32 heap=n->gpr[3];
    const u8* object=function_ram(m,heap-GC_RAM_BASE,4);
    if(!object || dr_native_read_be(object,4)!=(solid?jut.solid_vtable:jut.exp_vtable))return;
    m->jut.header=wii_gx_output_jkr_request(m->machine->gx_user,heap,solid,&n->gpr[4],&n->gpr[5]);
    m->jut.caller_sp=sp+32;
    m->jut.bytes=bytes;
    m->jut.page=n->gpr[5];
    m->jut.heap=heap;
    m->jut.solid=solid;
    m->jut.capacity=n->gpr[4];
}
