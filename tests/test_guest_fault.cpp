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
    wii_ios_native_destroy(&machine.ios);cpu_free(&cpu);
    std::puts("precise generated/interpreted read/store faults, handler return to native, C++ cleanup, and missing-handler failure passed");
    return 0;
}
