/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Bind the shared content-verified module to this consumer's original boot. */
#include "wiillr/native.h"
#include "wiillr/machine.h"
#include "cpu/overlay_module.h"
#include "cpu/overlay_binding.h"
#include "cpu/native_code.h"
#include "cpu/native_candidate.h"
#include "debug/cost_ring.h"
#include <stdio.h>
#include <string.h>
#if WIILLR_NATIVE_CHAIN
#include "cpu/native_chain.h"
#endif
#ifndef WIILLR_NATIVE_EXTERNAL_TABLES
#include "overlay_module_tables.inc"
#endif
static u32 resident[GCN_OVERLAY_PAGE_COUNT];
static u32 page_index[GCN_OVERLAY_INDEX_SLOTS];
static GcnOverlayModule module={s_overlay_pages,s_overlay_variants,resident,
    GCN_OVERLAY_PAGE_COUNT,GCN_OVERLAY_VARIANT_COUNT};
/* One resolved execution binding per original namespace, including negative
 * identities. The existing invalidation observer retires all three aliases. */
static GcnOverlayFn bound[GCN_OVERLAY_INDEX_SLOTS];
static u8 bound_known[GCN_OVERLAY_INDEX_SLOTS];
enum {HOOK_OWNER=16}; /* Low four bits belong to the product policy. */
static u8 hook_pages[GC_MAIN_RAM_SIZE/4096u];
static bool bindings_ready;
#if WIILLR_PAGE_COST
static unsigned sample_depth;
#endif
#if WIILLR_NATIVE_CHAIN
static DrNativeChain chain;
static unsigned call_depth;
static u32 chain_stop;
static u64 chained_dispatches,last_chained;
static u64 root_chain_before;
#if GCN_COST_RING_ENABLED
static bool chain_boundary(const CPUState* cpu,void* user) {
    (void)user;
#if WIILLR_PAGE_COST
    if(gcn_cost_sampling)wii_native_page_boundary(cpu,true);
#endif
    const u8* thread=cpu->ram+0xe4;
    gcn_cost_thread_boundary(cpu->cycles,((u32)thread[0]<<24)|((u32)thread[1]<<16)|
        ((u32)thread[2]<<8)|thread[3]);
    return true;
}
#endif
#endif
static int binding_slot(u32 address,u32* page) {
    const u32 physical=address&0x1fffffffu;
    if(physical>=GC_MAIN_RAM_SIZE)return -1;
    u32 bank;
    switch(address>>29u){case 0:bank=0;break;case 4:bank=1;break;case 6:bank=2;break;default:return -1;}
    *page=physical>>12u;
    return (int)(bank*(GC_MAIN_RAM_SIZE/4096u)+*page);
}
#ifdef WIILLR_NATIVE_POLICY
#include WIILLR_NATIVE_POLICY
#else
static void product_hook_pages(void){}
static bool dispatch_hooks(CPUState* cpu,u32 address,u8 hooks){(void)cpu;(void)address;(void)hooks;return false;}
static void product_invalidate(u32 address,u32 size){(void)address;(void)size;}
#endif
static void install_hook_pages(void) {
    memset(hook_pages,0,sizeof hook_pages);
    product_hook_pages();
#if WIILLR_NATIVE_CHAIN
    /* Reuse the actual build's transformed-page list. Every injected owner
     * and its continuations retain the ordinary native dispatch boundary. */
    const u32 owners[]={WIILLR_NATIVE_OWNED_PAGES};
    for(u32 i=0;i<sizeof owners/sizeof *owners;++i) {
        const u32 physical=owners[i]&0x1fffffffu;
        if(physical<GC_MAIN_RAM_SIZE)hook_pages[physical>>12u]|=HOOK_OWNER;
    }
#endif
}
#if WIILLR_FUNCTIONS
#include "native_execution.inc"
#endif
const GcnOverlayModule* wii_native_module(void){return &module;}
bool gcn_overlay_call(CPUState* cpu,u32 address){
#if GCN_COST_RING_ENABLED
    gcn_cost_renderer_scope_invalidate(GCN_COST_RENDERER_GUEST);
#endif
    if(!cpu || !cpu->ram)return false;
    u32 page;
    const int slot=binding_slot(address,&page);
    if(!bindings_ready || slot<0) {
        if(dispatch_hooks(cpu,address,0xff))return true;
        return gcn_overlay_module_call(&module,cpu,address);
    }
    if(hook_pages[page] && dispatch_hooks(cpu,address,hook_pages[page]))return true;
    if(!bound_known[slot]) {
        bound[slot]=gcn_overlay_module_bind(&module,cpu,address);
        bound_known[slot]=1;
    }
    return gcn_overlay_binding_call(&module,cpu,bound[slot]);
}
void gcn_overlay_icbi(u32 address,u32 size){
    const u32 physical=address&0x1fffffffu;
    u32 page;
    if(size && binding_slot(address,&page)>=0) {
        const u64 end=(u64)physical+size;
        const u32 last=end>=GC_MAIN_RAM_SIZE?GC_MAIN_RAM_SIZE/4096u-1u:(u32)(end-1u)>>12u;
        for(;page<=last;++page)for(u32 bank=0;bank<3;++bank) {
            const u32 slot=bank*(GC_MAIN_RAM_SIZE/4096u)+page;
            bound_known[slot]=0;bound[slot]=NULL;
        }
    }
#if WIILLR_FUNCTIONS
    function_invalidate(address,size);
#endif
    product_invalidate(address,size);
    gcn_overlay_module_invalidate(&module,address,size);
}
void wii_native_set_stop_pc(u32 address) {
#if WIILLR_NATIVE_CHAIN
    chain_stop=address;chain.stop_pc=address;
#else
    (void)address;
#endif
}
u64 wii_native_chained_dispatches(void) {
#if WIILLR_NATIVE_CHAIN
    return last_chained;
#else
    return 0;
#endif
}
bool wii_native_call(CPUState* cpu,u32 address){
    if(!cpu)return false;
    WiiMachine* machine=cpu->external_user_data;
    const bool was_interpreted=machine && machine->executing_interpreted;
    if(machine)machine->executing_interpreted=false;
#if WIILLR_PAGE_COST
    const bool sample=sample_depth++==0 && gcn_cost_sampling && !was_interpreted;
    if(sample)wii_native_page_boundary(cpu,true);
#endif
#if WIILLR_NATIVE_CHAIN
    const bool root=call_depth++==0,previous=chain.admitted;
    const u64 before=chained_dispatches;
    u32 page=0;const int slot=binding_slot(address,&page);
    /* Only the root driver admits a pure page. Reentrant native/HLE calls
     * retain their own stop/return contract, even inside an admitted root. */
    if(root) {chain.cpu=cpu;chain.halted=cpu?&cpu->halted:NULL;last_chained=0;root_chain_before=before;}
    chain.admitted=root && cpu && bindings_ready && slot>=0 && !hook_pages[page];
    const bool result=gcn_overlay_call(cpu,address);
    chain.admitted=previous;--call_depth;
    if(root) {last_chained=chained_dispatches-before;module.dispatches+=last_chained;}
#else
    const bool result=gcn_overlay_call(cpu,address);
#endif
#if WIILLR_PAGE_COST
    --sample_depth;
    if(sample)wii_native_page_boundary(cpu,false);
#endif
    if(machine)machine->executing_interpreted=was_interpreted;
    return result;
}
void wii_native_fault_unwind(void) {
#if WIILLR_PAGE_COST
    sample_depth=0;
    wii_native_page_boundary(NULL,false);
#endif
    ++module.dispatches; /* The root invocation executed, including its fault. */
#if WIILLR_NATIVE_CHAIN
    chained_dispatches+=chain.depth; /* Entered pages whose return was unwound. */
    last_chained=chained_dispatches-root_chain_before;module.dispatches+=last_chained;
    chain.depth=0;chain.admitted=false;call_depth=0;
#endif
}
static int candidate(CPUState* cpu,u32 address){return wii_native_call(cpu,address);}
void wii_native_install(void){
#if WIILLR_NATIVE_CHAIN
    if(call_depth || !dr_native_chain_bind(NULL))return; /* Installation is quiescent only. */
#endif
#if WIILLR_FUNCTIONS
    function_dispose();
#endif
    bindings_ready=false;
    memset(bound,0,sizeof bound);memset(bound_known,0,sizeof bound_known);
    install_hook_pages();
    for(u32 i=0;i<GCN_OVERLAY_PAGE_COUNT;i++)resident[i]=GCN_OVERLAY_UNKNOWN;
    const bool full_pages=gcn_overlay_module_index(&module,page_index,GCN_OVERLAY_INDEX_SLOTS);
    /* Reuse the shared store/DMA invalidation observer. Direct calls retain
     * the live physical/cached/uncached PC when selecting the compiled body. */
    /* AOT and HLE identity checks watch their code ranges. Ordinary data keeps
     * the existing first-write/CRC fence without repeated code invalidation. */
    gcn_native_code_set_candidate_scoped(0,GCN_NATIVE_RAM_LIMIT,candidate,gcn_overlay_icbi);
    /* Partial, unaligned or duplicate ranges retain the original search path;
     * one page-wide execution decision cannot represent those catalogs. */
    bindings_ready=full_pages;
#if WIILLR_NATIVE_CHAIN
    call_depth=0;last_chained=0;
    chain=(DrNativeChain){.entries=bound,.entry_count=GCN_OVERLAY_INDEX_SLOTS,
        .excluded_pages=hook_pages,.stop_pc=chain_stop,.dispatches=&chained_dispatches,
#if GCN_COST_RING_ENABLED
        .before=chain_boundary,
#endif
    };
    if(!dr_native_chain_bind(&chain))bindings_ready=false;
#endif
}
void wii_native_summary(void){
#if WIILLR_FUNCTIONS
    function_summary();
#endif
    u32 observed=0;
    for(u32 page=0;page<GCN_NATIVE_RAM_LIMIT/4096u;++page)
        if(gcn_native_store_pages[page]&GCN_NATIVE_STORE_OBSERVED)++observed;
    printf("{\"PPC_provider\":\"static-content-verified\",\"catalog_sha256\":\"%s\","
           "\"native_dispatches\":%llu,\"content_hashes\":%llu,\"invalidations\":%llu,\"store_observed_pages\":%u}\n",
        WIILLR_PPC_CATALOG_SHA,(unsigned long long)module.dispatches,
        (unsigned long long)module.hashes,(unsigned long long)module.invalidations,observed);
#if WIILLR_NATIVE_CHAIN
    printf("{\"native_chaining\":1,\"chained_dispatches\":%llu,\"depth_limit\":%u}\n",
        (unsigned long long)chained_dispatches,DR_NATIVE_CHAIN_MAX_DEPTH);
#else
    printf("{\"native_chaining\":0,\"chained_dispatches\":0}\n");
#endif
}

#ifdef RECOMP_LAUNCHER
#include "state.h"
#include "cpu/native_boundary.h"
size_t wii_state_module_count(void) {
#if WIILLR_FUNCTIONS && defined(WIILLR_RSO_CATALOG)
    return RSO_COUNT;
#else
    return 0;
#endif
}

bool wii_state_code(CPUState* cpu,bool* decrementer,u32* bases,bool load) {
    if(!load) {
        *decrementer=*ppc_native_decrementer_pending();
#if WIILLR_FUNCTIONS && defined(WIILLR_RSO_CATALOG)
        for(unsigned i=0;i<RSO_COUNT;++i) {
            bases[i]=runtime.rso[i].base;
#ifdef WIILLR_REL_V3
            // A state can also be requested after checked SDK execution.
            // The unlinked section table is file-relative again.
            if(bases[i] && dr_native_read_be(cpu->ram+(bases[i]-GC_RAM_BASE)+16,4)==76)
                bases[i]=0;
#endif
        }
#endif
        return true;
    }
    ppc_restore_decrementer(*decrementer);
    wii_native_install();
#if WIILLR_FUNCTIONS
    if(!function_install(cpu))return false;
    function_refresh_entries(&runtime);
#if defined(WIILLR_RSO_CATALOG)
    for(unsigned i=0;i<RSO_COUNT;++i)
        if(bases[i] && !rso_publish(&runtime,i,bases[i]))return false;
#endif
#endif
    return true;
}
#endif
