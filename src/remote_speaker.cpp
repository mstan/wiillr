// SPDX-License-Identifier: GPL-3.0-or-later
// A Remote belongs to the assigned physical pad. Never send sound to
// another controller of the same model, or change the system default.
#include "wiillr/audio_host.h"
#include "remote_speaker.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#if WIILLR_HOST_AUDIO_SDL3 && defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <devpkey.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <SDL3/SDL.h>
#include <string>
#include <vector>
#include <memory>
#endif

namespace {
bool fallback=true;
struct Speaker {
    uint32_t pad{};
    uint64_t system{},hardware{},discarded{};
#if WIILLR_HOST_AUDIO_SDL3 && defined(_WIN32)
    SDL_AudioStream* stream{};
    SDL_AudioDeviceID endpoint{};
    uint64_t retry{};
    bool dualsense{};
    void close();
    bool send(const int16_t* mono,uint32_t frames);
#endif
};
std::array<Speaker,4> speakers;
bool logged_mix=false;

#if WIILLR_HOST_AUDIO_SDL3 && defined(_WIN32)
struct ComScope {
    HRESULT hr=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
    ~ComScope(){if(SUCCEEDED(hr))CoUninitialize();}
};
struct Release {
    template<class T> void operator()(T* p)const {p->Release();}
};
struct Value {
    PROPVARIANT v{};
    ~Value(){PropVariantClear(&v);}
};
bool pad_container(SDL_Gamepad* pad,GUID& container) {
    const char* path=SDL_GetGamepadPath(pad);
    wchar_t wide[1024],instance[MAX_DEVICE_ID_LEN];
    if(!path || !MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,path,-1,wide,1024))return false;
    DEVPROPTYPE type{};
    ULONG size=sizeof instance;
    if(CM_Get_Device_Interface_PropertyW(wide,&DEVPKEY_Device_InstanceId,&type,
        reinterpret_cast<BYTE*>(instance),&size,0)!=CR_SUCCESS || type!=DEVPROP_TYPE_STRING)return false;
    DEVINST dev{};
    if(CM_Locate_DevNodeW(&dev,instance,CM_LOCATE_DEVNODE_NORMAL)!=CR_SUCCESS)return false;
    size=sizeof container;
    return CM_Get_DevNode_PropertyW(dev,&DEVPKEY_Device_ContainerId,&type,
        reinterpret_cast<BYTE*>(&container),&size,0)==CR_SUCCESS &&
        type==DEVPROP_TYPE_GUID && !IsEqualGUID(container,GUID{});
}

SDL_AudioDeviceID find_speaker(SDL_Gamepad* pad,bool dualsense) {
    GUID container{};
    if(!pad_container(pad,container))return 0;
    ComScope com;
    if(FAILED(com.hr) && com.hr!=RPC_E_CHANGED_MODE)return 0;
    IMMDeviceEnumerator* raw{};
    if(FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator),nullptr,CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&raw))))return 0;
    std::unique_ptr<IMMDeviceEnumerator,Release> devices(raw);
    IMMDeviceCollection* list{};
    if(FAILED(devices->EnumAudioEndpoints(eRender,DEVICE_STATE_ACTIVE,&list)))return 0;
    std::unique_ptr<IMMDeviceCollection,Release> endpoints(list);
    UINT count=0;
    if(FAILED(list->GetCount(&count)))return 0;
    // SDL3 exposes device names but not WASAPI endpoint IDs. Require the
    // container match AND an unambiguous name on both sides of the bridge.
    std::string target;
    std::vector<std::string> names;
    for(UINT i=0;i<count;++i) {
        IMMDevice* device{};
        if(FAILED(list->Item(i,&device)))continue;
        std::unique_ptr<IMMDevice,Release> hold(device);
        IPropertyStore* store{};
        if(FAILED(device->OpenPropertyStore(STGM_READ,&store)))continue;
        std::unique_ptr<IPropertyStore,Release> props(store);
        Value id,name,form;
        char text[1024];
        if(FAILED(store->GetValue(PKEY_Device_FriendlyName,&name.v)) || name.v.vt!=VT_LPWSTR ||
           !WideCharToMultiByte(CP_UTF8,0,name.v.pwszVal,-1,text,sizeof text,nullptr,nullptr))continue;
        names.emplace_back(text);
        if(FAILED(store->GetValue(PKEY_Device_ContainerId,&id.v)) || id.v.vt!=VT_CLSID ||
           !id.v.puuid || !IsEqualGUID(*id.v.puuid,container))continue;
        if(!dualsense && (FAILED(store->GetValue(PKEY_AudioEndpoint_FormFactor,&form.v)) ||
           form.v.vt!=VT_UI4 || form.v.ulVal!=Speakers))continue;
        if(!target.empty())return 0;
        target=text;
    }
    if(target.empty() || std::count(names.begin(),names.end(),target)!=1)return 0;
    int n=0;
    auto* ids=SDL_GetAudioPlaybackDevices(&n);
    SDL_AudioDeviceID found=0;
    for(int i=0;ids && i<n;++i) {
        const char* name=SDL_GetAudioDeviceName(ids[i]);
        if(name && target==name) {
            if(found){found=0;break;}
            found=ids[i];
        }
    }
    SDL_free(ids);
    return found;
}

// USB DualSense uses the front right channel for its internal speaker.
// Leave the two actuator channels silent and do not touch mic or motors.
bool route_dualsense(SDL_Gamepad* pad,bool enable) {
    uint8_t effect[47]{};
    effect[0]=enable?0xa0:0x80; // enable output selection and optional speaker gain
    effect[5]=enable?0x50:0;
    effect[7]=enable?0x30:0;
    return SDL_SendGamepadEffect(pad,effect,sizeof effect);
}
void Speaker::close() {
    if(!stream)return;
    SDL_DestroyAudioStream(stream);
    if(dualsense)if(auto* controller=SDL_GetGamepadFromID(pad))route_dualsense(controller,false);
    stream=nullptr;endpoint=0;
}
bool Speaker::send(const int16_t* mono,uint32_t frames) {
    if(!pad || frames>128)return false;
    const auto now=SDL_GetTicks();
    if(!stream) {
        if(now<retry)return false;
        retry=now+3000;
        auto* controller=SDL_GetGamepadFromID(pad);
        const char* driver=SDL_GetCurrentAudioDriver();
        if(!controller || !driver || SDL_strcasecmp(driver,"wasapi"))return false;
        const auto product=SDL_GetGamepadProduct(controller);
        dualsense=SDL_GetGamepadVendor(controller)==0x054c && (product==0x0ce6 || product==0x0df2);
        if(dualsense && SDL_GetGamepadConnectionState(controller)==SDL_JOYSTICK_CONNECTION_WIRELESS)return false;
        endpoint=find_speaker(controller,dualsense);
        SDL_AudioSpec native{};
        if(!endpoint || !SDL_GetAudioDeviceFormat(endpoint,&native,nullptr) ||
           (dualsense && native.channels!=4))return false;
        const SDL_AudioSpec spec{SDL_AUDIO_S16,dualsense?4:1,32000};
        stream=SDL_OpenAudioDeviceStream(endpoint,&spec,nullptr,nullptr);
        if(!stream)return false;
        if(!SDL_ResumeAudioStreamDevice(stream) || (dualsense && !route_dualsense(controller,true))) {
            SDL_DestroyAudioStream(stream);stream=nullptr;return false;
        }
    }
    const int channels=dualsense?4:1;
    const int pending=SDL_GetAudioStreamQueued(stream);
    if(pending<0 || !SDL_GetAudioDeviceName(endpoint)) {close();return false;}
    if(pending>32000*channels*2/16)SDL_ClearAudioStream(stream);
    int16_t quad[128*4]{};
    if(dualsense)for(unsigned i=0;i<frames;++i)quad[i*4+1]=mono[i];
    if(!SDL_PutAudioStreamData(stream,dualsense?quad:mono,int(frames)*channels*2)) {
        close();return false;
    }
    return true;
}
#endif
}

extern "C" void wii_audio_remote_fallback(bool allowed) {fallback=allowed;}
extern "C" void wii_audio_remote_pad(uint32_t index,uint32_t id) {
    if(index>=speakers.size())return;
    auto& out=speakers[index];
    if(id==out.pad)return;
#if WIILLR_HOST_AUDIO_SDL3 && defined(_WIN32)
    out.close();
    out.retry=0;
#endif
    out.pad=id;
}
void wii_speaker_mix(WiiBluetooth* bluetooth,int16_t* pcm,uint32_t frames,uint32_t gain) {
    if(!bluetooth || !frames || frames>128)return;
    int32_t mixed[128]{};
    bool any=false;
    for(unsigned i=0;i<speakers.size();++i) {
        auto& out=speakers[i];
        int16_t mono[128];
        const auto n=wii_bluetooth_read_speaker(bluetooth,i,mono,frames);
        if(!n)continue;
        if(!gain){out.discarded+=n;continue;}
#if WIILLR_HOST_AUDIO_SDL3 && defined(_WIN32)
        if(out.pad) {
            int16_t scaled[128];
            for(unsigned j=0;j<n;++j)scaled[j]=int16_t(int32_t(mono[j])*int(gain)/100);
            if(out.send(scaled,n)){out.hardware+=n;continue;}
        }
#endif
        if(!fallback){out.discarded+=n;continue;}
        // The main bridge applies volume once, after the mix.
        if(!out.system)std::fprintf(stderr,"[remote-audio] Remote %u using game audio (%u frames)\n",i+1,n);
        out.system+=n;any=true;
        for(unsigned j=0;j<n;++j)mixed[j]+=mono[j];
    }
    if(any)for(unsigned j=0;j<frames*2;++j) {
        const int32_t before=pcm[j];
        pcm[j]=int16_t(std::clamp(before+mixed[j/2],-32768,32767));
        if(!logged_mix && pcm[j]!=before) {
            std::fprintf(stderr,"[remote-audio] First nonzero change to game mix, gain=%u%%\n",gain);
            logged_mix=true;
        }
    }
}
void wii_speaker_pause(bool paused) {
#if WIILLR_HOST_AUDIO_SDL3 && defined(_WIN32)
    for(auto& speaker:speakers)if(speaker.stream) {
        if(paused)SDL_ClearAudioStream(speaker.stream);
        if(!(paused?SDL_PauseAudioStreamDevice(speaker.stream):SDL_ResumeAudioStreamDevice(speaker.stream)))
            speaker.close();
    }
#else
    (void)paused;
#endif
}
void wii_speaker_close() {
    logged_mix=false;
    for(unsigned i=0;i<speakers.size();++i) {
        auto& out=speakers[i];
        if(out.system || out.hardware || out.discarded)
            std::fprintf(stderr,"[remote-audio] Remote %u game=%llu controller=%llu muted=%llu\n",i+1,
                (unsigned long long)out.system,(unsigned long long)out.hardware,(unsigned long long)out.discarded);
        wii_audio_remote_pad(i,0);
        out={};
    }
}
