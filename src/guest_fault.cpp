/* SPDX-License-Identifier: GPL-3.0-or-later */
extern "C" {
#include "wiillr/guest_fault.h"
#include "memory/memory.h"
#include "debug/rings.h"
#include "debug/cost_ring.h"
#define DOLRECOMP_TYPES_H /* Runtime already supplies the matching scalar types. */
#include "frontend/decoder.h"
#include "backend/ppc_cycles.h"
}
#include <cstdio>

namespace {
struct DataFault {CPUState* cpu;};
thread_local CPUState* active_cpu;
struct Invocation {
    CPUState* previous=active_cpu;
    unsigned cost=gcn_cost_enter(GCN_COST_GUEST);
    explicit Invocation(CPUState* cpu){active_cpu=cpu;}
    ~Invocation(){gcn_cost_leave(cost);active_cpu=previous;}
};
struct HostInvocation;
thread_local HostInvocation* active_host;
struct HostInvocation {
    CPUState* cpu;
    CPUState* previous_cpu=active_cpu;
    HostInvocation* previous=active_host;
    bool failed=false;
    explicit HostInvocation(CPUState* value):cpu(value){active_cpu=nullptr;active_host=this;}
    ~HostInvocation(){active_host=previous;active_cpu=previous_cpu;}
};
const u8* instruction(CPUState* cpu,u32 address) {
    u32 available=0;const auto* bytes=gcn_mem_resolve(cpu,address,&available);
    if(bytes && available>=4)return bytes;
    if(cpu->rom_window && address>=GCN_ROM_WINDOW_BASE) {
        const u32 offset=address-GCN_ROM_WINDOW_BASE;
        if(offset<=cpu->rom_window_size && cpu->rom_window_size-offset>=4)return cpu->rom_window+offset;
    }
    return nullptr;
}
}
extern "C" bool wii_guest_execute(CPUState* cpu,WiiGuestCode code,void* user) {
#if GCN_COST_RING_ENABLED
    gcn_cost_renderer_scope_invalidate(GCN_COST_RENDERER_GUEST);
#endif
    if(active_cpu==cpu){code(cpu,user);return true;}
    Invocation scope(cpu);
    try {code(cpu,user);return true;}
    catch(const DataFault& fault){if(fault.cpu!=cpu)throw;return false;}
}
extern "C" bool wii_guest_active(const CPUState* cpu){return active_cpu==cpu;}
extern "C" bool wii_host_execute(CPUState* cpu,WiiGuestCode code,void* user) {
    HostInvocation scope(cpu);code(cpu,user);return !scope.failed;
}
extern "C" bool wii_host_bus_error(CPUState* cpu) {
    if(!active_host || active_host->cpu!=cpu)return false;
    active_host->failed=true;return true;
}
extern "C" [[noreturn]] void wii_guest_data_fault(CPUState* cpu,u32 address,u32 cia,bool write) {
    /* The ordinary native helpers publish the instruction's start cycles at
     * the bus boundary. The interpreter also charges only after completion. */
    const auto* opcode=instruction(cpu,cia);
    const auto decoded=ppc_decode(opcode?read_be32(opcode):0,cia);
    cpu->cycles+=dr_ppc_num_cycles(decoded.op);
    const u32 dsisr=0x40000000u|(write?0x02000000u:0u); /* unbacked address; store */
    ppc_dsi_exception(cpu,address,cia,dsisr);
    gcn_ring_event(WII_EVENT_DATA_FAULT,address,dsisr,cia);
    const auto* handler=instruction(cpu,cpu->pc);
    if(!handler || !read_be32(handler)) {
        std::fprintf(stderr,"unhandled guest DSI pc=%08x address=%08x dsisr=%08x vector=%08x\n",cia,address,dsisr,cpu->pc);
        cpu->halted=true;cpu->halt_reason=GCN_HALT_EXCEPTION;
    }
    /* No scalar reaches the failed load and no following guest instruction
     * runs. In particular, update-form base registers remain unmodified. */
    throw DataFault{cpu};
}
