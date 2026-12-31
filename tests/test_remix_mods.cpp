// SPDX-License-Identifier: GPL-3.0-or-later
// Visual Remix through the real engine mod catalog (native/mod_catalog.cpp on
// recomp-mod-core): an installed data-only package, the player's switch, the
// commit and the activation. Built twice: with the adapter and the public
// sample core, and without the adapter, where the same enabled package must be
// refused instead of ignored.
#include "wiillr/mod_catalog.h"
#include <recomp_mod.h>
#if WIILLR_VISUAL_REMIX
#include "wiillr/remix.h"
#endif
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>
namespace fs=std::filesystem;

static int failures;
#define CHECK(x) do {if(!(x)){++failures;std::cout<<"FAIL "<<__LINE__<<": " #x<<std::endl;}}while(0)

static std::string log_path;
static std::string stderr_text() {
    std::fflush(stderr);
    std::ifstream in(log_path,std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in),{});
}
static size_t count_of(const std::string& text,const std::string& what) {
    size_t n=0;
    for(size_t at=text.find(what);at!=std::string::npos;at=text.find(what,at+1))++n;
    return n;
}
static void write(const fs::path& path,const std::string& bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream(path,std::ios::binary)<<bytes;
}
static std::string read(const fs::path& path) {
    std::ifstream in(path,std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in),{});
}

static const char Game[]="example-game-us";
static const char Package[]="example.visual-remix";
static const char Feature[]="visual-remix";

int main(int argc,char** argv) {
    if(argc!=2)return 2;
#if WIILLR_VISUAL_REMIX
    const fs::path root=fs::path(argv[1])/"wii-remix-mods";
#else
    const fs::path root=fs::path(argv[1])/"wii-remix-mods-absent";
#endif
    fs::remove_all(root);fs::create_directories(root);
    log_path=(root/"stderr.txt").string();
    if(!std::freopen(log_path.c_str(),"w",stderr))return 2;

    // A synthetic original image and a package that targets exactly it.
    const std::string original(4096,'\x5a');
    const fs::path image=root/"original.bin";
    write(image,original);
    unsigned char digest[32];
    CHECK(rmod_sha256_bytes(original.data(),original.size(),digest));
    std::string sha;
    for(unsigned char byte:digest){char hex[3];std::snprintf(hex,sizeof hex,"%02x",byte);sha+=hex;}
    const fs::path package=root/"mods"/"packages"/Package/"1.0.0";
    write(package/"manifest.toml",std::string(
        "format_version = 1\nid = \"")+Package+"\"\nversion = \"1.0.0\"\n"
        "name = \"Example Visual Remix\"\nauthor = \"wiillr tests\"\nlicense = \"MIT\"\n"
        "description = \"Public data-only sample remix.\"\n\n"
        "[[target]]\ngame_id = \""+Game+"\"\nrom_sha256 = \""+sha+"\"\n\n"
        "[[feature]]\nid = \""+Feature+"\"\nname = \"Visual Remix\"\ngroup = \"Display\"\n"
        "default_enabled = false\ndescription = \"Sample remix.\"\n\n"
        "[[plugin]]\nfeature = \""+Feature+"\"\nid = \"wiillr.visual_remix\"\n");
    write(package/"remix.json",read(fs::path(WII_REMIX_TEST_EXAMPLES)/"sample-remix-pack"/"remix.json"));

    CHECK(wii_mod_catalog_open(root.string().c_str(),Game,digest,false));
    const RecompLauncherCModProvider* mods=wii_mod_catalog_provider(nullptr,false);
    const auto enabled=[&]{
        RecompLauncherCModFeature feature{};
        for(int i=0;i<mods->feature_count(mods->ctx);++i)
            if(mods->feature_get(mods->ctx,i,&feature) && !std::strcmp(feature.package_id,Package) &&
               !std::strcmp(feature.id,Feature))return feature.enabled?1:0;
        return -1;
    };
    // Installed and switched off: the catalog lists it, nothing else happens.
    CHECK(enabled()==0);
    CHECK(mods->commit(mods->ctx,image.string().c_str()));
    CHECK(wii_mod_catalog_activate());
    CHECK(!count_of(stderr_text(),"remix"));
#if WIILLR_VISUAL_REMIX
    static unsigned char picture[32*8*2];
    std::memset(picture,0x60,sizeof picture);
    const auto remixed=[&]{const uint8_t* shown=nullptr;
        return wii_remix_scanout(picture,32,8,64,0,false,&shown)==WII_REMIX_REPLACED && shown;};
    CHECK(!wii_remix_active() && !remixed());

    // Switched on by the player, committed, activated: the remix is live.
    CHECK(mods->feature_enable(mods->ctx,Package,Feature,1));
    CHECK(enabled()==1);
    CHECK(mods->commit(mods->ctx,image.string().c_str()));
    CHECK(wii_mod_catalog_activate());
    CHECK(wii_remix_active());
    CHECK(remixed());
    // The running choice stays through a later catalog window.
    CHECK(wii_mod_catalog_open(root.string().c_str(),Game,digest,false));
    mods=wii_mod_catalog_provider(nullptr,true);
    CHECK(enabled()==1 && wii_remix_active());

    // Switched off again: the next activation drops it.
    CHECK(mods->feature_enable(mods->ctx,Package,Feature,0));
    CHECK(mods->commit(mods->ctx,image.string().c_str()));
    CHECK(wii_mod_catalog_activate());
    CHECK(!wii_remix_active() && !remixed());

    // A remix that names another game fails closed with one line, and an
    // activation with nothing committed leaves no remix behind.
    CHECK(mods->feature_enable(mods->ctx,Package,Feature,1));
    CHECK(mods->commit(mods->ctx,image.string().c_str()));
    CHECK(wii_mod_catalog_activate() && wii_remix_active());
    CHECK(wii_mod_catalog_open(root.string().c_str(),Game,digest,false));
    CHECK(!wii_mod_catalog_activate());
    CHECK(!wii_remix_active());
    std::string json=read(package/"remix.json");
    const auto id=json.find(Game);
    CHECK(id!=std::string::npos);
    if(id!=std::string::npos)json.replace(id,std::strlen(Game),"another-game");
    write(package/"remix.json",json);
    mods=wii_mod_catalog_provider(nullptr,false);
    const size_t lines=count_of(stderr_text(),"[wiillr_remix] ");
    CHECK(mods->commit(mods->ctx,image.string().c_str()));
    CHECK(wii_mod_catalog_activate());
    CHECK(!wii_remix_active() && !remixed());
    CHECK(count_of(stderr_text(),"[wiillr_remix] ")==lines+1);
    CHECK(count_of(stderr_text(),"[wiillr_remix] package disabled: ")==1);
    wii_remix_shutdown();
#else
    // This executable has no adapter. Turning the package on must not be
    // accepted silently: the selection cannot be committed.
    (void)mods->feature_enable(mods->ctx,Package,Feature,1);
    CHECK(!mods->commit(mods->ctx,image.string().c_str()));
    const std::string error=mods->last_error(mods->ctx);
    bool reported=error.find("trusted plugin")!=std::string::npos;
    for(int i=0;i<mods->diagnostic_count(mods->ctx,Package,Feature);++i) {
        RecompLauncherCModDiagnostic diagnostic{};
        if(mods->diagnostic_get(mods->ctx,Package,Feature,i,&diagnostic) &&
           std::strstr(diagnostic.message,"trusted plugin"))reported=true;
    }
    CHECK(reported);
    // Switched off again, the catalog is usable as before.
    CHECK(mods->feature_enable(mods->ctx,Package,Feature,0));
    CHECK(mods->commit(mods->ctx,image.string().c_str()));
    CHECK(wii_mod_catalog_activate());
#endif
    std::fflush(stderr);
    if(failures){std::cout<<failures<<" check(s) failed"<<std::endl;return 1;}
#if WIILLR_VISUAL_REMIX
    std::cout<<"remix mod catalog: off, on, off again and fail-closed PASS"<<std::endl;
#else
    std::cout<<"remix mod catalog without the adapter: enabled package refused PASS"<<std::endl;
#endif
    return 0;
}
