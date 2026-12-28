// SPDX-License-Identifier: GPL-3.0-or-later
// Inside WiiControl. Capture a bounded history, never a streaming log.
WiiEntryProbe probe{};
struct EntryEvent {
  u64 fields;
  u32 pc,lr,thread,sp,args[8],words[8],valid;
};
static constexpr unsigned history=256;
EntryEvent entries[history]{};
u64 recorded=0;

void record_entry(u32 pc,u32 lr,u32 thread,const u32* gpr) {
  auto& e=entries[recorded++%history];
  e.fields=machine->fields;e.pc=pc;e.lr=lr;e.thread=thread;e.sp=gpr[1];e.valid=0;
  for(unsigned i=0;i<8;++i) {
    const u32 addr=e.args[i]=gpr[3+i];
    // RAM only. Unmapped or MMIO arguments must have no read side effects.
    if((addr>>29)!=4 || (addr&3))continue;
    const u32 offset=addr-0x80000000u;
    if(offset>=cpu->ram_size && offset-0x10000000u>=cpu->mem2_size)continue;
    if(machine->gx_user && wii_gx_output_pending(machine->gx_user,addr&~4095u,4096u))continue;
    u32 available=0;
    const auto* p=gcn_mem_resolve(cpu,addr,&available);
    if(p && available>=4){e.words[i]=read_be32(p);e.valid|=1u<<i;}
  }
}

std::string probe_command(const std::vector<std::string>& args) {
  if(!probe.select || args.size()<2)throw std::runtime_error("native inspection unavailable");
  auto value=[&](size_t i){
    auto v=number(args.at(i),0);
    if(v>UINT32_MAX)throw std::runtime_error("invalid word");
    return u32(v);
  };
  if(args[1]=="video" && args.size()==2 && paused && gx->api) {
    // A function entry can precede the first render of a new scene.
    // Track real display copies separately from VI and interpolation.
    GcnllrNativeGxStatus graphics{};
    if(!gx->api->drain())throw std::runtime_error("drain failed");
    gx->api->status(&graphics);
    if(graphics.failed)throw std::runtime_error("graphics failed");
    std::ostringstream out;
    out << "{\"ok\":true,\"fields\":" << machine->fields << ",\"copies\":" << graphics.display_copies
        << ",\"draws\":" << graphics.draws << ",\"vi\":" << gx->scanout_address << "}";
    return out.str();
  }
  if(args[1]=="read" && args.size()==2) {
    const u64 first=recorded>history?recorded-history:0;
    std::ostringstream out;
    out << "{\"ok\":true,\"dropped\":" << first << ",\"stopped\":" << (probe.stopped?"true":"false")
        << ",\"result\":" << (probe.returned?std::to_string(probe.result):"null") << ",\"events\":[";
    for(u64 n=first;n<recorded;++n) {
      const auto& e=entries[n%history];
      out << (n==first?"":",") << "{\"pc\":" << e.pc << ",\"lr\":" << e.lr << ",\"thread\":" << e.thread
          << ",\"sp\":" << e.sp << ",\"fields\":" << e.fields << ",\"args\":[";
      for(unsigned i=0;i<8;++i)out << (i?",":"") << e.args[i];
      out << "],\"words\":[";
      for(unsigned i=0;i<8;++i)out << (i?",":"") << ((e.valid>>i)&1?std::to_string(e.words[i]):"null");
      out << "]}";
    }
    out << "]}";recorded=0;
    return out.str();
  }
  if(!paused || probe.busy)throw std::runtime_error("pause required");
  if(args[1]=="clear" && args.size()==2) {
    probe.count=probe.queued=0;recorded=0;probe.returned=false;
  } else if((args[1]=="watch" || args[1]=="break") && (args.size()==3 || args.size()==4)) {
    WiiEntryPoint point{value(2),args.size()==4?value(3):0,args[1]=="break"};
    if(probe.count>=32 || !probe.select(point.pc))throw std::runtime_error("unavailable entry");
    probe.points[probe.count++]=point;
  } else if(args[1]=="call" && probe.stopped && args.size()>=3 && args.size()<=11) {
    WiiEntryCall call{};call.pc=value(2);
    for(size_t i=3;i<args.size();++i)call.args[i-3]=value(i);
    if(probe.queued>=8 || !probe.select(call.pc))throw std::runtime_error("unavailable call");
    probe.calls[probe.queued++]=call;probe.returned=false;
  } else throw std::runtime_error("invalid probe request");
  return "{\"ok\":true}";
}
