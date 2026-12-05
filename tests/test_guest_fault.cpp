/* SPDX-License-Identifier: GPL-3.0-or-later */
extern "C" {
#include "wiillr/guest_fault.h"
#include "wiillr/machine.h"
#include "cpu/interpreter.h"
#include "memory/memory.h"
void wii_fault_fixture(CPUState*);
}
#include <cstdio>
#include <cstring>

#define CHECK(value) do{if(!(value)){std::fprintf(stderr,"fault check failed line %d: %s\n",__LINE__,#value);return 1;}}while(0)
struct Probe {unsigned* destroyed;~Probe(){++*destroyed;}};
static void native(CPUState* cpu,void* user){Probe probe{static_cast<unsigned*>(user)};wii_fault_fixture(cpu);}
static void interpreted(CPUState* cpu,void*){(void)gcn_interpreter_step(cpu);}
struct Nested {bool suspended=false,restored=false,host_ok=true,continued=false;unsigned destroyed=0;};
static void failed_host(CPUState* cpu,void* user) {
    auto* state=static_cast<Nested*>(user);state->suspended=!wii_guest_active(cpu);
    cpu->external_write(cpu,0xffff8084,1,4);state->continued=true;
}
static void nested_host(CPUState* cpu,void* user) {
    auto* state=static_cast<Nested*>(user);
    state->host_ok=wii_host_execute(cpu,failed_host,state);state->restored=wii_guest_active(cpu);
}
static void nested_guest(CPUState* cpu,void* user) {
    auto* state=static_cast<Nested*>(user);Probe probe{&state->destroyed};
    (void)wii_guest_execute(cpu,native,&state->destroyed);state->continued=true;
}
struct DomainFault {CPUState* cpu;unsigned rejected=0;bool guest_scope_seen=false;};
static bool domain_fault(void* user,u32 domain,u64,u64) {
    if(domain!=GCN_DOMAIN_IO)return true;
    auto* state=static_cast<DomainFault*>(user);Nested nested;
    if(!wii_host_execute(state->cpu,failed_host,&nested))++state->rejected;
    state->guest_scope_seen|=!nested.suspended;
    return true; /* This device consumed the bus failure as a rejected request. */
}
static u64 no_event(void*,u32,u64){return UINT64_MAX;}

int main() {
    CPUState cpu;CHECK(cpu_init(&cpu) && cpu_alloc_mem2(&cpu,0x4000000));
    WiiMachine machine;wii_machine_init(&machine,&cpu);
    const u32 handler[]={0x38c60001,0x7cfa02a6,0x38e70004,0x7cfa03a6,0x4c000064};
    const u32 operations[]={0x8c640004,0x84640004,0x94640004};
    for(unsigned n=0;n<3;n++) {
        const u32 pc=0x80004000+n*0x20;
        write_be32(cpu.ram+0x4000+n*0x20,operations[n]);
        write_be32(cpu.ram+0x4004+n*0x20,0x38a50001);
        write_be32(cpu.ram+0x4008+n*0x20,0x4e800020);
        for(unsigned mode=0;mode<2;mode++) {
            for(unsigned i=0;i<5;i++)write_be32(cpu.ram+0x300+i*4,handler[i]);
            cpu.pc=pc;cpu.msr=0x2032;cpu.exception=0;cpu.halted=false;cpu.halt_reason=0;
            cpu.gpr[3]=0x13579bdf;cpu.gpr[4]=0xffff8080;cpu.gpr[5]=9;cpu.gpr[6]=0;
            cpu.lr=0x80008000;cpu.cycles+=100;cpu.cycle_deadline=cpu.cycles+1000000;
            const u64 before=cpu.cycles;unsigned destroyed=0;
            machine.executing_interpreted=mode!=0;
            CHECK(!wii_guest_execute(&cpu,mode?interpreted:native,&destroyed));
            CHECK(cpu.exception==PPC_EXC_DSI && cpu.srr0==pc && cpu.pc==PPC_VECTOR_DSI);
            CHECK(cpu.srr1==0x2032 && cpu.msr==0);
            CHECK(cpu.dar==0xffff8084 && cpu.dsisr==(0x40000000u|(n==2?0x02000000u:0)));
            CHECK(cpu.gpr[3]==0x13579bdf && cpu.gpr[4]==0xffff8080 && cpu.gpr[5]==9);
            CHECK(!cpu.halted && cpu.cycles>before && (mode || destroyed==1));
            machine.executing_interpreted=true;
            for(unsigned step=0;cpu.pc!=pc+4 && step<6;step++) {
                cpu.exception=0;CHECK(wii_guest_execute(&cpu,interpreted,nullptr));
            }
            CHECK(cpu.pc==pc+4 && cpu.gpr[6]==1 && cpu.msr==0x2032);
            cpu.exception=0;machine.executing_interpreted=false;
            CHECK(wii_guest_execute(&cpu,native,&destroyed));
            CHECK(cpu.pc==cpu.lr && cpu.gpr[5]==10); /* Return to actual native code. */
        }
    }
    write_be32(cpu.ram+0x300,0);
    cpu.pc=0x80004000;cpu.msr=0x2032;cpu.exception=0;cpu.halted=false;
    cpu.gpr[3]=0x13579bdf;cpu.gpr[4]=0xffff8080;cpu.gpr[5]=9;
    machine.executing_interpreted=false;unsigned destroyed=0;
    CHECK(!wii_guest_execute(&cpu,native,&destroyed));
    CHECK(cpu.halted && cpu.halt_reason==GCN_HALT_EXCEPTION && destroyed==1);
    CHECK(cpu.gpr[3]==0x13579bdf && cpu.gpr[4]==0xffff8080 && cpu.gpr[5]==9);
    CHECK(machine.data_faults==7 && machine.interpreted_data_faults==3);

    /* Out-of-scope host access is a loud bus failure, never an uncaught DSI. */
    cpu.halted=false;cpu.exception=0;cpu.dar=0x12345678;cpu.dsisr=0x87654321;
    CHECK(cpu.external_read(&cpu,0xffff8084,4)==0);
    CHECK(cpu.halted && !cpu.exception && cpu.dar==0x12345678 && cpu.dsisr==0x87654321);
    cpu.halted=false;Nested host;
    CHECK(wii_guest_execute(&cpu,nested_host,&host));
    CHECK(!host.host_ok && host.suspended && host.restored && host.continued && !cpu.halted && !cpu.exception);
    CHECK(!wii_guest_active(&cpu));

    /* Same-CPU nested execution propagates to the outer CPU boundary. */
    for(unsigned i=0;i<5;i++)write_be32(cpu.ram+0x300+i*4,handler[i]);
    cpu.pc=0x80004000;cpu.msr=0x2032;cpu.gpr[4]=0xffff8080;
    Nested guest;CHECK(!wii_guest_execute(&cpu,nested_guest,&guest));
    CHECK(!guest.continued && guest.destroyed==2 && cpu.exception==PPC_EXC_DSI && !cpu.halted);
    CHECK(!wii_guest_active(&cpu) && cpu.srr1==0x2032 && cpu.msr==0);

    /* A real guest DICR store starts INQUIRY. An invalid DMA destination is
     * a DI error; a failing nested device service must also retire its active bit. */
    write_be32(cpu.ram+0x4060,0x90640000);write_be32(cpu.ram+0x4064,0x38a50001);write_be32(cpu.ram+0x4068,0x4e800020);
    DomainFault domain{&cpu};
    CHECK(gcn_domains_init_mask(&machine.domains,cpu.cycles,GCN_DOMAIN_WII_ALL,domain_fault,no_event,&domain));
    for(unsigned mode=0;mode<2;mode++) {
        cpu.pc=0x80004060;cpu.msr=0x2032;cpu.exception=0;cpu.halted=false;cpu.cycles+=100;
        cpu.gpr[3]=GCN_DI_CR_TSTART;cpu.gpr[4]=0xcd00601c;cpu.gpr[5]=9;cpu.lr=0x80008000;
        machine.di.cmdbuf[0]=GCN_DI_CMD_INQUIRY<<24;machine.di.dimar=0x01800000;
        unsigned cleanup=0;CHECK(wii_guest_execute(&cpu,mode?interpreted:native,&cleanup));
        CHECK(!cpu.exception && !cpu.halted && machine.di.cmd_pending);
        CHECK(machine.di.pending_intr==GCN_DI_INT_DEINT && machine.domains.active==0 && !machine.domains.failed);
        CHECK(!domain.guest_scope_seen && domain.rejected==mode+1);
        gcn_di_tick(&cpu,static_cast<u32>(machine.di.pending_cycles));
        CHECK(!machine.di.cmd_pending && !(machine.di.dicr&GCN_DI_CR_TSTART) && (machine.di.disr&GCN_DI_SR_DEINT));
    }

    /* An unavailable cache-loop lookahead is not a guest access. The actual
     * next fetch stops loudly without changing DAR/DSISR or entering DSI. */
    const u32 end=0x90000000u+cpu.mem2_size;
    write_be32(cpu.mem2+cpu.mem2_size-4,0x7c0027ac); /* icbi 0,r4 */
    cpu.pc=end-4;cpu.msr=0x2030;cpu.exception=0;cpu.halted=false;cpu.gpr[4]=0;
    cpu.dar=0x12345678;cpu.dsisr=0x87654321;const u64 reads=machine.mmio_reads;
    CHECK(wii_guest_execute(&cpu,interpreted,nullptr));
    CHECK(!cpu.halted && !cpu.exception && cpu.pc==end && machine.mmio_reads==reads);
    CHECK(gcn_interpreter_note_native_miss(&cpu)==0);
    CHECK(wii_guest_execute(&cpu,interpreted,nullptr));
    CHECK(cpu.halted && !cpu.exception && cpu.pc==end && cpu.dar==0x12345678 && cpu.dsisr==0x87654321);
    CHECK(machine.mmio_reads==reads && machine.data_faults==8);

    /* Exercise the real deadline/IOS path too. An invalid asynchronous reply
     * cannot be delivered, so it fails loudly after the domain active bit is
     * retired, without unwinding into the unrelated PPC register store. */
    for(unsigned mode=0;mode<2;mode++) {
        cpu.pc=0x80004060;cpu.msr=0x2032;cpu.exception=0;cpu.halted=false;
        cpu.gpr[3]=0;cpu.gpr[4]=0xcd00601c;cpu.lr=0x80008000;
        machine.ios.phase=2;machine.ios.ready_at=0;machine.ios.message=0xffff8000;
        machine.ipc.y=0;
        wii_machine_scheduler_init(&machine,&cpu);cpu.cycles+=100;
        unsigned cleanup=0;CHECK(wii_guest_execute(&cpu,mode?interpreted:native,&cleanup));
        CHECK(cpu.halted && !cpu.exception && machine.domains.failed && machine.domains.active==0);
        CHECK(machine.ios.phase==0 && machine.data_faults==8 && cpu.dar==0x12345678 && cpu.dsisr==0x87654321);
    }
    wii_ios_native_destroy(&machine.ios);cpu_free(&cpu);
    std::puts("precise CPU faults, nested host/guest scopes, DI DMA errors, real IOS/domain cleanup, and nonfaulting fetch/lookahead checks passed");
    return 0;
}
