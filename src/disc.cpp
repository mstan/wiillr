/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Wii disc images through the pinned recomp-image-core. Containers, partition
 * tables, ticket title keys, decryption and the wrong-key check all belong to
 * the core; this adapter selects the single game partition, reads its TMD for
 * the required IOS and gives the shared drive the original logical bytes. */
#include "wiillr/disc.h"
#include <recomp_image/nintendo_disc.hpp>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>

namespace {
namespace fs = std::filesystem;
using recomp_image::NintendoDisc;

uint32_t be32(const uint8_t* p){return uint32_t(p[0])<<24|uint32_t(p[1])<<16|uint32_t(p[2])<<8|p[3];}
void report(char* error,size_t capacity,const std::string& text) {
    if(!error || !capacity)return;
    const size_t n=std::min(capacity-1,text.size());
    std::memcpy(error,text.data(),n);error[n]=0;
}
[[noreturn]] void fail(const std::string& text){throw std::runtime_error(text);}

/* The player's own common-key file: exactly 16 raw bytes. Never echoed. */
void supply_common_key(NintendoDisc& disc,const char* path) {
    std::array<unsigned char,16> key{};
    FILE* file=std::fopen(path,"rb");
    if(!file)fail("Cannot open the Wii common-key file");
    const bool ok=std::fread(key.data(),1,key.size(),file)==key.size() && std::fgetc(file)==EOF;
    std::fclose(file);
    if(!ok){std::fill(key.begin(),key.end(),0);fail("The Wii common-key file must hold exactly 16 bytes");}
    recomp_image::NintendoKeys keys;
    keys.wii_common[0].set(key.data());
    std::fill(key.begin(),key.end(),0);
    disc.supply_keys(keys);
}

}

struct WiiDisc {
    std::unique_ptr<NintendoDisc> disc;
    size_t game=0;
    uint64_t partition=0,user_size=0;
    uint32_t ios=0;
};

extern "C" WiiDisc* wii_disc_open(const char* image,const char* common_key,char* error,size_t capacity) {
    report(error,capacity,"");
    if(!image || !*image){report(error,capacity,"No Wii disc image was given");return nullptr;}
    try {
        auto d=std::make_unique<WiiDisc>();
        d->disc=std::make_unique<NintendoDisc>(fs::path(image));
        NintendoDisc& disc=*d->disc;
        if(disc.platform()!=NintendoDisc::Platform::Wii)fail("This is a GameCube disc image, not a Wii disc");
        if(common_key && *common_key)supply_common_key(disc,common_key);
        const auto& partitions=disc.wii_partitions();
        size_t found=0;
        for(size_t i=0;i<partitions.size();++i)if(partitions[i].type==0){d->game=i;++found;}
        if(found!=1)fail("Expected exactly one Wii game partition, found "+std::to_string(found));
        const auto& game=partitions[d->game];
        if(!game.decryptable)
            fail(std::string("Keys required: this ")+disc.container_name()+" image's game partition is encrypted with "
                 "Wii common key "+std::to_string(game.common_key_index)+". Supply your own 16-byte common-key "
                 "file after the image.");
        d->partition=game.offset;d->user_size=game.user_size;
        /* The partition header and TMD are stored unencrypted. */
        std::array<uint8_t,0x2c0> header{};
        disc.read_into(game.offset,header.data(),header.size());
        std::array<uint8_t,0x1e4> tmd{};
        if(be32(header.data()+0x2a4)<tmd.size())fail("Wii partition TMD is truncated");
        disc.read_into(game.offset+uint64_t(be32(header.data()+0x2a8))*4,tmd.data(),tmd.size());
        if(be32(tmd.data())!=0x10001 || be32(tmd.data()+0x184)!=1 ||
           std::memcmp(tmd.data()+0x18c,header.data()+0x1dc,8))
            fail("Wii partition TMD does not describe its ticket's title on an IOS");
        d->ios=be32(tmd.data()+0x188);
        /* The first decrypted read applies the core's wrong-key H0 check. */
        std::array<uint8_t,0x440> boot{};
        disc.read_wii_partition(d->game,0,boot.data(),boot.size());
        return d.release();
    } catch(const std::exception& failure) {
        report(error,capacity,failure.what());
        return nullptr;
    }
}
extern "C" bool wii_disc_read(WiiDisc* d,uint64_t offset,void* destination,size_t size){
    if(!d || (!destination && size) || offset>d->user_size || size>d->user_size-offset)return false;
    try {
        d->disc->read_wii_partition(d->game,offset,destination,size);
        return true;
    } catch(const std::exception& failure) {
        std::fprintf(stderr,"Wii disc read failed: %s\n",failure.what());
        return false;
    }
}
extern "C" void wii_disc_close(WiiDisc* d){delete d;}
extern "C" uint32_t wii_disc_ios(const WiiDisc* d){return d?d->ios:0;}
extern "C" uint64_t wii_disc_partition(const WiiDisc* d){return d?d->partition:0;}
extern "C" uint64_t wii_disc_size(const WiiDisc* d){return d?d->disc->size():0;}
extern "C" bool wii_disc_boot_header(WiiDisc* d,void* output,size_t size){return size==0x440 && wii_disc_read(d,0,output,size);}
extern "C" const char* wii_disc_container(const WiiDisc* d){return d?d->disc->container_name():"";}
extern "C" uint64_t wii_disc_absent_bytes(const WiiDisc* d){return d?d->disc->absent_bytes():0;}

extern "C" bool wii_disc_read_raw(void* context,uint64_t offset,void* output,size_t size) {
    auto* d=static_cast<WiiDisc*>(context);
    if(!d || (!output && size))return false;
    try {
        d->disc->read_into(offset,output,size);
        return true;
    } catch(const std::exception& failure) {
        std::fprintf(stderr,"Wii drive read failed: %s\n",failure.what());
        return false;
    }
}
