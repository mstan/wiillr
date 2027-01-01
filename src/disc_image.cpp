/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Developer inspection of an original Wii disc image through recomp-image-core.
 *
 *   wiillr-disc-image describe IMAGE
 *   wiillr-disc-image inspect IMAGE [COMMON-KEY] [--module FST-PATH]... [--extract NEW-DIRECTORY]
 *   wiillr-disc-image hash IMAGE [COMMON-KEY]
 *
 * describe reads container metadata only and needs no key. inspect lists the
 * game partition's files and executables; --extract writes those executables
 * into a new private directory with inspection.json. hash streams the game
 * partition's decrypted user data through wiillr's disc reader and prints its
 * SHA-1, for comparing containers of one disc. WIA and RVZ need no key; other
 * containers need the player's own 16-byte common-key file. The image is never
 * written and no key or title key is printed. */
#include "wiillr/disc.h"
#include "wiillr/sha1.hpp"
#include <recomp_image/nintendo_disc.hpp>
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
namespace fs = std::filesystem;
using recomp_image::NintendoDisc;

uint32_t be32(const uint8_t* p){return uint32_t(p[0])<<24|uint32_t(p[1])<<16|uint32_t(p[2])<<8|p[3];}
[[noreturn]] void fail(const std::string& text){throw std::runtime_error(text);}

std::string json_text(const std::string& value) {
    std::string out;
    for(const unsigned char c:value) {
        if(c=='"' || c=='\\'){out+='\\';out+=char(c);}
        else if(c>=0x20 && c<0x7f)out+=char(c);
        else {char escaped[8];std::snprintf(escaped,sizeof escaped,"\\u%04x",c);out+=escaped;}
    }
    return out;
}
std::string hex(const uint8_t* bytes,size_t size) {
    std::string out;char pair[3];
    for(size_t i=0;i<size;++i){std::snprintf(pair,sizeof pair,"%02x",bytes[i]);out+=pair;}
    return out;
}

/* Streaming SHA-1 over wiillr's shared compression function. */
struct Sha1 {
    std::array<uint32_t,5> h{0x67452301,0xefcdab89,0x98badcfe,0x10325476,0xc3d2e1f0};
    std::array<uint8_t,64> pending{};
    size_t used=0;uint64_t total=0;
    void update(const uint8_t* data,size_t size) {
        total+=size;
        while(size) {
            const size_t take=std::min(size,pending.size()-used);
            std::memcpy(pending.data()+used,data,take);used+=take;data+=take;size-=take;
            if(used==pending.size()){wiillr::sha1_compress(h,pending.data());used=0;}
        }
    }
    std::string finish() {
        const uint64_t bits=total*8;
        const uint8_t one=0x80;update(&one,1);
        const uint8_t zero=0;
        while(used!=56)update(&zero,1);
        uint8_t length[8];
        for(unsigned i=0;i<8;++i)length[i]=uint8_t(bits>>(56-8*i));
        update(length,8);
        uint8_t digest[20];
        for(unsigned i=0;i<20;++i)digest[i]=uint8_t(h[i/4]>>(24-8*(i%4)));
        return hex(digest,20);
    }
};

struct Opened {
    std::unique_ptr<NintendoDisc> metadata;  // container-level reads only
    WiiDisc* disc=nullptr;                    // wiillr's decrypted game-partition reader
    ~Opened(){wii_disc_close(disc);}
};
void open_game(Opened& opened,const char* image,const char* key) {
    char error[512];
    opened.disc=wii_disc_open(image,key,error,sizeof error);
    if(!opened.disc)fail(error);
    opened.metadata=std::make_unique<NintendoDisc>(fs::path(image));
}
std::vector<uint8_t> read_game(WiiDisc* disc,uint64_t offset,uint64_t size) {
    if(size>0x5800000)fail("Requested game-partition read is too large");
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    if(size && !wii_disc_read(disc,offset,bytes.data(),bytes.size()))fail("Read outside the decrypted game partition");
    return bytes;
}

struct File {std::string path;uint64_t offset=0,size=0;};
bool reserved(const std::string& name) {
    std::string stem=name.substr(0,name.find('.'));
    for(auto& c:stem)c=char(std::toupper((unsigned char)c));
    while(!stem.empty() && stem.back()==' ')stem.pop_back();
    static const char* const names[]={"CON","PRN","AUX","NUL"};
    for(const char* n:names)if(stem==n)return true;
    return stem.size()==4 && (!stem.compare(0,3,"COM") || !stem.compare(0,3,"LPT")) && stem[3]>='1' && stem[3]<='9';
}
std::vector<File> files(WiiDisc* disc,const std::vector<uint8_t>& boot,uint64_t partition_size) {
    const uint64_t offset=uint64_t(be32(boot.data()+0x424))*4,size=uint64_t(be32(boot.data()+0x428))*4;
    if(size<12 || size>32u*1024*1024)fail("Invalid FST size");
    const auto fst=read_game(disc,offset,size);
    const uint32_t count=be32(fst.data()+8);
    if(fst[0]!=1 || count<1 || uint64_t(count)*12>size)fail("Invalid FST root");
    const size_t strings=size_t(count)*12;
    struct Level {std::string prefix;uint32_t end,index;};
    std::vector<Level> stack{{"",count,0}};
    std::vector<File> result;std::set<std::string> seen;
    for(uint32_t index=1;index<count;++index) {
        while(!stack.empty() && index>=stack.back().end)stack.pop_back();
        const uint8_t* entry=fst.data()+size_t(index)*12;
        const uint32_t word=be32(entry),start=be32(entry+4),length=be32(entry+8);
        const size_t name_at=strings+(word&0xffffff);
        if(stack.empty() || name_at>=fst.size())fail("Invalid FST entry");
        const auto* begin=fst.data()+name_at;
        const auto* end=static_cast<const uint8_t*>(std::memchr(begin,0,fst.size()-name_at));
        if(!end)fail("Invalid FST entry");
        const std::string name(reinterpret_cast<const char*>(begin),size_t(end-begin));
        if(name.empty() || name=="." || name==".." || name.find_first_of("/\\:")!=std::string::npos ||
           name.back()=='.' || name.back()==' ' || reserved(name) ||
           std::any_of(name.begin(),name.end(),[](char c){return (unsigned char)c<32 || c==0x7f;}))
            fail("Unsafe FST name");
        const std::string path=stack.back().prefix+name;
        if(word>>24==1) {
            if(!(index<length && length<=stack.back().end) || start!=stack.back().index)fail("Invalid FST directory");
            stack.push_back({path+"/",length,index});
        } else if(word>>24==0) {
            if(uint64_t(start)*4+length>partition_size)fail("FST file outside partition");
            std::string folded=path;
            for(auto& c:folded)c=char(std::tolower((unsigned char)c));
            if(!seen.insert(folded).second)fail("Duplicate FST file paths");
            result.push_back({path,uint64_t(start)*4,length});
        } else {
            fail("Unknown FST entry type");
        }
    }
    return result;
}
/* An SDK DOL's extent is the end of its furthest section. */
std::vector<uint8_t> dol(WiiDisc* disc,uint64_t offset,const uint64_t* stored) {
    const auto header=read_game(disc,offset,0x100);
    uint64_t extent=0;
    for(unsigned i=0;i<18;++i) {
        const uint32_t start=be32(header.data()+i*4),length=be32(header.data()+0x90+i*4);
        if(!length)continue;
        if(start<0x100)fail("DOL section overlaps header");
        extent=std::max<uint64_t>(extent,uint64_t(start)+length);
    }
    if(extent<0x100 || extent>0x5800000 || (stored && extent>*stored))fail("Invalid DOL extent");
    return read_game(disc,offset,stored?*stored:extent);
}

int describe(const char* image) {
    NintendoDisc disc{fs::path(image)};
    std::printf("{\"container\":\"%s\",\"platform\":\"%s\",\"disc_id\":\"%s\",\"disc_size\":%llu,"
                "\"source_size\":%llu,\"absent_bytes\":%llu,\"partitions\":[",
                disc.container_name(),disc.platform()==NintendoDisc::Platform::Wii?"wii":"gamecube",
                json_text(disc.game_id()).c_str(),(unsigned long long)disc.size(),
                (unsigned long long)disc.source_size(),(unsigned long long)disc.absent_bytes());
    const auto& partitions=disc.wii_partitions();
    for(size_t i=0;i<partitions.size();++i) {
        const auto& p=partitions[i];
        std::printf("%s{\"offset\":%llu,\"type\":%u,\"title_id\":\"%s\",\"common_key_index\":%u,"
                    "\"data_offset\":%llu,\"data_size\":%llu,\"keys_required\":%s}",i?",":"",
                    (unsigned long long)p.offset,p.type,json_text(p.title_id).c_str(),p.common_key_index,
                    (unsigned long long)p.data_offset,(unsigned long long)p.user_size,p.decryptable?"false":"true");
    }
    std::printf("]}\n");
    return 0;
}

int inspect(const char* image,const char* key,const char* extract,const std::vector<std::string>& modules) {
    Opened opened;open_game(opened,image,key);
    WiiDisc* disc=opened.disc;NintendoDisc& metadata=*opened.metadata;
    const auto& game=[&]()->const NintendoDisc::WiiPartition& {
        for(const auto& p:metadata.wii_partitions())if(p.offset==wii_disc_partition(disc))return p;
        fail("Game partition is missing");
    }();
    std::array<uint8_t,0x2c0> header{};metadata.read_into(game.offset,header.data(),header.size());
    std::array<uint8_t,0x1e4> tmd{};metadata.read_into(game.offset+uint64_t(be32(header.data()+0x2a8))*4,tmd.data(),tmd.size());
    const auto boot=read_game(disc,0,0x440);
    const auto loader_header=read_game(disc,0x2440,0x20);
    const uint64_t loader_size=0x20ull+be32(loader_header.data()+0x14)+be32(loader_header.data()+0x18);
    const auto loader=read_game(disc,0x2440,loader_size);
    Sha1 loader_sha;loader_sha.update(loader.data(),loader.size());
    char loader_entry[16];std::snprintf(loader_entry,sizeof loader_entry,"%08x",be32(loader.data()+0x10));
    const auto listing=files(disc,boot,game.user_size);
    std::vector<File> executables{{"sys/main.dol",uint64_t(be32(boot.data()+0x420))*4,0}};
    for(const auto& f:listing) {
        std::string lower=f.path;for(auto& c:lower)c=char(std::tolower((unsigned char)c));
        if(lower.size()>=4 && !lower.compare(lower.size()-4,4,".dol"))executables.push_back(f);
    }
    if(extract && !fs::create_directory(fs::path(extract)))fail("The extraction directory must be new");
    if(extract) {
        // Preserve the two SDK loader stages as one original input.
        const auto path=fs::path(extract)/"apploader.img";
        FILE* file=std::fopen(path.string().c_str(),"wb");
        if(!file)fail("Cannot create private loader input");
        const auto written=std::fwrite(loader.data(),1,loader.size(),file);
        if(std::fclose(file) || written!=loader.size())fail("Cannot write private loader input");
    }
    // The developer recipe names exact FST paths. Never use a disc path as
    // an output filename for these inputs.
    for(size_t i=0;i<modules.size();++i) {
        const auto it=std::find_if(listing.begin(),listing.end(),[&](const File& f){return f.path==modules[i];});
        if(!extract || it==listing.end() || !it->size || it->size>64u*1024*1024)
            fail("Missing or invalid declared module "+modules[i]);
        const auto data=read_game(disc,it->offset,it->size);
        const auto path=fs::path(extract)/("module-"+std::to_string(i)+".bin");
        FILE* file=std::fopen(path.string().c_str(),"wb");
        if(!file)fail("Cannot create private module input");
        const auto written=std::fwrite(data.data(),1,data.size(),file);
        if(std::fclose(file) || written!=data.size())fail("Cannot write private module input");
    }
    std::string report="{\n  \"schema\": 2,\n  \"disc_id\": \""+json_text(metadata.game_id())+"\",\n  \"revision\": "+
        std::to_string(metadata.disc_version())+",\n  \"disc_number\": "+std::to_string(metadata.disc_number())+
        ",\n  \"apploader\": {\"offset\": 9280, \"size\": "+std::to_string(loader_size)+
        ", \"entry\": \""+loader_entry+"\", \"sha1\": \""+loader_sha.finish()+"\"}"+",\n  \"container\": \""+wii_disc_container(disc)+"\",\n  \"disc_size\": "+
        std::to_string(metadata.size())+",\n  \"absent_bytes\": "+std::to_string(metadata.absent_bytes())+
        ",\n  \"partitions\": [";
    bool first=true;
    for(const auto& p:metadata.wii_partitions()) {
        report+=std::string(first?"":",")+"{\"offset\": "+std::to_string(p.offset)+", \"type\": "+std::to_string(p.type)+"}";
        first=false;
    }
    report+="],\n  \"game_partition\": "+std::to_string(game.offset)+",\n  \"data_offset\": "+std::to_string(game.data_offset)+
        ",\n  \"data_size\": "+std::to_string(game.user_size)+",\n  \"title_id\": \""+hex(header.data()+0x1dc,8)+
        "\",\n  \"ios\": \""+hex(tmd.data()+0x184,8)+"\",\n  \"group_id\": "+
        std::to_string(unsigned(tmd[0x198])<<8|tmd[0x199])+",\n  \"executables\": [";
    first=true;
    for(const auto& item:executables) {
        const auto data=dol(disc,item.offset,item.size?&item.size:nullptr);
        Sha1 sha;sha.update(data.data(),data.size());
        char entry[16];std::snprintf(entry,sizeof entry,"%08x",be32(data.data()+0xe0));
        report+=std::string(first?"":",")+"\n    {\"path\": \""+json_text(item.path)+"\", \"offset\": "+std::to_string(item.offset)+
            ", \"size\": "+std::to_string(data.size())+", \"sha1\": \""+sha.finish()+"\", \"entry\": \""+entry+"\"}";
        first=false;
        if(extract) {
            const fs::path destination=fs::path(extract)/fs::path(item.path);
            fs::create_directories(destination.parent_path());
            FILE* out=std::fopen(destination.string().c_str(),"wb");
            if(!out || std::fwrite(data.data(),1,data.size(),out)!=data.size() || std::fclose(out)) {
                fail("Cannot write the extracted executable "+item.path);
            }
        }
    }
    std::string summary=report+"\n  ],\n  \"integrity\": \"first-cluster H0 checked by recomp-image-core; signatures/H1-H3 not verified\"\n}\n";
    report+="\n  ],\n  \"files\": [";
    first=true;
    for(const auto& f:listing) {
        report+=std::string(first?"":",")+"\n    {\"path\": \""+json_text(f.path)+"\", \"offset\": "+std::to_string(f.offset)+
            ", \"size\": "+std::to_string(f.size)+"}";
        first=false;
    }
    report+="\n  ],\n  \"integrity\": \"first-cluster H0 checked by recomp-image-core; signatures/H1-H3 not verified\"\n}\n";
    if(extract) {
        const fs::path destination=fs::path(extract)/"inspection.json";
        FILE* out=std::fopen(destination.string().c_str(),"wb");
        if(!out || std::fwrite(report.data(),1,report.size(),out)!=report.size() || std::fclose(out))
            fail("Cannot write inspection.json");
    }
    std::fputs(summary.c_str(),stdout);
    return 0;
}

int hash(const char* image,const char* key) {
    Opened opened;open_game(opened,image,key);
    WiiDisc* disc=opened.disc;
    uint64_t size=0;
    for(const auto& p:opened.metadata->wii_partitions())if(p.offset==wii_disc_partition(disc))size=p.user_size;
    Sha1 sha;std::vector<uint8_t> buffer(4u<<20);
    for(uint64_t at=0;at<size;) {
        const size_t take=size_t(std::min<uint64_t>(buffer.size(),size-at));
        if(!wii_disc_read(disc,at,buffer.data(),take))fail("Game partition read failed");
        sha.update(buffer.data(),take);at+=take;
    }
    std::printf("{\"container\":\"%s\",\"disc_size\":%llu,\"absent_bytes\":%llu,\"ios\":%u,"
                "\"game_partition\":%llu,\"game_bytes\":%llu,\"game_sha1\":\"%s\"}\n",
                wii_disc_container(disc),(unsigned long long)wii_disc_size(disc),
                (unsigned long long)wii_disc_absent_bytes(disc),wii_disc_ios(disc),
                (unsigned long long)wii_disc_partition(disc),(unsigned long long)size,sha.finish().c_str());
    return 0;
}

int usage() {
    std::fprintf(stderr,"usage: wiillr-disc-image describe IMAGE\n"
                        "       wiillr-disc-image inspect IMAGE [COMMON-KEY] [--module FST-PATH]... [--extract NEW-DIRECTORY]\n"
                        "       wiillr-disc-image hash IMAGE [COMMON-KEY]\n");
    return 2;
}
}

int main(int argc,char** argv) {
    try {
        if(argc<3)return usage();
        const std::string command=argv[1];
        if(command=="describe" && argc==3)return describe(argv[2]);
        if(command=="hash" && (argc==3 || argc==4))return hash(argv[2],argc==4?argv[3]:nullptr);
        if(command=="inspect") {
            const char* extract=nullptr;
            if(argc>=5 && !std::strcmp(argv[argc-2],"--extract")){extract=argv[argc-1];argc-=2;}
            std::vector<std::string> modules;
            while(argc>=5 && !std::strcmp(argv[argc-2],"--module")){
                modules.insert(modules.begin(),argv[argc-1]);argc-=2;
            }
            if(argc==3 || argc==4)return inspect(argv[2],argc==4?argv[3]:nullptr,extract,modules);
        }
    } catch(const std::exception& failure) {
        std::fprintf(stderr,"%s\n",failure.what());
        return 1;
    }
    return usage();
}
