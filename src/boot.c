/* SPDX-License-Identifier: GPL-3.0-or-later */
/* IOS4 v3 / IOS21 v1039 / IOS28 v1807 / IOS33/35 v3608 / IOS37 v5663 / IOS56 v5662 / IOS80 v6944 launch-memory layout, recorded in:
 * dolphin-emu/dolphin Source/Core/Core/IOS/{IOS,VersionInfo}.cpp.
 * Values are boot-contract metadata, never captured execution state. The
 * original ARM kernel implementations remain separate execution routes. */
#include "wiillr/boot.h"
#include "wiillr/native_ios.h"
#include <string.h>

bool wii_native_ios_boot_memory(CPUState* cpu,u32 major) {
    const WiiNativeIosProfile* profile=wii_native_ios_profile(UINT64_C(0x100000000)|major);
    if(!profile)return false;
    if (!cpu || !cpu->ram || cpu->ram_size != GC_MAIN_RAM_SIZE ||
        !cpu->mem2 || cpu->mem2_size != WII_MEM2_SIZE) return false;
    u32 values[] = {
        0x01800000,0x01800000,0x81800000,0,0x81800000,0xdeadbeef,
        0x04000000,0x04000000,0x93400000,0x90000800,0x933e0000,0xdeadbeef,
        0x933e0000,0x93400000,0x11,0xdeadbeef,
        0x00040003,0x00081006,0xdeadbeef,0xdeadbeef,0xdeadbeef,0xdeadbeef,
        0x0000ff01,0xdeadbeef,0
    };
    if(major==21)values[17]=0x00030110;
    if(major==28 || major==33 || major==35 || major==37 || major==56 || major==80) {
        const u32 end=major==28 ? 0x93800000:0x93600000;
        values[8]=values[13]=end;
        values[10]=values[12]=end-0x20000;
        values[17]=major==80 ? 0x00030310:0x00030110;
        values[18]=end;values[19]=end+0x20000;
    }
    values[16]=(major<<16)|profile->revision;
    memset(cpu->ram,0,0x4000);
    for (unsigned i=0;i<sizeof values/sizeof *values;++i)
        write_be32(cpu->ram+0x3100+i*4,values[i]);
    write_be32(cpu->ram+0x28,GC_MAIN_RAM_SIZE);
    write_be32(cpu->ram+0x34,0x81800000);
    write_be32(cpu->ram+0xf0,GC_MAIN_RAM_SIZE);
    return true;
}
bool wii_ios4_boot_memory(CPUState* cpu){return wii_native_ios_boot_memory(cpu,4);}

void wii_native_program_boot(CPUState* cpu) {
    /* MSR/BAT/HID and low-memory constants: Dolphin Boot_BS2Emu.cpp.
     * SR0-15: the exercised original Nintendo NAND-title entry stub,
     * entry+0x60..+0xa4, loads 0x80000000 then writes all sixteen SRs.
     * The source identity is recorded in docs/native-runtime.md. These are
     * architectural constants, never a captured machine snapshot. */
    cpu->msr=0x00002032u; /* FP | IR | DR | RI. */
    for(unsigned n=0;n<16;n++)cpu->sr[n]=0x80000000u;
    cpu->spr[1008]=0x0011c664u; /* HID0: cache/branch controls. */
    cpu->spr[1011]=0x83900000u; /* HID4: Broadway extended BATs. */
    cpu->hid2=0xe0000000u;
    cpu->spr[528]=cpu->spr[536]=0x80001fffu;
    cpu->spr[529]=cpu->spr[537]=0x00000002u;
    cpu->spr[538]=0xc0001fffu;cpu->spr[539]=0x0000002au;
    cpu->spr[560]=cpu->spr[568]=0x90001fffu;
    cpu->spr[561]=cpu->spr[569]=0x10000002u;
    cpu->spr[570]=0xd0001fffu;cpu->spr[571]=0x1000002au;
    write_be32(cpu->ram+0x20,0x0d15ea5eu);write_be32(cpu->ram+0x24,1);
    write_be32(cpu->ram+0x2c,0x23); /* Retail Wii board model. */
    write_be32(cpu->ram+0xf8,243000000u);write_be32(cpu->ram+0xfc,729000000u);
}

bool wii_disc_boot_memory(CPUState* cpu,WiiDisc* disc) {
    u8 boot[0x440];
    if(!cpu || !cpu->ram || cpu->ram_size!=GC_MAIN_RAM_SIZE || !disc ||
       wii_disc_ios(disc)!=(read_be32(cpu->ram+0x3140)>>16) ||
       !wii_disc_boot_header(disc,boot,sizeof boot))return false;
    const u64 fst_size=(u64)read_be32(boot+0x428)*4;
    const u64 fst_offset=(u64)read_be32(boot+0x424)*4;
    if(!fst_size || fst_size>0x100000u)return false;
    const u32 fst_address=(GC_MAIN_RAM_SIZE-(u32)fst_size)&~31u;
    if(!wii_disc_read(disc,fst_offset,cpu->ram+fst_address,(size_t)fst_size))return false;
    memcpy(cpu->ram,boot,0x20);memcpy(cpu->ram+0x3180,boot,4);
    write_be32(cpu->ram+0x20,0x0d15ea5e);write_be32(cpu->ram+0x24,1);
    write_be32(cpu->ram+0x34,0x80000000u+fst_address);
    /* Wii OSInit takes MEM1 arena bounds from IOS low memory too. Leaving
     * this at 0x81800000 lets the game's heap erase the live FST. */
    write_be32(cpu->ram+0x3110,0x80000000u+fst_address);
    write_be32(cpu->ram+0x38,0x80000000u+fst_address);write_be32(cpu->ram+0x3c,(u32)fst_size);
    write_be32(cpu->ram+0x2c,0x23);
    write_be32(cpu->ram+0x3184,0x80000000u);
    write_be32(cpu->ram+0x3188,read_be32(cpu->ram+0x3140));
    write_be32(cpu->ram+0x3194,0);
    write_be32(cpu->ram+0x3198,(u32)(wii_disc_partition(disc)/4));
    cpu->ram[0x319c]=wii_disc_size(disc)>0x118280000ull?0x81:0x80;
    write_be32(cpu->ram+0xf8,243000000u);write_be32(cpu->ram+0xfc,729000000u);
    return true;
}
