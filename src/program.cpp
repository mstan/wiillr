/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "wiillr/program.h"
#include "wiillr/sha1.hpp"
#include <recomp_persistence/sha256.hpp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <vector>

namespace {
struct OriginalProgram {
    uint64_t title;const char* boot_sha1;uint32_t index;bool lz11;
    const char* content_sha1;const char* decoded_sha256;uint32_t entry;
};
constexpr OriginalProgram programs[]={
#ifdef WIILLR_ORIGINAL_PROGRAMS
#include WIILLR_ORIGINAL_PROGRAMS
#endif
    {} // Also permits reference/tool builds without a consumer table.
};
bool matches(const uint8_t* data,size_t size,const char* expected) {
    const auto hash=wiillr::sha1(data,size);char text[41];
    for(unsigned n=0;n<20;n++)std::snprintf(text+2*n,3,"%02x",unsigned(hash[n]));
    return !std::strcmp(text,expected);
}
std::vector<uint8_t> decode_lz11(const uint8_t* data,size_t size) {
    size_t at=0;
    auto take=[&]() {if(at==size)throw std::runtime_error("Truncated original program");return uint32_t(data[at++]);};
    if(take()!=0x11)throw std::runtime_error("Original program compression differs");
    uint32_t length=take();length|=take()<<8;length|=take()<<16;
    if(!length){length=take();length|=take()<<8;length|=take()<<16;length|=take()<<24;}
    if(!length || length>64*1024*1024)throw std::runtime_error("Original program size exceeds Wii RAM");
    std::vector<uint8_t> result;result.reserve(length);
    while(result.size()<length) {
        const auto flags=take();
        for(int bit=7;bit>=0 && result.size()<length;--bit) {
            if(!(flags&(1u<<bit))){result.push_back(uint8_t(take()));continue;}
            const auto first=take(),second=take(),prefix=first>>4;
            uint32_t count,distance;
            if(prefix==0) {count=((first&15)<<4)+(second>>4)+0x11;distance=((second&15)<<8)|take();}
            else if(prefix==1) {
                const auto third=take(),fourth=take();
                count=((first&15)<<12)+(second<<4)+(third>>4)+0x111;
                distance=((third&15)<<8)|fourth;
            } else {count=prefix+1;distance=((first&15)<<8)|second;}
            ++distance;
            if(distance>result.size() || count>length-result.size())throw std::runtime_error("Invalid original program back-reference");
            while(count--)result.push_back(result[result.size()-distance]);
        }
    }
    return result;
}
}
extern "C" bool wii_program_declared(void) {
    for(const auto& program:programs)if(program.title)return true;
    return false;
}
extern "C" bool wii_program_prepare(WiiFs* fs,WiiTitleLaunch* launch,bool* direct) {
    if(!launch || !launch->image || !direct)return false;*direct=false;
    try {
        for(const auto& program:programs) {
            if(!program.title || program.title!=launch->title)continue;
            if(!matches(launch->image,launch->size,program.boot_sha1))throw std::runtime_error("Original channel boot differs");
            uint8_t* raw=nullptr;uint32_t size=0;
            if(!wii_es_read_verified_content(fs,launch->title,program.index,&raw,&size))throw std::runtime_error("Original channel program is missing or damaged");
            std::unique_ptr<uint8_t,decltype(&std::free)> original(raw,&std::free);
            if(!matches(raw,size,program.content_sha1))throw std::runtime_error("Unsupported original channel program");
            const auto decoded=program.lz11?decode_lz11(raw,size):std::vector<uint8_t>(raw,raw+size);
            if(decoded.size()<0x100 || retro::runner::sha256_hex(decoded.data(),decoded.size())!=program.decoded_sha256)throw std::runtime_error("Decoded original program differs from compiled code");
            const auto* p=decoded.data()+0xe0;
            const auto entry=uint32_t(p[0])<<24|uint32_t(p[1])<<16|uint32_t(p[2])<<8|p[3];
            if(entry!=program.entry)throw std::runtime_error("Original program entry differs");
            auto* owned=static_cast<uint8_t*>(std::malloc(decoded.size()));if(!owned)throw std::bad_alloc();
            std::memcpy(owned,decoded.data(),decoded.size());
            std::free(launch->image);launch->image=owned;launch->size=uint32_t(decoded.size());*direct=true;
            std::printf("{\"original_program\":\"%016llx\",\"content_index\":%u,\"entry\":%u,\"host_prepared\":true}\n",
                (unsigned long long)launch->title,program.index,entry);
            return true;
        }
        return true;
    }catch(const std::exception& error){std::fprintf(stderr,"Cannot prepare the original game: %s\n",error.what());return false;}
}
