// Copyright 2010 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
#include "Remote.h"
#include <cmath>
#include <cstdlib>
namespace WiimoteCommon {
#if WIILLR_MOTION_PLUS
// Bound setup diagnostics to control transfers. No report payloads.
static void TraceSetup(u8 report,u8 slave,u16 address,u16 count,u8 result) {
  static const bool enabled=std::getenv("WIILLR_REMOTE_SETUP_TRACE")!=nullptr;
  static thread_local unsigned remaining=160;
  if(enabled && remaining) {
    --remaining;
    std::fprintf(stderr,"[remote-setup] report=%02x device=%02x at=%04x size=%u result=%u\n",
        unsigned(report),unsigned(slave),unsigned(address),unsigned(count),unsigned(result));
  }
}
#endif
NativeRemote::NativeRemote() {
  const u16 lx=0x7f,ly=0x5d,hx=0x380,hy=0x2a2;
  std::array<u8,11> calibration{u8(lx),u8(ly),u8(((ly&0x300)>>2)|((lx&0x300)>>4)|((ly&0x300)>>6)|(hx>>8)),
    u8(hx),u8(ly),u8(hx),u8(hy),u8(((hy&0x300)>>2)|((hx&0x300)>>4)|((hy&0x300)>>6)|(lx>>8)),u8(lx),u8(hy),0};
  auto checksum=[](auto& bytes){u8 sum=0x55;for(size_t n=0;n+1<bytes.size();n++)sum+=bytes[n];bytes.back()=sum;};
  checksum(calibration);std::copy(calibration.begin(),calibration.end(),eeprom.begin());
  std::copy(calibration.begin(),calibration.end(),eeprom.begin()+11);
  std::array<u8,10> accel{0x80,0x80,0x80,0,0x9a,0x9a,0x9a,0,0,0};checksum(accel);
  std::copy(accel.begin(),accel.end(),eeprom.begin()+0x16);std::copy(accel.begin(),accel.end(),eeprom.begin()+0x20);
  EventLinked();
}
void NativeRemote::EventLinked() {
  mode=0x30;leds=0;continuous=false;first_report=true;ir=ir_clock=speaker=mute=rumble=false;
  read_size=0;last_buttons=0;camera.fill(0);speaker_registers.fill(0);
  sound={};
  extension_attached=false;ResetNunchuk();
#if WIILLR_MOTION_PLUS
  ResetMotion();
#endif
}
void NativeRemote::ResetNunchuk() {
  // Physical Nunchuk identity/calibration, following Dolphin's Nunchuk.cpp.
  extension.fill(0);extension_key={};extension_key_dirty=true;
  const u8 id[]={0,0,0xa4,0x20,0,0};std::copy_n(id,6,extension.data()+0xfa);
  const u8 calibration[]={0x80,0x80,0x80,0,0xb3,0xb3,0xb3,0,0xe0,0x20,0x80,0xe0,0x20,0x80};
  std::copy_n(calibration,14,extension.data()+0x20);
  u8 sum=0x55;for(auto byte:calibration)sum+=byte;
  extension[0x2e]=sum;extension[0x2f]=u8(sum+0x55);
}
#if WIILLR_MOTION_PLUS
// Report layout, calibration units and Nunchuk bit placement adapted from
// Dolphin WiimoteEmu/MotionPlus.cpp (GPL-2.0-or-later).
void NativeRemote::ResetMotion() {
  motion.fill(0);passthrough_next=false;attachment_delay=0;
  motion[0xfc]=0xa6;motion[0xfd]=0x20;motion[0xff]=5;
  const u8 calibration[]={0x80,0,0x80,0,0x80,0,0x3c,0,0xc4,0,0x3c,0};
  u32 crc=0xffffffffu;
  for(unsigned base: {0x20u,0x30u}) {
    std::copy_n(calibration,sizeof(calibration),motion.data()+base);
    motion[base+12]=base==0x20?200:45;
    motion[base+13]=base==0x20?0x0b:0xe9;
    for(unsigned i=0;i<14;++i) {
      crc^=motion[base+i];
      for(int bit=0;bit<8;++bit)crc=(crc>>1)^((crc&1)?0xedb88320u:0);
    }
  }
  crc=~crc;
  motion[0x2e]=u8(crc>>24);motion[0x2f]=u8(crc>>16);
  motion[0x3e]=u8(crc>>8);motion[0x3f]=u8(crc);
  std::copy_n(extension.data()+0x20,16,motion.data()+0x40);
}
void NativeRemote::MotionSample() {
  const auto& nc=input.nunchuk;
  const bool pass=nc.attached && motion[0xfe]==5;
  if(pass && passthrough_next) {
    motion[0]=nc.stick_x;motion[1]=nc.stick_y;
    motion[2]=u8(nc.accel[0]>>2);motion[3]=u8(nc.accel[1]>>2);
    motion[4]=u8((nc.accel[2]>>2)|1);
    motion[5]=u8(((~nc.buttons&3)<<2)|((nc.accel[0]&2)<<3)|
                 ((nc.accel[1]&2)<<4)|((nc.accel[2]&6)<<5));
    passthrough_next=false;
    return;
  }
  bool slow[3];
  for(int i=0;i<3;++i) {
    const int rate=input.angular[2-i];
    slow[i]=std::abs(rate)<508;
    int raw=8192+int(std::lround(rate*4352.0/(slow[i]?270:1200)));
    raw=std::clamp(raw,0,16383);
    motion[i]=u8(raw);motion[i+3]=u8((raw>>6)&0xfc);
  }
  motion[3]|=u8((slow[0]<<1)|slow[2]);
  motion[4]|=u8((slow[1]<<1)|nc.attached);
  motion[5]|=2;
  passthrough_next=pass;
}
#endif
void NativeRemote::Status() {
  bool attached=input.nunchuk.attached;
#if WIILLR_MOTION_PLUS
  attached=!attachment_delay && (attached || motion[0xfc]==0xa4);
  if(!extension_attached && motion[0xfc]==0xa4)attached=false;
#endif
#if WIILLR_MOTION_PLUS
  TraceSetup(0x20,motion[0xfc]>>1,mode,attachment_delay,attached);
#endif
  const u8 reply[]={0x20,u8(state.buttons.hex),u8(state.buttons.hex>>8),
    u8((leds<<4)|(attached?2:0)|(speaker?4:0)|(ir?8:0)),0,0,0x69};
  Emit(reply,sizeof reply);
}
u8 NativeRemote::ReadNunchuk(u16 address,u8* data,u16 size) {
  if(u32(address)+size>extension.size())return 8;
    if(address>=0x20 && std::getenv("WIILLR_IOS_TRACE"))std::fprintf(stderr,
      "Nunchuk remote=%u read=%04x size=%u encrypted=%u\n",unsigned(device_index),address,size,unsigned(extension[0xf0]==0xaa));
  const auto& nc=input.nunchuk;
  extension[0]=nc.stick_x;extension[1]=nc.stick_y;
  for(unsigned n=0;n<3;++n)extension[2+n]=u8(nc.accel[n]>>2);
  extension[5]=u8((~nc.buttons&3)|((nc.accel[0]&3)<<2)|((nc.accel[1]&3)<<4)|((nc.accel[2]&3)<<6));
  std::copy_n(extension.data()+address,size,data);
  if(extension[0xf0]==0xaa) {
    if(extension_key_dirty) {
      WiimoteEmu::KeyGen::ExtKeyData key;std::copy_n(extension.data()+0x40,key.size(),key.data());
      extension_key=WiimoteEmu::KeyGen1stParty().GenerateFromExtensionKeyData(key);extension_key_dirty=false;
    }
    extension_key.Encrypt(data,address,size);
  }
  return 0;
}
void NativeRemote::PrepareInput(WiimoteEmu::DesiredWiimoteState* target,SensorBarState bar) {
  target->buttons.hex=input.buttons&ButtonData::BUTTON_MASK;
  std::copy(std::begin(input.accel),std::end(input.accel),target->accel.begin());
  target->pointer_x=input.pointer_x;target->pointer_y=input.pointer_y;
  target->pointing=input.pointing && bar==SensorBarState::Enabled;
}
void NativeRemote::Ack(u8 report,u8 error) {
  const u8 bytes[]={0x22,u8(state.buttons.hex),u8(state.buttons.hex>>8),report,error};Emit(bytes,sizeof bytes);
}
u8 NativeRemote::Read(u8 space,u8 slave,u16 address,u8* data,u16 size) {
  if(!space){if(u32(address)+size>eeprom.size())return 8;std::copy_n(eeprom.data()+address,size,data);return 0;}
  if(space!=1 && space!=2)return 6;
  if(slave==0x50)return 8;
  if(slave==0x58 && ir){for(u16 n=0;n<size;n++)data[n]=camera[u8(address+n)];return 0;}
  if(slave==0x51){for(u16 n=0;n<size;n++)data[n]=speaker_registers[u8(address+n)];return 0;}
#if WIILLR_MOTION_PLUS
  if(slave==(motion[0xfc]>>1)) {
    if(attachment_delay)return 7;
    if(u32(address)+size>motion.size())return 8;
    std::copy_n(motion.data()+address,size,data);
    return 0;
  }
#endif
  if(slave==0x52 && input.nunchuk.attached)return ReadNunchuk(address,data,size);
  return 7; // actual I2C NACK: no extension/MotionPlus device attached
}
u8 NativeRemote::Write(u8 space,u8 slave,u16 address,const u8* data,u16 size) {
  if(!space){if(u32(address)+size>eeprom.size())return 8;std::copy_n(data,size,eeprom.data()+address);return 0;}
  if(space!=1 && space!=2)return 6;
  if(slave==0x50)return 8;
  if(slave==0x58 && ir){for(u16 n=0;n<size;n++)camera[u8(address+n)]=data[n];return 0;}
  if(slave==0x51 && u8(address)!=0){for(u16 n=0;n<size;n++)speaker_registers[u8(address+n)]=data[n];return 0;}
  if(slave==0x51){SpeakerData(data,size);return 0;}
#if WIILLR_MOTION_PLUS
  if(slave==(motion[0xfc]>>1)) {
    if(attachment_delay)return 7;
    if(u32(address)+size>motion.size())return 8;
    if(address==0xfe && size==1 && (data[0]==4 || data[0]==5)) {
      motion[0xfe]=data[0];motion[0xfc]=0xa4;
      passthrough_next=false;
      attachment_delay=3;
    } else if(slave==0x52 && address==0xf0 && size && data[0]==0x55) {
      ResetMotion();attachment_delay=3;
    } else if(slave==0x52 && address==0xfb && size==1 && data[0]==0) {
      // The SDK finishes extension setup here after the attach event.
      // Acknowledge the control write without changing the accessory ID.
      return 0;
    } else if(address<0xfa && u32(address)+size<=0xfa) {
      std::copy_n(data,size,motion.data()+address);
    } else return 7;
    return 0;
  }
#endif
  if(slave==0x52 && input.nunchuk.attached) {
    if(u32(address)+size>extension.size())return 8;
    std::copy_n(data,size,extension.data()+address);
    if(address<0x50 && u32(address)+size>0x40)extension_key_dirty=true;
    return 0;
  }
  return 7;
}
// Adapted from Dolphin's WiimoteEmu/Speaker.cpp. The Yamaha ADPCM
// decoder is based on the FFmpeg Project (copyright 2001-2003).
void NativeRemote::SpeakerData(const u8* data,u32 size) {
  const u32 divisor=speaker_registers[3]|speaker_registers[4]<<8;
  if(!speaker || mute || !size || !divisor)return;
  const u8 format=speaker_registers[2];
  if(format!=0 && format!=0x40)throw std::runtime_error("Unknown Wiimote speaker format "+std::to_string(format));
  const bool pcm=format==0x40;
  const int volume=speaker_registers[5],maximum=std::max(volume,pcm?255:127);
  // The donor mixer uses twice the nominal speaker rate. Carry fractional
  // source time across reports and retain decoder state even at zero gain.
  const u32 clock=pcm?24000000:12000000;
  const u32 period=32000*divisor;
  if(!sound.announced) {
    std::fprintf(stderr,"Wiimote speaker remote=%u format=%02x rate=%u volume=%d\n",
      unsigned(device_index),unsigned(format),clock/divisor,volume);
    sound.announced=true;
  }
  const auto push=[&](int sample) {
    const int next=sample*volume/maximum;
    while(sound.phase<period) {
      const int value=sound.previous+int(int64_t(next-sound.previous)*sound.phase/period);
      // Late or overfull bursts cannot extend latency without bound.
      if(sound.count==sound.pcm.size()){++sound.head;--sound.count;}
      sound.pcm[(sound.head+sound.count++)%sound.pcm.size()]=int16_t(value);
      sound.phase+=clock;
    }
    sound.phase-=period;
    sound.previous=next;
  };
  const auto nibble=[&](u8 code) {
    constexpr int scale[]={230,230,230,230,307,409,512,614};
    const int delta=(2*(code&7)+1)*sound.step/8;
    sound.predictor=std::clamp(sound.predictor+((code&8)?-delta:delta),-32768,32767);
    sound.step=std::clamp((sound.step*scale[code&7])>>8,127,24576);
    push(sound.predictor);
  };
  for(u32 n=0;n<size;++n) {
    if(pcm)push(int8_t(data[n])*256);
    else {nibble(data[n]>>4);nibble(data[n]&15);}
  }
}
u32 NativeRemote::ReadSpeaker(int16_t* mono,u32 frames) {
  frames=std::min(frames,sound.count);
  sound.count-=frames;
  for(u32 n=0;n<frames;++n)mono[n]=sound.pcm[sound.head++%sound.pcm.size()];
  if(frames && !sound.signal_seen) {
    int peak=0;
    for(u32 n=0;n<frames;++n)peak=std::max(peak,std::abs(int(mono[n])));
    if(peak) {
      std::fprintf(stderr,"Wiimote speaker PCM remote=%u frames=%u peak=%d rate=32000\n",
        unsigned(device_index),unsigned(frames),peak);
      sound.signal_seen=true;
    }
  }
  return frames;
}
bool NativeRemote::ReadReply() {
  if(!read_size)return false;
  std::array<u8,22> reply{0x21,u8(state.buttons.hex),u8(state.buttons.hex>>8),0,u8(read_address>>8),u8(read_address)};
  const u16 count=std::min<u16>(16,read_size);
  // EEPROM validates the entire outstanding range, as observed on real remotes.
  u8 error=(!read_space && u32(read_address)+read_size>eeprom.size())?8:Read(read_space,read_slave,read_address,reply.data()+6,count);
#if WIILLR_MOTION_PLUS
  if(read_space)TraceSetup(0x17,read_slave,read_address,count,error);
#endif
  if(error){reply[3]=0xf0|error;read_size=0;}
  else{reply[3]=u8((count-1)<<4);read_address+=count;read_size-=count;}
  Emit(reply.data(),u32(reply.size()));return true;
}
void NativeRemote::InterruptDataOutput(const u8* bytes,u32 size) {
  if(size<2)throw std::runtime_error("Truncated Wiimote output report");
  const u8 report=bytes[0],flags=bytes[1];rumble=flags&1;
  switch(report) {
  case 0x10:return;
  case 0x11:leds=flags>>4;if(flags&2)Ack(report);return;
  case 0x12:
    if(size<3)throw std::runtime_error("Truncated Wiimote report-mode request");
    if(bytes[2]<0x30 || bytes[2]>0x37)throw std::runtime_error("Unimplemented Wiimote input mode");
    if(std::getenv("WIILLR_IOS_TRACE"))std::fprintf(stderr,"Wiimote remote=%u report-mode=%02x nunchuk=%u\n",
      unsigned(device_index),bytes[2],unsigned(input.nunchuk.attached));
    mode=bytes[2];continuous=flags&4;first_report=true;if(flags&2)Ack(report);return;
  case 0x13:ir=flags&4;if(flags&2)Ack(report);return;
  case 0x14:speaker=flags&4;if(!speaker)sound.count=0;if(flags&2)Ack(report);return;
  case 0x19:mute=flags&4;if(mute)sound.count=0;if(flags&2)Ack(report);return;
  case 0x1a:ir_clock=flags&4;if(flags&2)Ack(report);return;
  case 0x15: {
    Status();return;
  }
  case 0x16:
    if(size<6 || !bytes[5] || bytes[5]>16 || size<u32(6+bytes[5]))throw std::runtime_error("Malformed Wiimote memory write");
    {
      const u16 address=u16(bytes[3]<<8|bytes[4]);
      const u8 result=Write((flags>>2)&3,bytes[2]>>1,address,bytes+6,bytes[5]);
#if WIILLR_MOTION_PLUS
      if(flags&12)TraceSetup(report,bytes[2]>>1,address,bytes[5],result);
#endif
      Ack(report,result);return;
    }
  case 0x17:
    if(size<7)throw std::runtime_error("Truncated Wiimote memory read");
    if(read_size){Ack(report,4);return;}
    read_space=(flags>>2)&3;read_slave=bytes[2]>>1;read_address=u16(bytes[3]<<8|bytes[4]);read_size=u16(bytes[5]<<8|bytes[6]);
    ReadReply();return;
  case 0x18: {
    const u32 count=flags>>3;
    if(count>20 || size<2+count)throw std::runtime_error("Malformed Wiimote speaker data");
    if(std::getenv("WIILLR_IOS_TRACE"))std::fprintf(stderr,
      "Wiimote speaker remote=%u bytes=%u enabled=%u muted=%u divisor=%u\n",
      unsigned(device_index),count,unsigned(speaker),unsigned(mute),unsigned(speaker_registers[3]|speaker_registers[4]<<8));
    SpeakerData(bytes+2,count);return;
  }
  default:throw std::runtime_error("Unimplemented Wiimote output report "+std::to_string(report));
  }
}
// Both IR report formats see the same sensor bar. Only an explicit host
// pose tilts it or alters its apparent distance. Preserve the original
// projection for all untitled/level inputs, including scripted reports.
struct IrPoint {int x,y;};
static std::array<IrPoint,2> SensorBar(int x,int y,u8 pose) {
  if(!pose)return {{{std::clamp(x-100,0,1023),y},{std::clamp(x+100,0,1023),y}}};
  const auto step=[](int n){return n<8?n:n-16;};
  const float angle=step(pose>>4)*3.14159265f/14;
  const int radius=100+6*step(pose&15);
  const float c=std::cos(angle),s=std::sin(angle);
  std::array<IrPoint,2> points;
  for(int i=0;i<2;i++) {
    const int dx=x-512+(i?radius:-radius),dy=y-384;
    points[i]={std::clamp(512+int(std::lround(dx*c-dy*s)),0,1023),
               std::clamp(384+int(std::lround(dx*s+dy*c)),0,767)};
  }
  return points;
}
void NativeRemote::Update(const WiimoteEmu::DesiredWiimoteState& desired) {
  state=desired;
  if(ReadReply())return;
  bool attached=input.nunchuk.attached;
#if WIILLR_MOTION_PLUS
  if(attachment_delay){--attachment_delay;attached=false;}
  else if(motion[0xfc]==0xa4)attached=true;
#endif
  if(extension_attached!=attached) {
    extension_attached=attached;Status();return;
  }
  if(!continuous && !first_report && last_buttons==state.buttons.hex && mode==0x30)return;
  first_report=false;last_buttons=state.buttons.hex;
  std::array<u8,22> reply{};reply[0]=mode;reply[1]=u8(state.buttons.hex);reply[2]=u8(state.buttons.hex>>8);u32 count=3;
  if(mode==0x31 || mode==0x33 || mode==0x35 || mode==0x37) {
    reply[1]|=u8((state.accel[0]&3)<<5);reply[2]|=u8(((state.accel[1]>>1)&1)<<5)|u8(((state.accel[2]>>1)&1)<<6);
    for(unsigned n=0;n<3;n++)reply[3+n]=u8(state.accel[n]>>2);count=6;
  }
  if(mode==0x33) {
    std::fill(reply.begin()+6,reply.begin()+18,0xff);
    if(state.pointing && ir && ir_clock && camera[0x30]==8 && camera[0x33]==3) {
      const auto dots=SensorBar(state.pointer_x,state.pointer_y,input.ir_pose);
      for(unsigned n=0;n<2;n++) {
        const auto [x,y]=dots[n];
        reply[6+n*3]=u8(x);reply[7+n*3]=u8(y);reply[8+n*3]=u8(((x>>8)&3)<<4|((y>>8)&3)<<6|5);
      }
    }
    count=18;
  }
  if(mode==0x36 || mode==0x37) {
    // Basic IR: two ten-bit points packed into each five-byte group.
    std::fill_n(reply.data()+count,10,0xff);
    if(state.pointing && ir && ir_clock && camera[0x30]==8 && camera[0x33]==1) {
      const auto dots=SensorBar(state.pointer_x,state.pointer_y,input.ir_pose);
      const auto [x0,y0]=dots[0];const auto [x1,y1]=dots[1];
      reply[count]=u8(x0);reply[count+1]=u8(y0);
      reply[count+2]=u8(((x0>>8)&3)<<4|((y0>>8)&3)<<6|((x1>>8)&3)|((y1>>8)&3)<<2);
      reply[count+3]=u8(x1);reply[count+4]=u8(y1);
    }
    count+=10;
  }
  if(mode==0x32 || mode>=0x34) {
    const u32 bytes=mode==0x32?8:22-count;
    std::fill_n(reply.data()+count,bytes,0xff);
#if WIILLR_MOTION_PLUS
    if(attached && motion[0xfc]==0xa4) {
      MotionSample();
      std::copy_n(motion.data(),bytes,reply.data()+count);
    } else
#endif
    if(attached && ReadNunchuk(0,reply.data()+count,u16(bytes)))
      throw std::runtime_error("Nunchuk report read failed");
    count+=bytes;
  }
  Emit(reply.data(),count);
}
}
