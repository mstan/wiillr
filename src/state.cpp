// SPDX-License-Identifier: GPL-3.0-or-later
// Same-build disc states. The machine owner calls here between native sessions,
// with all return stacks retired. Never deserialize host pointers or NAND data.
extern "C" {
#include "state.h"
bool wii_fs_state(WiiFs*,void*,size_t,bool);
#include "memory/memory.h"
#include "wiillr/gx_output.h"
#include "wiillr/remix.h"
}
#include <recomp_persistence/state_envelope.hpp>
#include <recomp_persistence/sha256.hpp>
#include <memory>
#include <vector>
#include <cstring>
#include <cstdio>
#include <stdexcept>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif
namespace {
using Bytes=std::vector<u8>;
namespace fs=std::filesystem;
void check(bool ok,const char* why){if(!ok)throw std::runtime_error(why);}
retro::state::StateIdentity identity(WiiGx& gx) {
    retro::state::StateIdentity id;
    id.abi_major=1;id.core_id="wiillr";
#ifdef _WIN32
    auto module=[](HMODULE h) {
        wchar_t path[32768];
        DWORD n=GetModuleFileNameW(h,path,32768);
        check(n && n<32768,"module path");
        return retro::runner::file_sha256_hex(fs::path(path));
    };
    static const std::string exe=module(nullptr);
    id.core_sha256=exe;id.package_sha256=module(static_cast<HMODULE>(gx.library));
#else
    id.core_sha256=retro::runner::file_sha256_hex("/proc/self/exe");
#endif
    check(!id.core_sha256.empty(),"build identity");
    id.content_sha256=WIILLR_PPC_CATALOG_SHA;
    id.sim_options["title"]=std::to_string(gx.title);
    return id;
}
struct Image {
    bool decrementer{};
    std::vector<u32> modules=std::vector<u32>(wii_state_module_count());
    WiiStateQueue queue{};
    Bytes regs,bt,dsp,gpu;
    u32 pos=0;
    void machine(WiiGx& g,bool load) {
        auto& c=*g.cpu;auto& m=*g.machine;auto& i=m.ios;
        pos=0;
        auto span=[&](void* ptr,size_t n) {
            auto* p=static_cast<u8*>(ptr);
            if(load) {
                check(pos<=regs.size() && n<=regs.size()-pos,"short register block");
                if(n)std::memcpy(p,regs.data()+pos,n);
            } else if(n)regs.insert(regs.end(),p,p+n);
            pos+=n;
        };
        auto field=[&](auto&... value){(span(&value,sizeof value),...);};
#define PREFIX(obj,end) span(&(obj),offsetof(std::remove_reference_t<decltype(obj)>,end))
#define RANGE(obj,first,end) span(&(obj).first,offsetof(std::remove_reference_t<decltype(obj)>,end)-offsetof(std::remove_reference_t<decltype(obj)>,first))
        u8 files[4096]{};
        if(!load)check(wii_fs_state(i.fs,files,sizeof files,false),"NAND descriptor capture");
        field(decrementer,queue,files);
        if(!modules.empty())span(modules.data(),modules.size()*sizeof(u32));
        if(load)check(wii_fs_state(i.fs,files,sizeof files,true),"NAND descriptor restore");
        PREFIX(c,external_read);field(c.cycles);
        PREFIX(m.pi,refresh_hook);field(m.ipc,m.mi);
        PREFIX(i,gpio_out);RANGE(i,kd_rtc,launch);RANGE(i,di_initialized,fs);
        RANGE(i,fs_handles,bluetooth);field(i.ncd_lock,i.ncd_serial,i.ncd_config,i.ncd_config_valid);
        PREFIX(m.vi,irq);field(m.vi.reassert_sources);
        PREFIX(m.dsp.registers,mem1);field(m.dsp.registers.irq_level);
        RANGE(m.dsp,cycle_phase,output_sink);field(m.dsp.output_rate);
        PREFIX(m.ai,irq);field(m.exi.channels);RANGE(m.exi,sram,card);field(m.exi.irq_level);
        PREFIX(m.di,irq);PREFIX(m.si,irq);field(m.si.input,m.si.other_inputs,m.si.next_poll_halfline);
        field(m.last_cycles,m.fields,m.clock_advances,m.tb_phase,m.gpio_out,m.gpio_direction,m.ave,m.vi_config);
        PREFIX(m.hollywood,idle_dimming);PREFIX(m.cp,irq);PREFIX(m.pe,irq);PREFIX(m.gp,pi);
        field(m.gx_stream);PREFIX(m.domains,advance);
        RANGE(g,copies,visible);field(g.input,g.input_field,g.copy_address,g.copy_width,g.copy_height,g.copy_stride);
        u32 size=0;auto* l1=gcn_mem_locked_l1(&c,&size);
        span(l1,size);
#undef PREFIX
#undef RANGE
        if(load) {
            check(pos==regs.size() && m.gp.count<=sizeof(m.gp.stage) && m.gx_stream.size<=sizeof(m.gx_stream.data) &&
                  !(c.pc&3) && queue.count<=64,"invalid machine registers");
            c.cycle_deadline=0;g.input_sent=false;g.mouse_active=false;
        }
    }
    void capture(WiiGx& g,const GcnllrNativeGxCheckpointApi& api) {
        auto& m=*g.machine;
        check(wii_state_code(g.cpu,&decrementer,modules.data(),false) && wii_state_queue(&m.ios,&queue,false),"scheduler capture");
        machine(g,false);
        if(m.ios.bluetooth) {
            bt.resize(1024*1024);
            size_t n=wii_bt_checkpoint(m.ios.bluetooth,bt.data(),bt.size(),false);
            check(n!=0,"controller capture");bt.resize(n);
        }
        size_t n=0;u8* sound=nullptr;
        check(gcn_dsp_engine_capture(m.dsp.engine,&sound,&n),"DSP capture");
        std::unique_ptr<u8,decltype(&std::free)> hold(sound,&std::free);
        dsp.assign(sound,sound+n);
        void* video=nullptr;
        check(api.capture(&video,&n),"GPU capture");
        std::unique_ptr<void,decltype(api.release)> release(video,api.release);
        gpu.assign(static_cast<u8*>(video),static_cast<u8*>(video)+n);
    }
    Bytes pack(WiiGx& g) {
        Bytes bytes;
        auto& c=*g.cpu;
        bytes.reserve(regs.size()+bt.size()+gpu.size()+dsp.size()+c.ram_size+c.mem2_size+0x1000000+16);
        auto append=[&](const u8* p,size_t n){if(n)bytes.insert(bytes.end(),p,p+n);};
        for(auto* b:{&regs,&bt,&dsp,&gpu}) {
            u32 n=b->size();append(reinterpret_cast<u8*>(&n),4);append(b->data(),n);
        }
        append(c.ram,c.ram_size);append(c.mem2,c.mem2_size);append(g.machine->dsp.aram,0x1000000);
        return bytes;
    }
    void apply(WiiGx& g,const GcnllrNativeGxCheckpointApi& api,const Bytes& bytes) {
        auto& c=*g.cpu;auto& m=*g.machine;
        size_t at=0;
        for(auto* b:{&regs,&bt,&dsp,&gpu}) {
            check(bytes.size()-at>=4,"short state");
            u32 n;std::memcpy(&n,bytes.data()+at,4);at+=4;
            check(n<=bytes.size()-at,"short section");
            b->assign(bytes.data()+at,bytes.data()+at+n);at+=n;
        }
        check(bytes.size()-at==size_t(c.ram_size)+c.mem2_size+0x1000000,"memory layout");
        std::unique_ptr<WiiBluetooth,decltype(&wii_bluetooth_destroy)> remote(nullptr,wii_bluetooth_destroy);
        if(!bt.empty()) {
            remote.reset(wii_state_remote(&m.ios,&c));
            check(remote && wii_bt_checkpoint(remote.get(),bt.data(),bt.size(),true)==bt.size(),"controller restore");
        }
        std::memcpy(c.ram,bytes.data()+at,c.ram_size);at+=c.ram_size;
        std::memcpy(c.mem2,bytes.data()+at,c.mem2_size);at+=c.mem2_size;
        std::memcpy(m.dsp.aram,bytes.data()+at,0x1000000);
        machine(g,true);
        check(wii_state_queue(&m.ios,&queue,true),"IOS restore");
        check(gcn_dsp_engine_restore(m.dsp.engine,dsp.data(),dsp.size()),"DSP restore");
        check(api.restore(gpu.data(),gpu.size()),"GPU restore");
        check(wii_state_code(&c,&decrementer,modules.data(),true),"compiled module restore");
#if WIILLR_VISUAL_REMIX
        wii_remix_cancel(); /* a picture from before the restore */
#endif
        if(g.scanout_width && g.scanout_height) {
            const u64 extent=u64(g.scanout_height-1)*g.scanout_stride+u64(g.scanout_width)*2;
            u32 available=0;
            const u8* source=gcn_mem_resolve(&c,g.scanout_address,&available);
            check(source && g.scanout_width<=1024 && g.scanout_height<=1024 &&
                  g.scanout_stride>=2*g.scanout_width && extent<=available &&
                  (!g.presentation || g.presentation->select_source(g.scanout_address)) &&
                  g.api->present(source,g.scanout_width,g.scanout_height,g.scanout_stride),"restored presentation");
        }
        wii_bluetooth_destroy(m.ios.bluetooth);m.ios.bluetooth=remote.release();
    }
};
}
extern "C" bool wii_state_transfer(WiiGx* gx,bool load,const char* requested) {
    try {
        auto& g=*gx;auto& m=*g.machine;auto& c=*g.cpu;
        check(m.ios.disc && m.dsp.engine && !m.ios.launch_pending && !m.domains.active,"disc machine is busy");

        const auto* api=wii_state_renderer(&g);
        check(api,"renderer does not support checkpoints");
        auto utf8=[](const char* text) {return fs::path(reinterpret_cast<const char8_t*>(text));};
        auto path=requested && *requested?utf8(requested):utf8(wii_state_directory())/"quick.state";
        retro::state::StateHeader header;auto id=identity(g);std::string why;
        Bytes bytes;
        if(load) {
            if(!retro::state::read_state(path,header,bytes,&why,256ull<<20))throw std::runtime_error(why);
            why=retro::state::check_state(header,id,bytes);
            if(!why.empty())throw std::runtime_error(why);
        }
        check(wii_gx_output_prepare(&g,0,c.ram_size) && wii_gx_output_prepare(&g,0x10000000,c.mem2_size),"GPU writeback");
        Image old;old.capture(g,*api);
        auto previous=old.pack(g);
        if(load) {
            try {Image{}.apply(g,*api,bytes);}
            catch(...) {
                try {Image{}.apply(g,*api,previous);}
                catch(...){c.halted=true;std::fprintf(stderr,"state: rollback failed\n");}
                throw;
            }
        } else {
            header.identity=std::move(id);
            if(!retro::state::write_state(path,header,{},previous.data(),previous.size(),&why))throw std::runtime_error(why);
        }
        std::fprintf(stderr,"state: %s field=%llu pc=%08x\n",load?"loaded":"saved",(unsigned long long)m.fields,c.pc);
        return true;
    } catch(const std::exception& e){std::fprintf(stderr,"state: %s\n",e.what());return false;}
}