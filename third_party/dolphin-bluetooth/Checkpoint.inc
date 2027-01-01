// SPDX-License-Identifier: GPL-2.0-or-later
// Persist protocol state, recreating endpoint callbacks and controller links.
// Pairing records stay in the mounted profile.
struct WiiBtState {
  u8* p;size_t left;bool load;
  template<class... T> void fields(T&... values) {
    auto field=[&](auto& v) {
      using V=std::remove_reference_t<decltype(v)>;
      static_assert(std::is_trivially_copyable_v<V> && !std::is_pointer_v<V>);
      if(sizeof v>left)throw std::length_error("Bluetooth checkpoint");
      if(load)std::memcpy(&v,p,sizeof v);else std::memcpy(p,&v,sizeof v);
      left-=sizeof v;p+=sizeof v;
    };
    (field(values),...);
  }
  template<class Seq> void sequence(Seq& seq) {
    u32 n=seq.size();fields(n);
    if(n>4096 || n>left/sizeof(typename Seq::value_type))throw std::length_error("Bluetooth queue");
    if(load)seq.resize(n);
    for(auto& v:seq)fields(v);
  }
  template<class Map> void table(Map& map) {
    u32 n=map.size();fields(n);
    if(n>256)throw std::length_error("Bluetooth table");
    auto value=[&](auto& v) {
      if constexpr(std::is_same_v<typename Map::mapped_type,std::vector<u8>>)sequence(v);
      else fields(v);
    };
    if(load) {
      map.clear();
      while(n--){u16 k;fields(k);value(map[k]);}
    } else for(auto& [key,v]:map){u16 k=key;fields(k);value(v);}
  }
  void device(IOS::HLE::BluetoothEmuDevice& d) {
    for(unsigned i=0;i<d.input_sources.size();i++) {
      auto& src=d.input_sources[i];
      u8 active=src && d.m_wiimotes[i]->IsSourceValid();fields(active);
      if(!active)continue;
      WiiBluetoothInput input{};
      if(!load)input=src->input;
      fields(input);
      if(load){input.present=true;d.SetInput(i,input);}
      auto& s=*src;
#if WIILLR_MOTION_PLUS
      fields(s.motion,s.passthrough_next,s.attachment_delay);
#endif
      fields(s.state,s.eeprom,s.camera,s.speaker_registers,s.sound,s.extension,
             s.extension_attached,s.read_address,s.read_size,s.last_buttons,s.read_space,
             s.read_slave,s.mode,s.leds,s.continuous,s.first_report,s.ir,s.ir_clock,s.speaker,s.mute,s.rumble);
      if(load)s.extension_key_dirty=true;
      // head is monotonic. The speaker uses modulo only at the sample access.
      if(s.sound.count>s.sound.pcm.size())throw std::length_error("Remote PCM");
    }
    for(auto& w:d.m_wiimotes)if(w) {
      fields(w->m_pairing,w->m_baseband_state,w->m_hid_state,w->m_bd,w->m_connection_request_counter);
      table(w->m_channels);
    }
    fields(d.m_scan_enable,d.m_packet_count,d.m_last_ticks,d.m_report_start,
           d.m_pair_remote,d.m_pair_sync_sent,d.m_input_pairing);
    table(d.controller_config);table(d.link_settings);
    sequence(d.m_kernel.completions);sequence(d.m_acl_pool.m_queue);sequence(d.m_event_queue);
    for(auto& event:d.m_event_queue)if(event.size>sizeof event.buffer)throw std::length_error("HCI");
    for(auto& packet:d.m_acl_pool.m_queue)if(packet.size>sizeof packet.data)throw std::length_error("ACL");
    auto endpoint=[&](auto& ep) {
      u8 present=!!ep;fields(present);
      if(load)ep.reset();
      if(!present)return;
      if(load)ep=std::make_unique<IOS::HLE::USB::V0Message>(d.m_kernel,IOS::HLE::Request{},0,0);
      fields(ep->ios_request,ep->data_address,ep->length,ep->endpoint);
    };
    endpoint(d.m_hci_endpoint);endpoint(d.m_acl_endpoint);
  }
};
extern "C" size_t wii_bt_checkpoint(WiiBluetooth* bt,u8* data,size_t size,bool load) {
  try {
    WiiBtState state{data,size,load};state.device(bt->device);
    return size-state.left;
  } catch(const std::exception& e) {std::fprintf(stderr,"controller state: %s\n",e.what());return 0;}
}
