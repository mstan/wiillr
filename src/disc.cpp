/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Wii disc images through the pinned recomp-image-core. Containers, partition
 * tables, ticket title keys, decryption and the wrong-key check all belong to
 * the core; this adapter selects the single game partition, reads its TMD for
 * the required IOS and gives the shared drive a plain logical image. */
#include "wiillr/disc.h"
#include "ticket_view.hpp"
#include "wiillr/sha1.hpp"
#include <recomp_image/nintendo_disc.hpp>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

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

fs::path default_cache_root() {
    if(const char* user=std::getenv("WIILLR_USER_DIR"); user && *user)return fs::path(user);
#ifdef _WIN32
    if(const char* local=std::getenv("LOCALAPPDATA"); local && *local)
        return fs::path(local)/"RetroPortingToolKit"/"wiillr";
#else
    if(const char* cache=std::getenv("XDG_CACHE_HOME"); cache && *cache)
        return fs::path(cache)/"RetroPortingToolKit"/"wiillr";
    if(const char* home=std::getenv("HOME"); home && *home)
        return fs::path(home)/".cache"/"RetroPortingToolKit"/"wiillr";
#endif
    fail("No per-user folder is available for the disc cache; set WIILLR_USER_DIR");
}
}

struct WiiDisc {
    std::unique_ptr<NintendoDisc> disc;
    std::string image;
    size_t game=0;
    uint64_t partition=0,user_size=0;
    uint32_t ios=0;
    std::array<uint8_t,0xd8> ticket_view{};
    bool has_view=false;
    std::vector<uint8_t> tmd;
};

extern "C" WiiDisc* wii_disc_open(const char* image,const char* common_key,char* error,size_t capacity) {
    report(error,capacity,"");
    if(!image || !*image){report(error,capacity,"No Wii disc image was given");return nullptr;}
    try {
        auto d=std::make_unique<WiiDisc>();
        d->image=image;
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
        auto& tmd=d->tmd;
        const uint32_t length=be32(header.data()+0x2a4);
        const uint64_t offset=uint64_t(be32(header.data()+0x2a8))*4;
        const uint64_t data=uint64_t(be32(header.data()+0x2b8))*4;
        if(length<0x1e4 || length>0x1e4+0xffff*36 || offset<header.size() || offset+length>data)
            fail("Invalid Wii partition TMD extent");
        tmd.resize(length);
        disc.read_into(game.offset+offset,tmd.data(),tmd.size());
        if(0x1e4u+36u*((uint32_t(tmd[0x1de])<<8)|tmd[0x1df])>length)
            fail("Wii partition TMD content records are truncated");
        if(be32(tmd.data())!=0x10001 || be32(tmd.data()+0x184)!=1 ||
           std::memcmp(tmd.data()+0x18c,header.data()+0x1dc,8))
            fail("Wii partition TMD does not describe its ticket's title on an IOS");
        d->ios=be32(tmd.data()+0x188);
        d->has_view=wii_ticket_view_v0(header.data(),0x2a4,d->ticket_view.data());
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
extern "C" const uint8_t* wii_disc_tmd(const WiiDisc* d,uint32_t* size) {
    if(!d || !size || d->tmd.empty())return nullptr;
    *size=uint32_t(d->tmd.size());
    return d->tmd.data();
}
extern "C" bool wii_disc_ticket_view(const WiiDisc* d,uint8_t* out) {
    if(!d || !d->has_view || !out)return false;
    std::memcpy(out,d->ticket_view.data(),d->ticket_view.size());
    return true;
}
extern "C" uint64_t wii_disc_partition(const WiiDisc* d){return d?d->partition:0;}
extern "C" uint64_t wii_disc_size(const WiiDisc* d){return d?d->disc->size():0;}
extern "C" bool wii_disc_boot_header(WiiDisc* d,void* output,size_t size){return size==0x440 && wii_disc_read(d,0,output,size);}
extern "C" const char* wii_disc_container(const WiiDisc* d){return d?d->disc->container_name():"";}
extern "C" uint64_t wii_disc_absent_bytes(const WiiDisc* d){return d?d->disc->absent_bytes():0;}

extern "C" bool wii_disc_mount_image(WiiDisc* d,const char* cache_root,char* path,size_t path_capacity,
                                     char* error,size_t error_capacity) {
    report(error,error_capacity,"");
    if(!d || !path || !path_capacity){report(error,error_capacity,"No Wii disc is open");return false;}
    try {
        NintendoDisc& disc=*d->disc;
        std::string selected;
        if(disc.container()==NintendoDisc::Container::Plain) {
            selected=d->image;
        } else {
            const fs::path source=fs::absolute(fs::path(d->image));
            const auto modified=fs::last_write_time(source).time_since_epoch().count();
            const std::string identity=source.generic_string()+"\n"+std::to_string(fs::file_size(source))+"\n"+
                std::to_string(modified)+"\n"+std::to_string(disc.size());
            const auto digest=wiillr::sha1(reinterpret_cast<const uint8_t*>(identity.data()),identity.size());
            char name[48];
            for(unsigned i=0;i<20;++i)std::snprintf(name+2*i,3,"%02x",digest[i]);
            const fs::path folder=(cache_root && *cache_root?fs::path(cache_root):default_cache_root())/"disc-cache";
            fs::create_directories(folder);
            const fs::path cached=folder/(std::string(name)+".iso");
            std::error_code ignored;
            if(!(fs::is_regular_file(cached,ignored) && fs::file_size(cached,ignored)==disc.size())) {
                if(disc.absent_bytes())
                    std::fprintf(stderr,"Wii disc: this %s omits %llu bytes of the original disc; they read as zero\n",
                                 disc.container_name(),(unsigned long long)disc.absent_bytes());
                const fs::path pending=folder/(std::string(name)+".partial");
                {
                    FILE* out=std::fopen(pending.string().c_str(),"wb");
                    if(!out)fail("Cannot create the disc cache file in "+folder.string());
                    std::vector<unsigned char> buffer(4u<<20);
                    bool ok=true;
                    try {
                        for(uint64_t at=0;ok && at<disc.size();) {
                            const size_t take=size_t(std::min<uint64_t>(buffer.size(),disc.size()-at));
                            disc.read_into(at,buffer.data(),take);
                            ok=std::fwrite(buffer.data(),1,take,out)==take;
                            at+=take;
                        }
                    } catch(...) {
                        std::fclose(out);fs::remove(pending,ignored);throw;
                    }
                    if(std::fclose(out) || !ok){fs::remove(pending,ignored);fail("Cannot write the disc cache file");}
                }
                fs::remove(cached,ignored);
                fs::rename(pending,cached);
            }
            selected=cached.string();
        }
        if(selected.size()+1>path_capacity)fail("The disc image path is too long");
        std::memcpy(path,selected.c_str(),selected.size()+1);
        return true;
    } catch(const std::exception& failure) {
        report(error,error_capacity,failure.what());
        return false;
    }
}
