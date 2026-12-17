/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Wii disc reader over recomp-image-core with independent synthetic fixtures:
 * a plain encrypted ISO and the same disc in a GCZ container. Synthetic keys
 * only; never a retail disc or console key. */
#include "wiillr/disc.h"
extern "C" {
#include "wiillr/boot.h"
}
#include <recomp_image/nintendo_disc.hpp>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>
#define CHECK(x) do{if(!(x)){std::fprintf(stderr,"line %u: %s\n",__LINE__,#x);return 1;}}while(0)
namespace fs = std::filesystem;
namespace {
constexpr uint32_t kPayload=0x7c00,kPartition=0x50000,kBase=0x70000;
void word(std::vector<uint8_t>& d,size_t at,uint32_t v){d[at]=uint8_t(v>>24);d[at+1]=uint8_t(v>>16);d[at+2]=uint8_t(v>>8);d[at+3]=uint8_t(v);}
void quad(std::vector<uint8_t>& d,size_t at,uint64_t v){word(d,at,uint32_t(v>>32));word(d,at+4,uint32_t(v));}
void half(std::vector<uint8_t>& d,size_t at,uint16_t v){d[at]=uint8_t(v>>8);d[at+1]=uint8_t(v);}
void le32(std::vector<uint8_t>& d,size_t at,uint32_t v){for(unsigned i=0;i<4;++i)d[at+i]=uint8_t(v>>(8*i));}
void le64(std::vector<uint8_t>& d,size_t at,uint64_t v){for(unsigned i=0;i<8;++i)d[at+i]=uint8_t(v>>(8*i));}
uint32_t adler32(const uint8_t* p,size_t n){uint32_t a=1,b=0;for(size_t i=0;i<n;++i){a=(a+p[i])%65521;b=(b+a)%65521;}return b<<16|a;}
void write(const fs::path& path,const std::vector<uint8_t>& bytes){std::ofstream(path,std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()),std::streamsize(bytes.size()));}
std::vector<uint8_t> load(const fs::path& path){std::ifstream in(path,std::ios::binary);return {std::istreambuf_iterator<char>(in),{}};}

/* Same layout as the earlier pycryptodome fixture: one IOS35 game partition
 * at 0x50000, three clusters, an FST with game.dol, title key under a
 * synthetic common key. */
std::vector<uint8_t> payload() {
    std::vector<uint8_t> p(3*kPayload);
    for(size_t i=0;i<p.size();++i)p[i]=uint8_t(i%251);
    std::fill(p.begin(),p.begin()+0x440,0);
    std::memcpy(p.data(),"TEST01",6);
    word(p,0x420,0x1000/4);word(p,0x424,0x500/4);word(p,0x428,40/4);
    std::fill(p.begin()+0x500,p.begin()+0x528,0);
    word(p,0x500,0x01000000);word(p,0x504,0);word(p,0x508,2);
    word(p,0x50c,0);word(p,0x510,0x1000/4);word(p,0x514,0x120);
    std::memcpy(p.data()+0x518,"game.dol",9);
    std::fill(p.begin()+0x1000,p.begin()+0x1120,0);
    word(p,0x1000,0x100);word(p,0x1048,0x80004000);word(p,0x1090,0x20);word(p,0x10e0,0x80004000);
    return p;
}
std::vector<uint8_t> image(const std::array<uint8_t,16>& common,const std::vector<uint8_t>& data) {
    const std::array<uint8_t,16> title_key={16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31};
    const uint8_t title[8]={0,1,0,0,'T','E','S','T'};
    std::vector<uint8_t> d(kBase+3*0x8000);
    std::memcpy(d.data(),"TEST01",6);word(d,0x18,0x5d1c9ea3);
    word(d,0x40000,1);word(d,0x40004,0x40020/4);word(d,0x40020,kPartition/4);
    std::memcpy(d.data()+kPartition+0x1dc,title,8);
    std::array<uint8_t,16> iv{};std::memcpy(iv.data(),title,8);
    recomp_image::NintendoAes128(common.data()).cbc_encrypt(iv.data(),title_key.data(),d.data()+kPartition+0x1bf,16);
    word(d,kPartition+0x2a4,0x208);word(d,kPartition+0x2a8,0x2c0/4);
    word(d,kPartition+0x2b8,0x20000/4);word(d,kPartition+0x2bc,3*0x8000/4);
    const size_t tmd=kPartition+0x2c0;
    word(d,tmd,0x10001);quad(d,tmd+0x184,0x100000023ull);std::memcpy(d.data()+tmd+0x18c,title,8);
    half(d,tmd+0x1dc,1);half(d,tmd+0x1de,1);
    const recomp_image::NintendoAes128 aes(title_key.data());
    for(unsigned c=0;c<3;++c) {
        std::vector<uint8_t> hashes(0x400);
        for(unsigned b=0;b<31;++b)recomp_image::nintendo_sha1(data.data()+c*kPayload+b*0x400,0x400,hashes.data()+b*20);
        uint8_t* cluster=d.data()+kBase+c*0x8000;
        const std::array<uint8_t,16> zero{};
        aes.cbc_encrypt(zero.data(),hashes.data(),cluster,0x400);
        aes.cbc_encrypt(cluster+0x3d0,data.data()+c*kPayload,cluster+0x400,kPayload);
    }
    return d;
}
/* Every block stored uncompressed (pointer bit 63). */
std::vector<uint8_t> gcz(const std::vector<uint8_t>& disc) {
    const uint32_t block=0x8000,blocks=uint32_t((disc.size()+block-1)/block);
    std::vector<uint8_t> g(32+size_t(blocks)*12+disc.size());
    le32(g,0,0xb10bc001);le32(g,4,1);le64(g,8,disc.size());le64(g,16,disc.size());le32(g,24,block);le32(g,28,blocks);
    for(uint32_t i=0;i<blocks;++i) {
        le64(g,32+8*size_t(i),(uint64_t(1)<<63)|uint64_t(i)*block);
        le32(g,32+8*size_t(blocks)+4*size_t(i),adler32(disc.data()+size_t(i)*block,block));
    }
    std::memcpy(g.data()+32+size_t(blocks)*12,disc.data(),disc.size());
    return g;
}
int reader(const fs::path& path,const fs::path& key,const std::vector<uint8_t>& data,const char* container) {
    char error[512];
    WiiDisc* disc=wii_disc_open(path.string().c_str(),key.string().c_str(),error,sizeof error);
    if(!disc)std::fprintf(stderr,"%s\n",error);
    CHECK(disc);
    CHECK(!std::strcmp(wii_disc_container(disc),container));
    CHECK(wii_disc_ios(disc)==35 && wii_disc_partition(disc)==kPartition && wii_disc_absent_bytes(disc)==0);
    std::array<uint8_t,64> bytes{};
    CHECK(wii_disc_read(disc,kPayload-16,bytes.data(),bytes.size()));
    CHECK(!std::memcmp(bytes.data(),data.data()+kPayload-16,bytes.size()));
    CHECK(!wii_disc_read(disc,UINT64_MAX,bytes.data(),1));
    CHECK(!wii_disc_read(disc,3*kPayload,bytes.data(),1));
    CPUState cpu;CHECK(cpu_init(&cpu) && cpu_alloc_mem2(&cpu,WII_MEM2_SIZE));
    CHECK(wii_native_ios_boot_memory(&cpu,35) && wii_disc_boot_memory(&cpu,disc));
    const auto fst=read_be32(cpu.ram+0x38);
    CHECK(fst==read_be32(cpu.ram+0x34) && fst==read_be32(cpu.ram+0x3110));
    CHECK(read_be32(cpu.ram+(fst&0x1fffffffu))==0x01000000);
    CHECK(read_be32(cpu.ram+0x3198)==kPartition/4 && cpu.ram[0x319c]==0x80);
    CHECK(read_be32(cpu.ram+0x3188)==0x00230e18);
    CHECK(wii_native_ios_boot_memory(&cpu,37) && !wii_disc_boot_memory(&cpu,disc));
    cpu_free(&cpu);
    wii_disc_close(disc);
    return 0;
}
}

int main(int argc,char** argv) {
    CHECK(argc==2);
    const fs::path root=fs::path(argv[1])/"disc-reader";
    fs::remove_all(root);fs::create_directories(root);
    std::array<uint8_t,16> common{};for(unsigned i=0;i<16;++i)common[i]=uint8_t(i);
    const auto data=payload();
    const auto plain=image(common,data);
    const fs::path iso=root/"fixture.iso",gcz_path=root/"fixture.gcz",key=root/"fixture.key",wrong=root/"wrong.key";
    write(iso,plain);write(gcz_path,gcz(plain));
    write(key,std::vector<uint8_t>(common.begin(),common.end()));write(wrong,std::vector<uint8_t>(16));
    CHECK(!reader(iso,key,data,"wii-iso"));
    CHECK(!reader(gcz_path,key,data,"gcz"));

    char error[512];
    /* No key: container reads still work, the game partition reports the key. */
    CHECK(!wii_disc_open(iso.string().c_str(),nullptr,error,sizeof error));
    CHECK(std::strstr(error,"Keys required") && std::strstr(error,"Wii common key 0"));
    /* A wrong key fails the core's H0 check without revealing any key. */
    CHECK(!wii_disc_open(iso.string().c_str(),wrong.string().c_str(),error,sizeof error));
    CHECK(std::strstr(error,"H0"));
    /* A key file of any other size is refused. */
    write(wrong,std::vector<uint8_t>(17));
    CHECK(!wii_disc_open(iso.string().c_str(),wrong.string().c_str(),error,sizeof error));
    CHECK(std::strstr(error,"16 bytes"));
    /* Corrupted first-cluster data is rejected at open. */
    auto damaged=plain;damaged[kBase+0x400]^=1;
    const fs::path bad=root/"damaged.iso";write(bad,damaged);
    CHECK(!wii_disc_open(bad.string().c_str(),key.string().c_str(),error,sizeof error));
    /* A GameCube image is not a Wii disc. */
    std::vector<uint8_t> gc(0x440);std::memcpy(gc.data(),"GTST01",6);gc[0x1c]=0xc2;gc[0x1d]=0x33;gc[0x1e]=0x9f;gc[0x1f]=0x3d;
    const fs::path cube=root/"cube.iso";write(cube,gc);
    CHECK(!wii_disc_open(cube.string().c_str(),key.string().c_str(),error,sizeof error));

    /* The shared drive mounts a plain ISO in place and a GCZ once, expanded. */
    WiiDisc* disc=wii_disc_open(iso.string().c_str(),key.string().c_str(),error,sizeof error);CHECK(disc);
    char mount[4096];
    CHECK(wii_disc_mount_image(disc,(root/"user").string().c_str(),mount,sizeof mount,error,sizeof error));
    CHECK(mount==iso.string());
    wii_disc_close(disc);
    CHECK(!fs::exists(root/"user"/"disc-cache") || fs::is_empty(root/"user"/"disc-cache"));
    disc=wii_disc_open(gcz_path.string().c_str(),key.string().c_str(),error,sizeof error);CHECK(disc);
    CHECK(wii_disc_mount_image(disc,(root/"user").string().c_str(),mount,sizeof mount,error,sizeof error));
    const fs::path cached=mount;
    CHECK(cached.parent_path()==root/"user"/"disc-cache" && load(cached)==plain);
    const auto stamp=fs::last_write_time(cached);
    char again[4096];
    CHECK(wii_disc_mount_image(disc,(root/"user").string().c_str(),again,sizeof again,error,sizeof error));
    CHECK(!std::strcmp(mount,again) && fs::last_write_time(cached)==stamp);
    wii_disc_close(disc);
    std::size_t entries=0;for(const auto& e:fs::directory_iterator(root/"user"/"disc-cache")){(void)e;++entries;}
    CHECK(entries==1);
    fs::remove_all(root);
    return 0;
}
