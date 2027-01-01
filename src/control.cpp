// SPDX-License-Identifier: GPL-3.0-or-later
#include <diagnostics_server.h>
#include <gcnllr/hitch_ring.h>
#if WIILLR_PANEL
#include <recomp_diagnostics/review_server.h>
#endif
extern "C" {
#include "wiillr/control.h"
#include "wiillr/probe.h"
#include "wiillr/gx_output.h"
#include "wiillr/host_session.h"
#if WIILLR_LAUNCHER_WINDOW
#include "wiillr/launcher.h"
#endif
#include "memory/memory.h"
#include "cpu/interpreter.h"
#include "cpu/aot_module.h"
#include "wiillr/audio_host.h"
#include "vi/yuy2.h"
#include "debug/cost_ring.h"
}
#include <bit>
#include <string>
#include <string_view>
#include <vector>
#include <memory>
#include <algorithm>
#include <sstream>
#include <chrono>
#include <thread>
#include <cstdlib>
#include <cstdio>
#include <stdexcept>
#include <cerrno>

#ifdef WIILLR_CONTROL_HEADERS
extern "C" {
#include WIILLR_CONTROL_HEADERS
}
#endif

#if WIILLR_PAGE_COST
std::string wii_native_page_cost();
#endif
struct WiiControl {
  CPUState* cpu;WiiMachine* machine;WiiGx* gx;WiiBluetoothInput* input;bool* input_pending;
  WiiBluetoothInput remote_inputs[3]{};
  const GcnOverlayModule* native_module;
  DiagServer* server=nullptr;
  std::chrono::steady_clock::time_point last_reply{};
  u64 last_poll=0,stop_at=0;bool paused=false,quit=false;
#if WIILLR_DEVELOPMENT
#include "control_probe.inc"
#endif
#if WIILLR_PANEL
#include "control_review.inc"
#endif
  ~WiiControl(){
#if WIILLR_PANEL
    recomp_review_destroy(review);
#endif
    if(server)diag_server_destroy(server);
  }
  static void dispatch(void* user,DiagServer* server,const char* line) {
    auto* control=static_cast<WiiControl*>(user);
    if(control->machine->observe_cpu)control->machine->observe_cpu(control->cpu);
    try {
      const auto response=control->command(line);
      if(!diag_server_reply(server,response.c_str()))throw std::runtime_error("control reply failed");
    } catch(const std::exception&) {
      if(!diag_server_reply(server,"{\"ok\":false,\"error\":\"invalid or unavailable command\"}"))
        control->cpu->halted=true;
    }
    control->last_reply=std::chrono::steady_clock::now();
  }
  static u64 number(const std::string& text,int base) {
    if(text.empty() || text[0]=='-')throw std::runtime_error("invalid number");
    size_t end;const auto result=std::stoull(text,&end,base);if(end!=text.size())throw std::runtime_error("invalid number");return result;
  }
#ifdef WIILLR_CONTROL_POLICY
#include WIILLR_CONTROL_POLICY
#else
  bool product_command(const std::vector<std::string>& args,std::string& result){(void)args;(void)result;return false;}
#endif
  u8* memory(u64 address,u64 size) {
    if(address>UINT32_MAX || size>65536 || size>UINT32_MAX-address)throw std::runtime_error("invalid RAM range");
    const u32 physical=u32(address)&0x1fffffffu;
    if(!(physical<cpu->ram_size || (physical>=0x10000000u && physical-0x10000000u<cpu->mem2_size)))throw std::runtime_error("RAM required");
    u32 available;auto* bytes=gcn_mem_resolve(cpu,u32(address),&available);
    if(!bytes || available<size)throw std::runtime_error("short RAM range");return bytes;
  }
  static std::string hex(const u8* bytes,size_t size) {
    static constexpr char digits[]="0123456789abcdef";std::string out(size*2,'0');
    for(size_t n=0;n<size;n++){out[n*2]=digits[bytes[n]>>4];out[n*2+1]=digits[bytes[n]&15];}return out;
  }
  struct Scanout {
    const u8* bytes;
    u32 width,height,stride;
    size_t size;
  };
  Scanout scanout() {
    u32 address,width,height,stride;
    if(!gx->api || !gx->api->drain() || !gcn_vi_xfb_info(&address,&width,&height,&stride) ||
       !width || !height || width>1024 || height>1024 || stride<width*2)
      throw std::runtime_error("frame unavailable");
    return pixels(address,width,height,stride);
  }
  Scanout pixels(u32 address,u32 width,u32 height,u32 stride) {
    if(!width || !height || width>1024 || height>1024 || stride<width*2)throw std::runtime_error("frame dimensions unavailable");
    const u64 size=u64(stride)*height;
    const u32 physical=address&0x1fffffffu;
    u32 available;
    if(!(physical<cpu->ram_size || (physical>=0x10000000u && physical-0x10000000u<cpu->mem2_size)))
      throw std::runtime_error("frame RAM required");
    auto* bytes=gcn_mem_resolve(cpu,address,&available);
    if(!bytes || size>available || size>2097152)
      throw std::runtime_error("invalid frame range");
    return {bytes,width,height,stride,size_t(size)};
  }
  // Native 1x has no custom presentation texture. Reuse the same drained
  // VI source and YUY2 conversion as frame diagnostics for that case only.
  // An advertised enhanced frame must read successfully in its own right.
  bool capture_display(u32& width,u32& height,std::vector<u8>& rgba,u32 max_pixels) {
    const auto* api=gx->presentation;
    if(!api || !api->read_rgba)throw std::runtime_error("presentation unavailable");
    if(api->read_rgba(nullptr,0,&width,&height)) {
      if(!width || !height || u64(width)*height>max_pixels)
        throw std::runtime_error("invalid presentation dimensions");
      rgba.resize(size_t(width)*height*4);
      if(!api->read_rgba(rgba.data(),u32(rgba.size()),&width,&height))
        throw std::runtime_error("presentation read failed");
      return true;
    }
    u32 rw=0,rh=0;
    if(!gx->resolution || !gx->resolution->raster_size(&rw,&rh) || rw!=640 || rh!=528)
      throw std::runtime_error("no presented frame");
    const auto frame=scanout();
    width=frame.width;height=frame.height;
    if((width&1) || u64(width)*height>max_pixels)throw std::runtime_error("invalid VI dimensions");
    rgba.resize(size_t(width)*height*4);
    for(u32 y=0;y<height;++y) {
      const auto* row=frame.bytes+size_t(y)*frame.stride;
      for(u32 x=0;x<width;x+=2) {
        auto* pair=rgba.data()+(size_t(y)*width+x)*4;
        gcn_yuy2_pair_to_rgb(row+x*2,pair,pair+4);
        pair[3]=pair[7]=255;
      }
    }
    return false;
  }
  u32 efb_pixel(u64 x,u64 y) {
    u32 argb=0;
    if(!paused || x>=640 || y>=528 || !gx->api || !gx->api->peek ||
       !gx->api->peek(0,u16(x),u16(y),&argb))throw std::runtime_error("paused EFB pixel unavailable");
    return argb;
  }
  // Snapshot before releasing the device on resume and after holding it
  // on pause. Exclude fingerprint drains, RAM hashes and review time.
  WiiAudioStats audio_start{},audio_end{};
  u64 audio_from=0,audio_to=0;
  bool audio_active=false;
  std::chrono::steady_clock::time_point audio_begin;
  u64 elapsed_ns=0,sleep_ns=0,lost_ns=0;
  bool set_paused(bool value) {
    if(!wii_audio_hold(WII_AUDIO_HOLD_SIMULATION,value)) {
      cpu->halted=true;
      return false;
    }
    if(value) {
      wii_gx_release_host_pointer(gx);
      stop_interval();
    }
    else if(paused)wii_pacing_reset(&machine->pacing);
    paused=value;
    return true;
  }
  void start_interval() {
    wii_audio_get_stats(&audio_start);
    sleep_ns=wii_pacing_sleep_ns();lost_ns=wii_pacing_lost_ns();
    audio_begin=std::chrono::steady_clock::now();
    audio_from=cpu->cycles;audio_to=0;audio_active=true;
  }
  void stop_interval() {
    if(!audio_active)return;
    elapsed_ns=u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now()-audio_begin).count());
    sleep_ns=wii_pacing_sleep_ns()-sleep_ns;lost_ns=wii_pacing_lost_ns()-lost_ns;
    wii_audio_get_stats(&audio_end);
    audio_to=cpu->cycles;audio_active=false;
  }
  void audio_interval(std::ostream& out) const {
    if(audio_to!=cpu->cycles || audio_to<=audio_from)return;
    const auto& a=audio_start;
    const auto& b=audio_end;
    const u64 pulled=b.pulled_frames-a.pulled_frames;
    const u64 priming=b.priming_frames-a.priming_frames;
    const u64 loop=b.stretch_frames-a.stretch_frames;
    const u64 dry=b.underrun_events-a.underrun_events;
    out << ",\"audio_interval\":{\"from\":" << audio_from << ",\"to\":" << audio_to
        << ",\"elapsed_ns\":" << elapsed_ns << ",\"pacing_ns\":" << sleep_ns
        << ",\"lost_ns\":" << lost_ns << ",\"period_ns\":" << u64(machine->pacing.period_seconds*1e9)
        << ",\"source_rate\":" << b.sample_rate << ",\"device_rate\":" << b.device_rate
        << ",\"source\":" << b.emulated_frames-a.emulated_frames
        << ",\"pushed\":" << b.pushed_frames-a.pushed_frames
        << ",\"dropped\":" << b.overflow_drops-a.overflow_drops
        << ",\"sdl_total\":" << b.total_frames-a.total_frames
        << ",\"requested\":" << b.requested_frames-a.requested_frames
        << ",\"queued\":" << b.queued_frames-a.queued_frames
        << ",\"pulled\":" << pulled << ",\"priming\":" << priming
        << ",\"concealed\":" << loop << ",\"dry\":" << dry
        << ",\"live\":";
    if(priming+loop+dry<=pulled)out << pulled-priming-loop-dry;
    else out << "null";
    out << ",\"stalls\":" << b.stretch_events-a.stretch_events
        << ",\"resets\":" << b.recoveries-a.recoveries
        << ",\"initial_ms\":" << a.fill_ms << ",\"final_ms\":" << b.fill_ms << "}";
  }

  std::string fingerprint() {
    if(!paused)throw std::runtime_error("pause before fingerprinting");
    if(gx->api && !gx->api->drain())throw std::runtime_error("GX drain failed");
    WiiAudioStats audio{};
    wii_audio_get_stats(&audio);
    const auto dsp=machine->dsp.engine?gcn_dsp_engine_stats(machine->dsp.engine):GcnDspEngineStats{};
#ifdef GC_WII_NATIVE_INTERPOLATION_ABI
    GcWiiNativeInterpolationStats frames{};
    wii_gx_interpolation_stats(gx,&frames);
#endif
    GcnllrNativeGxStatus graphics{};
    if(gx->api)gx->api->status(&graphics);
    std::ostringstream out;
    out << "{\"ok\":true,\"cycles\":" << cpu->cycles
        << ",\"pc\":" << cpu->pc << ",\"mem1_bytes\":" << cpu->ram_size
        << ",\"mem2_bytes\":" << cpu->mem2_size
        << ",\"mem1_fnv1a64\":\"" << std::hex << gcn_aot_fnv1a64(cpu->ram,cpu->ram_size)
        << "\",\"mem2_fnv1a64\":\"" << gcn_aot_fnv1a64(cpu->mem2,cpu->mem2_size)
        << "\",\"pcm_fnv1a64\":\"" << audio.pcm_hash << "\"" << std::dec
        << ",\"pcm_frames\":" << audio.emulated_frames << ",\"scanout\":";
    try {
      const auto frame=scanout();
      out << "{\"width\":" << frame.width << ",\"height\":" << frame.height
          << ",\"stride\":" << frame.stride << ",\"fnv1a64\":\"" << std::hex
          << gcn_aot_fnv1a64(frame.bytes,frame.size) << "\"}" << std::dec;
    } catch(const std::runtime_error&) {
      out << "null";
    }
    uint64_t duration[GCN_HITCH_CAUSE_COUNT], spans[GCN_HITCH_CAUSE_COUNT];
    const auto causes=gcn_hitch_span_totals(duration,spans,GCN_HITCH_CAUSE_COUNT);
    out << ",\"gx_spans\":{";
    for(uint32_t i=0;i<causes;++i)
        out << (i?",":"") << "\"" << gcn_hitch_cause_name(i) << "\":[" << duration[i] << "," << spans[i] << "]";
    out << "},\"gpr\":[";
    for(unsigned i=0;i<32;++i)out << (i?",":"") << cpu->gpr[i];
    out << "],\"fpr_bits\":[";
    for(unsigned i=0;i<32;++i)out << (i?",":"") << std::bit_cast<u64>(cpu->fpr[i]);
    out << "],\"lr\":" << cpu->lr << ",\"ctr\":" << cpu->ctr
        << ",\"cr\":" << cpu->cr << ",\"xer\":" << cpu->xer
        << ",\"msr\":" << cpu->msr << ",\"fpscr\":" << cpu->fpscr
        << ",\"srr0\":" << cpu->srr0 << ",\"srr1\":" << cpu->srr1
        << ",\"timebase\":" << cpu->timebase
        << ",\"fields\":" << machine->fields
        << ",\"mmio_reads\":" << machine->mmio_reads
        << ",\"mmio_writes\":" << machine->mmio_writes
        << ",\"ios_operations\":" << machine->ios.operations
        << ",\"di_partition_reads\":" << machine->ios.partition_reads
        << ",\"di_partition_bytes\":" << machine->ios.partition_bytes
        << ",\"ppc_interpreter\":" << gcn_interpreter_instruction_count()
        << ",\"ppc_misses\":" << gcn_interpreter_unique_miss_count()
        << ",\"dsp_native\":" << dsp.native_instructions
        << ",\"dsp_interpreter\":" << dsp.interpreter_instructions
        << ",\"dsp_misses\":" << dsp.misses
        << ",\"hid2\":" << cpu->hid2 << ",\"dmau\":" << cpu->spr[922] << ",\"dmal\":" << cpu->spr[923]
        << ",\"dsp_provider\":" << dsp.provider << ",\"dsp_pc\":" << dsp.pc << ",\"dsp_control\":" << dsp.control
        << ",\"dsp_csr\":" << machine->dsp.registers.csr
        << ",\"dsp_slots\":" << machine->dsp.engine_slots
        << ",\"dsp_updates\":" << machine->dsp.engine_updates
        << ",\"dsp_budget\":" << machine->dsp.cycle_budget
        << ",\"dsp_cpu_mail_high\":" << (machine->dsp.engine?gcn_dsp_engine_peek_mail_high(machine->dsp.engine,true):0)
        << ",\"dsp_mail_high\":" << (machine->dsp.engine?gcn_dsp_engine_peek_mail_high(machine->dsp.engine,false):0)
        << ",\"audio_dma_frames\":" << machine->dsp.audio_frames
        << ",\"audio_dma_nonzero_bytes\":" << machine->dsp.audio_nonzero_bytes
        << ",\"audio_underruns\":" << audio.underrun_events
        << ",\"audio_pulled\":" << audio.pulled_frames
        << ",\"gx_readback_ns\":" << graphics.readback_ns
        << ",\"gx_owned_capture_ns\":" << graphics.owned_copy_capture_ns
        << ",\"gx_copy_wait_ns\":" << graphics.copy_wait_ns
        << ",\"gx_resident_hits\":" << graphics.resident_texture_hits
        << ",\"gx_materializations\":" << graphics.resident_materializations
        << ",\"gx_fifo_bytes\":" << graphics.fifo_bytes
        << ",\"gx_stream_bytes\":" << machine->gx_stream.bytes
        << ",\"gx_stream_submissions\":" << machine->gx_stream.submissions
        << ",\"gx_live_polls\":" << wii_gx_live_polls(gx)
        << ",\"gx_draws\":" << graphics.draws
        << ",\"gx_display_copies\":" << graphics.display_copies
#ifdef GC_WII_NATIVE_INTERPOLATION_ABI
        << ",\"gx_scanouts\":" << frames.scanouts << ",\"gx_shown\":" << frames.shown
        << ",\"gx_generated\":" << frames.generated << ",\"gx_target_hz\":" << frames.target_hz
#endif
        << ",\"gx_texture_copies\":" << graphics.texture_copies
        << ",\"vi_registers\":[";
    for(unsigned n=0;n<GCN_VI_SIZE/2;++n)out << (n?",":"") << machine->vi.reg[n];
    out << "]";
#if WIILLR_IOS_LLE
    const auto arm=wii_ios_lle_status(machine->ios_lle);
    out << ",\"ios_provider\":\"original\",\"ARM_interpreter_instructions\":" << arm.instructions
        << ",\"ARM_cycles\":" << arm.arm_cycles << ",\"ARM_pc\":" << arm.pc
        << ",\"ARM_swi_entries\":" << arm.swi_entries << ",\"ARM_irq_entries\":" << arm.irq_entries
        << ",\"ARM_undefined_entries\":" << arm.undefined_entries
        << ",\"ARM_stopped\":" << (arm.stopped?"true":"false");
#endif
    audio_interval(out);
    if(machine->execution_sample) {
      char buffer[1200];
      const int bytes=machine->execution_sample(buffer,sizeof buffer);
      if(bytes>0 && size_t(bytes)<sizeof buffer)out << "," << buffer;
    }
    if(native_module) {
      out << ",\"native_dispatches\":" << native_module->dispatches
          << ",\"content_hashes\":" << native_module->hashes
          << ",\"invalidations\":" << native_module->invalidations;
    }
    out << "}";
    return out.str();
  }
  std::string command(const std::string& line) {
    std::istringstream stream(line);std::vector<std::string> args;std::string word;
    while(stream>>word)args.push_back(word);if(args.empty())throw std::runtime_error("command required");
#if WIILLR_DEVELOPMENT
    if(args[0]=="probe")return probe_command(args);
#endif
    if((args[0]=="remote" && (args.size()==3 || args.size()==8 || args.size()==12)) ||
       (args[0]=="nunchuk" && (args.size()==5 || args.size()==8))) {
      const auto index=number(args[1],10);if(index>=4)throw std::runtime_error("Remote index must be 0..3");
      WiiBluetoothInput value=index?remote_inputs[index-1]:*input;
      value.present=true;
      if(args[0]=="remote") {
        const auto buttons=number(args[2],16);if(buttons&~0x9f1fu)throw std::runtime_error("invalid buttons");
        value.buttons=u16(buttons);
        if(args.size()>=8) {
          const auto x=number(args[3],10),y=number(args[4],10),point=number(args[5],10),present=number(args[6],10),pair=number(args[7],10);
          if(x>1023 || y>767 || point>1 || present>1 || pair>1)throw std::runtime_error("invalid pointer/presence");
          value.pointer_x=u16(x);value.pointer_y=u16(y);value.pointing=point;value.present=present;value.pairing=pair;
        }
        // The optional tail matches the Remote accelerometer and packed
        // IR roll/depth recorded by motion input. Publish one whole report.
        if(args.size()==12) {
          for(unsigned n=0;n<3;++n) {
            const auto accel=number(args[8+n],10);
            if(accel>1023)throw std::runtime_error("invalid Remote acceleration");
            value.accel[n]=u16(accel);
          }
          const auto pose=number(args[11],10);
          if(pose>255 || (pose&15)==8 || (pose>>4)==8)throw std::runtime_error("invalid IR pose");
          value.ir_pose=u8(pose);
        }
      } else {
        const auto x=number(args[2],10),y=number(args[3],10),buttons=number(args[4],16);
        if(x>255 || y>255 || buttons>3)throw std::runtime_error("invalid Nunchuk input");
        if(!value.nunchuk.attached)value.nunchuk=wii_nunchuk_neutral();
        value.nunchuk.stick_x=u8(x);value.nunchuk.stick_y=u8(y);value.nunchuk.buttons=u8(buttons);
        if(args.size()==8)for(unsigned n=0;n<3;++n) {
          const auto accel=number(args[5+n],10);if(accel>1023)throw std::runtime_error("invalid Nunchuk acceleration");
          value.nunchuk.accel[n]=u16(accel);
        }
      }
      if(!machine->ios.bluetooth)throw std::runtime_error("Bluetooth unavailable");
      wii_home_menu_mod_filter(&machine->ios,&value);
      if(value.present && !wii_bluetooth_pair_remote(machine->ios.bluetooth,u32(index)))throw std::runtime_error("Remote pairing failed");
      if(!wii_bluetooth_set_input_indexed(machine->ios.bluetooth,u32(index),&value))throw std::runtime_error("Remote input failed");
      if(index)remote_inputs[index-1]=value;else {*input=value;*input_pending=false;}
      gx->scripted_input=true;return "{\"ok\":true}";
    }
#if WIILLR_LAUNCHER_WINDOW
    if(args[0]=="window" && (args.size()==1 || args.size()==3)) {
      unsigned w=0,h=0;
      if(args.size()==3){w=unsigned(number(args[1],10));h=unsigned(number(args[2],10));}
      if(!wii_launcher_window_extent(gx,&w,&h,args.size()==3))throw std::runtime_error("session window unavailable");
      return "{\"ok\":true,\"width\":"+std::to_string(w)+",\"height\":"+std::to_string(h)+"}";
    }
#endif
    std::string product_result;
    if(product_command(args,product_result))return product_result;
#if WIILLR_PANEL
    if(args[0]=="review" && args.size()==4 && args[1]=="show") {
      if(!review || !preparing || !review_routed || !paused || !machine->fields ||
         probe.queued || probe.count || probe.busy || stop_at)
        throw std::runtime_error("Review scene is not at a clean pause");
      review_field=number(args[2],10);
      review_scanout=number(args[3],16);
      if(!review_field || !review_scanout || review_field!=machine->fields)
        throw std::runtime_error("Review scene field mismatch");
      review_routed=false;
      return "{\"ok\":true}";
    }
#endif
    if(args[0]=="status" && args.size()==1) {
      const auto dsp=machine->dsp.engine?gcn_dsp_engine_stats(machine->dsp.engine):GcnDspEngineStats{};
      return "{\"ok\":true,\"title\":"+std::to_string(gx->title)+",\"cycles\":"+std::to_string(cpu->cycles)+",\"pc\":"+std::to_string(cpu->pc)+
        ",\"fields\":"+std::to_string(machine->fields)+",\"paused\":"+(paused?"true":"false")+
        ",\"halted\":"+(cpu->halted?"true":"false")+",\"gpio_out\":"+std::to_string(machine->gpio_out)+
        ",\"ppc_interpreter\":"+std::to_string(gcn_interpreter_instruction_count())+
        ",\"ppc_misses\":"+std::to_string(gcn_interpreter_unique_miss_count())+",\"dsp_native\":"+std::to_string(dsp.native_instructions)+
        ",\"dsp_interpreter\":"+std::to_string(dsp.interpreter_instructions)+",\"dsp_misses\":"+std::to_string(dsp.misses)+"}";
    }
    if(args[0]=="pause" && args.size()==1) {
      if(!set_paused(true))throw std::runtime_error("audio pause failed");
      stop_at=0;return "{\"ok\":true}";
    }
    if(args[0]=="review" && args.size()==3) {
      const auto volume=number(args[2],10);
      if(!paused || (args[1]!="show" && args[1]!="hide") || volume>100 ||
         !gx->host_review || !gx->host_review(gx->host_input_user,args[1]=="show",u32(volume)))
        throw std::runtime_error("paused review window unavailable");
      gx->scripted_input=args[1]=="hide";
      gx->input_sent=false; /* publish current physical controls on resume */
      return "{\"ok\":true}";
    }
    if(args[0]=="fingerprint" && args.size()==1)return fingerprint();
    if(args[0]=="scheduler" && args.size()==1) {
      const auto& domains=machine->domains;
      std::ostringstream out;
      out << "{\"ok\":true,\"provider\":\"" << (WIILLR_SCHED_DEADLINE?"deadline":"lockstep")
          << "\",\"cap\":" << (WIILLR_SCHED_DEADLINE?WII_MACHINE_EVENT_CAP:64)
          << ",\"poll_period\":" << (WIILLR_SCHED_DEADLINE?WII_MACHINE_POLL_PERIOD:64)
          << ",\"max_event_lateness\":" << machine->domain_max_lateness
          << ",\"failed\":" << (domains.failed?"true":"false")
          << ",\"pacing_sleep_ns\":" << wii_pacing_sleep_ns();
      u64 frame=0,staging=0,layers=0;
      if(gx && wii_gx_output_totals(gx,&frame,&staging,&layers))
        out << ",\"frame_slot_ns\":" << frame << ",\"staging_slot_ns\":" << staging
            << ",\"direct_layers\":" << layers;
      out << ",\"typed_writes\":" << machine->gx_typed_writes
          << ",\"typed_bursts\":" << machine->gx_typed_bursts
          << ",\"empty_gpu\":" << machine->gx_empty_services
          << ",\"clock_advances\":" << machine->clock_advances
          << ",\"clock_cursor\":" << machine->last_cycles
          << ",\"clock_phase\":" << machine->tb_phase
          << ",\"credits\":" << domains.credits << ",\"observations\":" << domains.observations
          << ",\"services\":[";
      for(unsigned i=0;i<GCN_DOMAIN_COUNT;++i)out << (i?",":"") << domains.services[i];
      out << "],\"max_service_intervals\":[";
      for(unsigned i=0;i<GCN_DOMAIN_COUNT;++i)out << (i?",":"") << machine->domain_max_interval[i];
      out << "]}";return out.str();
    }
#if WIILLR_PAGE_COST
    if(args[0]=="cost-pages" && args.size()==1)return wii_native_page_cost();
#endif
    if(args[0]=="cost" && args.size()<=2) {
      const auto limit=args.size()==2?number(args[1],10):120;
      if(!limit || limit>GCN_COST_RING_CAPACITY)throw std::runtime_error("invalid field limit");
      using File=std::unique_ptr<FILE,decltype(&std::fclose)>;
      File file(std::tmpfile(),std::fclose);
      if(!file)throw std::runtime_error("cost query buffer unavailable");
      gcn_cost_write_json(file.get(),u32(limit));
      if(std::ferror(file.get()) || std::fseek(file.get(),0,SEEK_SET))throw std::runtime_error("cost query failed");
      std::string data;
      char buffer[4096];
      while(const auto size=std::fread(buffer,1,sizeof buffer,file.get()))data.append(buffer,size);
      if(std::ferror(file.get()))throw std::runtime_error("cost query failed");
      return "{\"ok\":true,\"cost\":"+data+"}";
    }
    if(args[0]=="clock" && args.size()==2) {
      const auto epoch=number(args[1],10);
      if(!paused || cpu->cycles || epoch>UINT32_MAX)throw std::runtime_error("clock requires a fresh paused boot");
      machine->ios.kd_utc=epoch;
      machine->ios.kd_utc_set=true;
      machine->ios.kd_utc_cycles=UINT64_MAX;
      return "{\"ok\":true}";
    }
#if WIILLR_LAUNCHER_WINDOW
    if(args[0]=="state" && args.size()==2) {
      if(args[1]=="status")return std::string("{\"ok\":true,\"result\":")+std::to_string(gx->state_request?0:gx->state_result)+"}";
      if(!paused || gx->state_request || (args[1]!="save" && args[1]!="load"))
        throw std::runtime_error("pause before save or load");
      gx->state_request=args[1]=="load"?2:1;stop_at=0;
      return "{\"ok\":true,\"queued\":true}";
    }
#endif
    if(args[0]=="until" && args.size()==2) {
      const auto target=number(args[1],10);
      if(target<=cpu->cycles || target-cpu->cycles>50000000000ull)
        throw std::runtime_error("invalid cycle target");
      stop_at=target;
      start_interval();
      if(!set_paused(false))throw std::runtime_error("audio resume failed");
      return "{\"ok\":true}";
    }
    if(args[0]=="run" && args.size()<=2) {
      const auto budget=args.size()==2?number(args[1],10):0;
      if(budget>50000000000ull || budget>UINT64_MAX-cpu->cycles)throw std::runtime_error("invalid cycle budget");
      start_interval();
      if(!set_paused(false))throw std::runtime_error("audio resume failed");
      stop_at=budget?cpu->cycles+budget:0;return "{\"ok\":true}";
    }
    if(args[0]=="quit" && args.size()==1){quit=true;paused=false;return "{\"ok\":true}";}
    if(args[0]=="sync" && args.size()==1) {
      if(!machine->ios.bluetooth || !wii_bluetooth_press_sync(machine->ios.bluetooth))throw std::runtime_error("Bluetooth unavailable");
      return "{\"ok\":true}";
    }
    if((args[0]=="input" || args[0]=="mouse") && (args.size()==2 || args.size()==7)) {
      auto value=*input;const auto buttons=number(args[1],16);if(buttons&~0x9f1fu)throw std::runtime_error("invalid buttons");value.buttons=u16(buttons);
      if(args.size()==7) {
        const auto x=number(args[2],10),y=number(args[3],10),point=number(args[4],10),present=number(args[5],10),pair=number(args[6],10);
        const bool mouse=args[0]=="mouse";
        if(x>(mouse?65535u:1023u) || y>(mouse?65535u:767u) || point>1 || present>1 || pair>1)throw std::runtime_error("invalid pointer/presence");
        const auto camera=mouse?wii_gx_mouse_camera(gx,u16(x),u16(y)):WiiPointerCamera{u16(x),u16(y)};
        value.pointer_x=camera.x;value.pointer_y=camera.y;value.pointing=point;value.present=present;value.pairing=pair;
      }
      *input=value;*input_pending=true;return "{\"ok\":true}";
    }
#if WIILLR_DEVELOPMENT
    if(args[0]=="rso" && args.size()==2) {
      char result[16384];
      if(!paused || !probe.module_sample || !probe.module_sample(unsigned(number(args[1],10)),result,sizeof result))
        throw std::runtime_error("Pause at a valid module slot");
      return result;
    }
#endif
    if(args[0]=="read" && args.size()==3) {
      const auto address=number(args[1],16),size=number(args[2],10);auto* data=memory(address,size);
      return "{\"ok\":true,\"data\":\""+hex(data,size)+"\"}";
    }
    if(args[0]=="write" && args.size()==3) {
      const auto address=number(args[1],16);const auto& value=args[2];
      if(value.size()%2 || value.size()>512)throw std::runtime_error("invalid write extent");memory(address,value.size()/2);
      std::vector<u8> bytes;for(size_t n=0;n<value.size();n+=2)bytes.push_back(u8(number(value.substr(n,2),16)));
      for(size_t n=0;n<bytes.size();n++)mem_write8_cia(cpu,u32(address+n),bytes[n],cpu->pc);return "{\"ok\":true}";
    }
    if(args[0]=="video" && (args.size()==1 || args.size()==3)) {
      std::string result="{\"ok\":true,\"vidim\":"+std::to_string(machine->hollywood.video_regs[0]);
      if(args.size()==3) {
        const auto x=number(args[1],10),y=number(args[2],10);u32 value=0;
        if(!paused || x>=gx->scanout_width || y>=gx->scanout_height || !gx->api ||
           !gx->api->peek(2,u16(x),u16(y),&value))throw std::runtime_error("presented pixel unavailable");
        result+=",\"x\":"+std::to_string(x)+",\"y\":"+std::to_string(y)+",\"argb\":"+std::to_string(value);
      }
      return result+"}";
    }
    if((args[0]=="frame" || args[0]=="copy-frame") && args.size()==1) {
      const bool copy=args[0]=="copy-frame";
      if(copy && (!paused || !gx->api || !gx->api->drain()))throw std::runtime_error("pause before reading a display copy");
      const auto frame=copy?pixels(gx->copy_address,gx->copy_width,gx->copy_height,gx->copy_stride):scanout();
      return "{\"ok\":true,\"width\":"+std::to_string(frame.width)+",\"height\":"+std::to_string(frame.height)+",\"stride\":"+
        std::to_string(frame.stride)+",\"source\":\""+(copy?"completed-display-copy":"vi-scanout")+"\",\"data\":\""+hex(frame.bytes,frame.size)+"\"}";
    }
    if(args[0]=="efb" && args.size()==3) {
      return "{\"ok\":true,\"source\":\"efb\",\"argb\":"+std::to_string(efb_pixel(number(args[1],10),number(args[2],10)))+"}";
    }
    if(args[0]=="settings" && args.size()==1) {
      if(!paused || !gx->host_settings || !gx->host_settings(gx->host_input_user))
        throw std::runtime_error("settings unavailable");
      if(gx->quit){quit=true;paused=false;}
      return "{\"ok\":true}";
    }
    if(args[0]=="window" && args.size()==3) {
      const auto width=number(args[1],10),height=number(args[2],10);
      if(!paused || width>8192 || height>8192 || !gx->presentation ||
         !gx->presentation->resize_window(u32(width),u32(height)))throw std::runtime_error("window unavailable");
      return "{\"ok\":true}";
    }
    if(args[0]=="raster" && args.size()==1) {
      u32 width=0,height=0;
      if(!paused || !gx->resolution || !gx->resolution->raster_size(&width,&height) || !width || !height)
        throw std::runtime_error("raster size unavailable");
      return "{\"ok\":true,\"width\":"+std::to_string(width)+",\"height\":"+std::to_string(height)+"}";
    }
    if(args[0]=="display" && args.size()==1) {
      u32 width=0,height=0;
      if(!paused)throw std::runtime_error("pause before reading the display");
      std::vector<u8> rgba;
      const bool enhanced=capture_display(width,height,rgba,4194304);
      return std::string("{\"ok\":true,\"format\":\"rgba8\",\"source\":\"")+
        (enhanced?"presentation":"vi-scanout")+"\",\"width\":"+std::to_string(width)+",\"height\":"+std::to_string(height)+
        ",\"stride\":"+std::to_string(width*4)+",\"data\":\""+hex(rgba.data(),rgba.size())+"\"}";
    }
    throw std::runtime_error("unknown command or arguments");
  }
  // Guest deadlines and scripted input are checked at their original
  // cadence outside the transport. Don't issue thousands of empty kernel
  // socket reads between operator interactions. Poll the live endpoint
  // every millisecond like the paused loop. Always service a stop, quit,
  // single step or an outstanding response immediately.
  std::chrono::steady_clock::time_point next_transport{};
  void pump() {
    if(!paused && !quit && !diag_server_pending_output(server)) {
      const auto now=std::chrono::steady_clock::now();
      if(now<next_transport)return;
      next_transport=now+std::chrono::milliseconds(1);
    } else {
      next_transport={};
    }
#if WIILLR_PANEL
    if(review)poll_review();
#endif
    if(server && !diag_server_poll(server))throw std::runtime_error("control transport failed");
  }
};
extern "C" WiiControl* wii_control_start(CPUState* cpu,WiiMachine* machine,WiiGx* gx,WiiBluetoothInput* input,bool* pending,
                                        const GcnOverlayModule* native_module) {
#if !WIILLR_DEVELOPMENT
  (void)cpu;(void)machine;(void)gx;(void)input;(void)pending;(void)native_module;
  return nullptr;
#else
  const char* text=std::getenv("WIILLR_CONTROL_PORT");
  if(!text && !std::getenv("RECOMP_REVIEW_ENDPOINT_FILE"))return nullptr;
  auto control=std::make_unique<WiiControl>();
  try {
    if(text) {
      const auto port=WiiControl::number(text,10);if(!port || port>65535)throw std::runtime_error("port");
      control->server=diag_server_create(u16(port));
      if(!control->server || !diag_server_client_limit(control->server,2) ||
         !diag_server_protocol(control->server,1024,64u*1024u*1024u,nullptr,nullptr) ||
         !diag_server_raw_handler(control->server,WiiControl::dispatch,control.get()))
        throw std::runtime_error("listen");
      std::fprintf(stderr,"wiillr loopback control port=%u\n",unsigned(port));
    }
    control->cpu=cpu;control->machine=machine;control->gx=gx;control->input=input;control->input_pending=pending;
    control->native_module=native_module;
    if(std::getenv("WIILLR_CONTROL_PAUSED") && std::string(std::getenv("WIILLR_CONTROL_PAUSED"))=="1" &&
       !control->set_paused(true))return nullptr;
    // Only an explicit extension override applies to every Remote. A
    // launcher motion profile supplies P1's Nunchuk independently.
    const char* extension=std::getenv("WIILLR_REMOTE_EXTENSION");
    for(auto& source:control->remote_inputs) {
      source=*input;source.buttons=0;source.present=false;
      if(!extension || std::string_view(extension)!="nunchuk")source.nunchuk={};
    }
#if WIILLR_PANEL
    if(std::getenv("RECOMP_REVIEW_ENDPOINT_FILE"))control->start_review();
#endif
    return control.release();
  }catch(const std::exception& e){std::fprintf(stderr,"wiillr control: %s\n",e.what());return nullptr;}
#endif
}
static void paused_host_events(WiiControl* control) {
  const auto* api=control->gx->api;if(!api)return;
  if(api->service && !api->service()) {
    control->cpu->halted=true;return;
  }
  /* service retires GPU work; status also dispatches native window events.
   * Keep resizing/close responsive while guest execution and time stay still.
   * Do not run the game's input or field tick from this paused host loop. */
  if(api->status) {
    GcnllrNativeGxStatus status{};api->status(&status);
    if(status.failed)control->cpu->halted=true;
    if(status.quit){control->gx->quit=true;control->quit=true;control->paused=false;}
  }
}
static constexpr u64 control_poll_period=65536u;
extern "C" u64 wii_control_next_poll(const WiiControl* control) {
  return control ? control->last_poll+control_poll_period : UINT64_MAX;
}
extern "C" bool wii_control_poll(WiiControl* control) {
  if(!control)return true;
  if(control->stop_at && control->cpu->cycles>=control->stop_at){
    if(!control->set_paused(true))return false;
    control->stop_at=0;
  }
  if(!control->paused && !control->quit && control->cpu->cycles-control->last_poll<control_poll_period)return true;
  control->last_poll=control->cpu->cycles;
  try{control->pump();}catch(...){control->cpu->halted=true;return true;}
  if(control->quit && control->server && diag_server_pending_output(control->server))return false;
  if(control->paused) {
    paused_host_events(control);
    // A one-millisecond sleep can take an entire Windows timer tick.
    // Keep adjacent inspector reads responsive, then idle normally.
    if(control->server && (diag_server_pending_output(control->server) ||
        std::chrono::steady_clock::now()-control->last_reply<std::chrono::microseconds(300)))
      std::this_thread::yield();
    else std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return !control->paused;
}
extern "C" void wii_control_stop(WiiControl* control){
  if(!control)return;
  delete control;
  const char* path=std::getenv("WIILLR_HITCH_DUMP");
  if(path && *path) {
    FILE* file=fopen(path,"wb");
    const bool written=file && gcn_hitch_dump(file);
    const bool closed=file && fclose(file)==0;
    if(!written || !closed)fprintf(stderr,"Could not save GPU wait diagnostics\n");
  }
}
#if WIILLR_DEVELOPMENT
extern "C" WiiEntryProbe* wii_control_probe(WiiControl* control,bool (*select_entry)(u32)) {
  if(!control || !control->server)return nullptr;
  control->probe.control=control;
  control->probe.select=select_entry;
  return &control->probe;
}
extern "C" bool wii_control_hit(WiiEntryProbe* probe,bool stop,u32 pc,u32 lr,u32 thread,const u32* gpr) {
  WiiControl* control=probe->control;
  control->record_entry(pc,lr,thread,gpr);
  if(!stop)return true;
  control->stop_at=0;
  if(!control->set_paused(true))return false;
  probe->stopped=true;
  while(!wii_control_poll(control) && !control->cpu->halted) {}
  probe->stopped=false;
  return !control->quit && !control->cpu->halted;
}
#endif
extern "C" u64 wii_control_deadline(const WiiControl* control,u64 deadline) {
  return control && control->stop_at?std::min(deadline,control->stop_at):deadline;
}
extern "C" bool wii_control_quit_requested(WiiControl* control){return control && control->quit;}
