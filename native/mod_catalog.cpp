// SPDX-License-Identifier: GPL-3.0-or-later
#include "wiillr/mod_catalog.h"
#include <recomp_mod.h>
#if WIILLR_VISUAL_REMIX
#include "wiillr/remix.h"
#endif
#include <recomp_persistence/atomic_file.h>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef WIILLR_DISC_PRODUCT
extern "C" int wii_disc_commit_mods(rmod_context*,const char*,char*,size_t);
#endif
namespace {
namespace fs=std::filesystem;
constexpr char Package[]="wii-presentation";
constexpr char Version[]="1.0.0";
constexpr char Feature[]="widescreen";
constexpr char Option[]="aspect";
constexpr char Plugin[]="wii.presentation.widescreen";

struct Catalog {
    rmod_context* context{};
    bool ready{},renderer_views{},in_session{};
    std::string error;
    bool activated{},activated_wide{};
    int activated_view{WII_VIEW_FIT};
    bool running_known{},running_wide{};
    const RecompLauncherCModProvider* product{};
    RecompLauncherCModProvider composite{};
    std::vector<std::string> packages;
    std::string game;
} catalog;

fs::path from_utf8(const char* text) {
#if defined(__cpp_char8_t)
    return fs::path(reinterpret_cast<const char8_t*>(text));
#else
    return fs::u8path(text);
#endif
}
std::string to_utf8(const fs::path& path) {
    const auto text=path.u8string();
    return std::string(text.begin(),text.end());
}

template<size_t N> void copy(char (&out)[N],const char* value) {
    std::snprintf(out,N,"%s",value?value:"");
}

int view_for(const char* aspect) {
    if(aspect && !std::strcmp(aspect,"16-9"))return WII_VIEW_16_9;
    if(aspect && !std::strcmp(aspect,"21-9"))return WII_VIEW_21_9;
    return WII_VIEW_FIT;
}

std::string hex(const unsigned char digest[32]) {
    static const char digits[]="0123456789abcdef";std::string out(64,'0');
    for(size_t i=0;i<32;++i){out[i*2]=digits[digest[i]>>4];out[i*2+1]=digits[digest[i]&15];}
    return out;
}

std::string quoted(const std::string& value) {
    std::string text="\"";
    for(const char c:value){if(c=='\\' || c=='"')text+='\\';text+=c;}
    return text+"\"";
}

std::string widescreen_manifest(const std::string& game,const std::string& sha,bool renderer_views) {
    std::string text=std::string("format_version = 1\nid = \"")+Package+"\"\nversion = \""+Version+"\"\n"
        "name = \"Widescreen\"\nauthor = \"wiillr\"\nlicense = \"GPL-3.0-or-later\"\n"
        "description = \"The Wii's own widescreen display mode, fitted to your window.\"\n\n"
        "[[target]]\ngame_id = "+quoted(game)+"\nrom_sha256 = "+quoted(sha)+"\n\n"
        "[[feature]]\nid = \""+Feature+"\"\nname = \"Widescreen\"\ngroup = \"Display\"\ndefault_enabled = true\n"
        "description = \"Uses the console's 16:9 widescreen setting and fits the picture to your window. "
        "Turn this off to return to the original 4:3 picture. The console setting applies when a title starts.\"\n";
    if(renderer_views)
        text+=std::string("\n[[option]]\nfeature = \"")+Feature+"\"\nid = \""+Option+"\"\nlabel = \"View\"\n"
            "group = \"Display\"\ntype = \"choice\"\ndefault = \"fit\"\n"
            "description = \"Fit to screen adapts the view to the window. 16:9 and 21:9 keep a fixed view.\"\n"
            "[[option.choice]]\nvalue = \"fit\"\nlabel = \"Fit to screen\"\n"
            "[[option.choice]]\nvalue = \"16-9\"\nlabel = \"16:9\"\n"
            "[[option.choice]]\nvalue = \"21-9\"\nlabel = \"21:9\"\n";
    text+=std::string("\n[[plugin]]\nfeature = \"")+Feature+"\"\nid = \""+Plugin+"\"\n";
    return text;
}

bool install_builtin(const fs::path& root,const std::string& text) {
    const auto path=root/"packages"/Package/Version/"manifest.toml";
    std::error_code error;fs::create_directories(path.parent_path(),error);
    if(error)return false;
    {
        std::ifstream existing(path,std::ios::binary);
        if(existing && std::string(std::istreambuf_iterator<char>(existing),{})==text)return true;
    }
    return recomp_atomic_file_store(to_utf8(path).c_str(),text.data(),text.size())!=0;
}

void activate_widescreen() {
    char aspect[32]="fit";
    if(catalog.renderer_views && !rmod_option_get(catalog.context,Option,aspect,sizeof aspect))std::strcpy(aspect,"fit");
    catalog.activated_wide=true;catalog.activated_view=view_for(aspect);
}

#if WIILLR_VISUAL_REMIX
// Called by the mod core only when an enabled feature of the committed
// selection names the plugin. The package's own folder is all it reads.
void activate_remix() {
    char manifest[32768];
    std::string root;
    // Every installed package has its manifest at the package root.
    if(rmod_asset_get(catalog.context,"manifest.toml",manifest,sizeof manifest))root=manifest;
    const auto slash=root.find_last_of("/\\");
    root.resize(slash==std::string::npos?0:slash);
    // An unresolved root is passed on empty: the adapter reports it.
    (void)wii_remix_activate_package(catalog.game.c_str(),catalog.game.c_str(),root.c_str(),nullptr,0);
}
#endif

bool builtin_state(bool* enabled,std::string* aspect) {
    if(!catalog.ready)return false;
    rmod_feature_info info{};bool found=false;
    for(size_t i=0;rmod_feature_at(catalog.context,i,&info);++i)
        if(!std::strcmp(info.package_id,Package) && !std::strcmp(info.feature_id,Feature)){found=true;break;}
    if(!found)return false;
    *enabled=info.enabled!=0;*aspect="fit";
    rmod_option_info option{};
    if(catalog.renderer_views && rmod_option_at(catalog.context,Package,Feature,0,&option) && option.value)*aspect=option.value;
    return true;
}

bool engine_package(const char* package) {
    if(!catalog.ready || !package)return false;
    for(const auto& id:catalog.packages)if(id==package)return true;
    return false;
}

void refresh_packages() {
    catalog.packages.clear();
    if(!catalog.ready)return;
    rmod_feature_info info{};std::set<std::string> seen;
    for(size_t i=0;rmod_feature_at(catalog.context,i,&info);++i)
        if(seen.insert(info.package_id).second)catalog.packages.push_back(info.package_id);
}

int engine_features(){return catalog.ready?int(rmod_feature_count(catalog.context)):0;}
const RecompLauncherCModProvider* product(){return catalog.product;}

int feature_count(void*) {
    const auto* p=product();
    return engine_features()+(p && p->feature_count?p->feature_count(p->ctx):0);
}
int feature_get(void*,int index,RecompLauncherCModFeature* out) {
    if(!out || index<0)return 0;
    const int engine=engine_features();
    if(index>=engine) {
        const auto* p=product();
        return p && p->feature_get?p->feature_get(p->ctx,index-engine,out):0;
    }
    rmod_feature_info info{};
    if(!rmod_feature_at(catalog.context,size_t(index),&info))return 0;
    std::memset(out,0,sizeof *out);
    copy(out->id,info.feature_id);copy(out->package_id,info.package_id);
    copy(out->name,info.name);copy(out->description,info.description);
    out->enabled=info.enabled;
    rmod_feature_details details{};
    if(rmod_feature_details_get(catalog.context,info.package_id,info.feature_id,&details)) {
        copy(out->package_name,details.package_name);copy(out->package_version,details.package_version);
        copy(out->author,details.author);copy(out->group,details.group);
        out->option_count=int(details.option_count);
        if(details.channel && !std::strcmp(details.channel,"experimental"))out->channel=RECOMP_MOD_CHANNEL_EXPERIMENTAL;
        if(details.channel && !std::strcmp(details.channel,"developer"))out->channel=RECOMP_MOD_CHANNEL_DEVELOPER;
    }
    rmod_diagnostic_info diagnostic{};
    for(size_t i=0;rmod_diagnostic_at(catalog.context,i,&diagnostic);++i)
        if(diagnostic.package_id && diagnostic.feature_id && !std::strcmp(diagnostic.package_id,info.package_id) &&
           !std::strcmp(diagnostic.feature_id,info.feature_id))out->has_error=1;
    if(!std::strcmp(info.package_id,Package) && !std::strcmp(info.feature_id,Feature)) {
        bool enabled=false;std::string aspect;builtin_state(&enabled,&aspect);
        const char* view=!enabled?"Original 4:3.":aspect=="16-9"?"16:9 view.":aspect=="21-9"?"21:9 view.":"Fit to screen.";
        std::snprintf(out->status,sizeof out->status,"%s%s",view,
            catalog.in_session && catalog.running_known && enabled!=catalog.running_wide?
            " Restart the game to apply the console setting.":"");
    } else copy(out->status,info.enabled?"Enabled":"Disabled");
    return 1;
}
int feature_option_get(void*,const char* package,const char* feature,int index,RecompLauncherCModOption* out) {
    if(!engine_package(package)) {
        const auto* p=product();
        return p && p->feature_option_get?p->feature_option_get(p->ctx,package,feature,index,out):0;
    }
    rmod_option_info info{};
    if(!out || index<0 || !rmod_option_at(catalog.context,package,feature,size_t(index),&info))return 0;
    std::memset(out,0,sizeof *out);
    copy(out->id,info.id);copy(out->label,info.label);copy(out->description,info.description);
    copy(out->group,info.group);copy(out->value,info.value);copy(out->default_value,info.default_value);
    out->type=info.type==RMOD_OPTION_CHOICE?RECOMP_MOD_OPTION_CHOICE:
        info.type==RMOD_OPTION_INTEGER?RECOMP_MOD_OPTION_INTEGER:RECOMP_MOD_OPTION_BOOLEAN;
    out->min_value=info.min_value;out->max_value=info.max_value;out->step=info.step;
    out->choice_count=int(info.choice_count);return 1;
}
int feature_choice_get(void*,const char* package,const char* feature,const char* option,int index,RecompLauncherCModChoice* out) {
    if(!engine_package(package)) {
        const auto* p=product();
        return p && p->feature_choice_get?p->feature_choice_get(p->ctx,package,feature,option,index,out):0;
    }
    rmod_choice_info info{};
    if(!out || index<0 || !rmod_choice_at(catalog.context,package,feature,option,size_t(index),&info))return 0;
    std::memset(out,0,sizeof *out);copy(out->value,info.value);copy(out->label,info.label);return 1;
}
int feature_enable(void*,const char* package,const char* feature,int enabled) {
    if(!engine_package(package)) {
        const auto* p=product();
        return p && p->feature_enable?p->feature_enable(p->ctx,package,feature,enabled):0;
    }
    catalog.error.clear();
    if(rmod_enable(catalog.context,package,feature,enabled))return 1;
    catalog.error=rmod_error(catalog.context);return 0;
}
int feature_set_option(void*,const char* package,const char* feature,const char* option,const char* value) {
    if(!engine_package(package)) {
        const auto* p=product();
        return p && p->feature_set_option?p->feature_set_option(p->ctx,package,feature,option,value):0;
    }
    catalog.error.clear();
    if(rmod_option_set(catalog.context,package,feature,option,value))return 1;
    catalog.error=rmod_error(catalog.context);return 0;
}
int diagnostic_count(void*,const char* package,const char* feature) {
    if(!engine_package(package)) {
        const auto* p=product();
        return p && p->diagnostic_count?p->diagnostic_count(p->ctx,package,feature):0;
    }
    int count=0;rmod_diagnostic_info info{};
    for(size_t i=0;rmod_diagnostic_at(catalog.context,i,&info);++i)
        if(info.package_id && info.feature_id && !std::strcmp(info.package_id,package) && !std::strcmp(info.feature_id,feature))++count;
    return count;
}
int diagnostic_get(void*,const char* package,const char* feature,int index,RecompLauncherCModDiagnostic* out) {
    if(!engine_package(package)) {
        const auto* p=product();
        return p && p->diagnostic_get?p->diagnostic_get(p->ctx,package,feature,index,out):0;
    }
    if(!out || index<0)return 0;
    rmod_diagnostic_info info{};
    for(size_t i=0;rmod_diagnostic_at(catalog.context,i,&info);++i) {
        if(!info.package_id || !info.feature_id || std::strcmp(info.package_id,package) || std::strcmp(info.feature_id,feature))continue;
        if(index--)continue;
        std::memset(out,0,sizeof *out);out->severity=RECOMP_MOD_DIAGNOSTIC_ERROR;
        copy(out->resource,info.resource);copy(out->message,info.message);
        copy(out->related_package_id,info.related_package_id);copy(out->related_feature_id,info.related_feature_id);
        return 1;
    }
    return 0;
}
int package_count(void*) {
    const auto* p=product();
    return int(catalog.packages.size())+(p && p->package_count?p->package_count(p->ctx):0);
}
int package_get(void*,int index,RecompLauncherCModPackage* out) {
    if(!out || index<0)return 0;
    const int engine=int(catalog.packages.size());
    if(index>=engine) {
        const auto* p=product();
        return p && p->package_get?p->package_get(p->ctx,index-engine,out):0;
    }
    const std::string& id=catalog.packages[size_t(index)];
    std::memset(out,0,sizeof *out);copy(out->id,id.c_str());
    rmod_feature_info info{};
    for(size_t i=0;rmod_feature_at(catalog.context,i,&info);++i) {
        if(id!=info.package_id)continue;
        out->enabled|=info.enabled;
        rmod_feature_details details{};
        if(!out->name[0] && rmod_feature_details_get(catalog.context,info.package_id,info.feature_id,&details)) {
            copy(out->name,details.package_name);copy(out->version,details.package_version);copy(out->author,details.author);
            copy(out->description,info.description);
        }
    }
    return 1;
}
int set_enabled(void*,const char* package,int enabled) {
    if(!engine_package(package)) {
        const auto* p=product();
        return p && p->set_enabled?p->set_enabled(p->ctx,package,enabled):0;
    }
    rmod_feature_info info{};std::vector<std::string> features;
    for(size_t i=0;rmod_feature_at(catalog.context,i,&info);++i)if(!std::strcmp(info.package_id,package))features.push_back(info.feature_id);
    for(const auto& feature:features)
        if(!rmod_enable(catalog.context,package,feature.c_str(),enabled)){catalog.error=rmod_error(catalog.context);return 0;}
    return 1;
}
int install_archive(void*,const char* path) {
    catalog.error.clear();
    if(!catalog.ready){catalog.error="The mod catalog is unavailable: "+catalog.error;return 0;}
    if(!rmod_install(catalog.context,path)){catalog.error=rmod_error(catalog.context);return 0;}
    refresh_packages();return 1;
}
int commit(void*,const char* image) {
    catalog.error.clear();
#ifdef WIILLR_DISC_PRODUCT
    // ISO and compressed disc containers share the original DOL identity.
    char detail[512]{};
    if(catalog.ready && !wii_disc_commit_mods(catalog.context,image,detail,sizeof detail)) {
        catalog.error=*detail?detail:rmod_error(catalog.context);return 0;
    }
#else
    if(catalog.ready && !rmod_commit(catalog.context,image)) {
        catalog.error=rmod_error(catalog.context);return 0;
    }
#endif
    const auto* p=product();
    return !p || !p->commit || p->commit(p->ctx,image);
}
const char* last_error(void*) {
    if(!catalog.error.empty())return catalog.error.c_str();
    const auto* p=product();
    return p && p->last_error?p->last_error(p->ctx):"";
}
int resource_count(void*,const char* package,const char* feature) {
    if(engine_package(package)) {
        rmod_feature_details details{};
        return rmod_feature_details_get(catalog.context,package,feature,&details)?int(details.resource_count):0;
    }
    const auto* p=product();
    return p && p->feature_resource_count?p->feature_resource_count(p->ctx,package,feature):0;
}
int resource_get(void*,const char* package,const char* feature,int index,RecompLauncherCModResource* out) {
    if(engine_package(package)) {
        rmod_resource_info info{};
        if(!out || index<0 || !rmod_resource_at(catalog.context,package,feature,size_t(index),&info))return 0;
        std::memset(out,0,sizeof *out);
        copy(out->id,info.id);copy(out->label,info.label);copy(out->description,info.description);
        copy(out->path,info.selected_path);copy(out->file_patterns,info.file_patterns);
        copy(out->file_description,info.file_description);copy(out->format,info.format);
        out->required=info.required;
        copy(out->status,info.selected_path && *info.selected_path?"Selected":"Not selected");
        return 1;
    }
    const auto* p=product();
    return p && p->feature_resource_get?p->feature_resource_get(p->ctx,package,feature,index,out):0;
}
int resource_set(void*,const char* package,const char* feature,const char* resource,const char* path) {
    if(engine_package(package)) {
        catalog.error.clear();
        if(rmod_resource_set(catalog.context,package,feature,resource,path))return 1;
        catalog.error=rmod_error(catalog.context);return 0;
    }
    const auto* p=product();
    return p && p->feature_resource_set_path?p->feature_resource_set_path(p->ctx,package,feature,resource,path):0;
}
}

extern "C" bool wii_mod_catalog_open(const char* directory,const char* game_id,
                                     const unsigned char original_sha256[32],bool renderer_views) {
    if(catalog.context)rmod_destroy(catalog.context);
    const bool running_known=catalog.running_known,running_wide=catalog.running_wide;
    catalog=Catalog{};catalog.running_known=running_known;catalog.running_wide=running_wide;
    catalog.renderer_views=renderer_views;catalog.game=game_id?game_id:"";
    try {
        if(!directory || !*directory || !game_id || !*game_id || !original_sha256)
            throw std::runtime_error("No mod catalog target");
        const auto root=from_utf8(directory)/"mods";
        const auto sha=hex(original_sha256);
        if(!install_builtin(root,widescreen_manifest(game_id,sha,renderer_views)))
            throw std::runtime_error("Cannot write the built-in Widescreen package");
        catalog.context=rmod_create();
        if(!catalog.context)throw std::runtime_error("Cannot create the mod catalog");
        if(!rmod_register_plugin(catalog.context,Plugin,nullptr,activate_widescreen)
#if WIILLR_VISUAL_REMIX
           // Registration alone changes nothing. A build without the adapter
           // does not know this plugin and refuses a package that names it.
           || !rmod_register_plugin(catalog.context,WII_REMIX_PLUGIN_ID,nullptr,activate_remix)
#endif
           || !rmod_initialize(catalog.context,to_utf8(root).c_str(),game_id,sha.c_str()))
            throw std::runtime_error(rmod_error(catalog.context));
    } catch(const std::exception& error) {
        catalog.error=error.what();
        if(catalog.context){rmod_destroy(catalog.context);catalog.context=nullptr;}
        std::fprintf(stderr,"mods: %s\n",catalog.error.c_str());
        return false;
    }
    catalog.ready=true;refresh_packages();return true;
}
extern "C" bool wii_mod_catalog_ready(void){return catalog.ready;}
extern "C" const char* wii_mod_catalog_error(void){return catalog.error.c_str();}
extern "C" const RecompLauncherCModProvider* wii_mod_catalog_provider(const RecompLauncherCModProvider* inner,bool in_session) {
    catalog.product=inner;catalog.in_session=in_session;
    RecompLauncherCModProvider& p=catalog.composite;p=RecompLauncherCModProvider{};
    p.package_count=package_count;p.package_get=package_get;p.set_enabled=set_enabled;
    p.install_archive=install_archive;p.commit=commit;p.last_error=last_error;
    p.feature_count=feature_count;p.feature_get=feature_get;p.feature_option_get=feature_option_get;
    p.feature_choice_get=feature_choice_get;p.feature_enable=feature_enable;p.feature_set_option=feature_set_option;
    p.diagnostic_count=diagnostic_count;p.diagnostic_get=diagnostic_get;
    p.feature_resource_count=resource_count;p.feature_resource_get=resource_get;p.feature_resource_set_path=resource_set;
    p.archive_extension=".rmod";p.archive_description="Wii mod package";
    p.hide_hidden_features=inner?inner->hide_hidden_features:0;
    return &p;
}
extern "C" bool wii_mod_catalog_activate(void) {
    if(!catalog.ready)return false;
    catalog.activated_wide=false;catalog.activated_view=WII_VIEW_ORIGINAL;
#if WIILLR_VISUAL_REMIX
    // A remix runs only while this activation names it.
    wii_remix_shutdown();
#endif
    if(!rmod_activate(catalog.context)) {
        // Nothing was committed (a launch that did not pass through PLAY's
        // commit): the staged selection keeps describing the view.
        const char* error=rmod_error(catalog.context);
        if(error && *error)std::fprintf(stderr,"mods: activation failed: %s\n",error);
        return false;
    }
    catalog.activated=true;return true;
}
extern "C" int wii_mod_catalog_view(void) {
    if(catalog.activated)return catalog.activated_wide?catalog.activated_view:WII_VIEW_ORIGINAL;
    bool enabled=true;std::string aspect;
    if(!builtin_state(&enabled,&aspect))return -1;
    return enabled?view_for(aspect.c_str()):WII_VIEW_ORIGINAL;
}
extern "C" bool wii_mod_catalog_console_widescreen(bool* wide) {
    const int view=wii_mod_catalog_view();
    if(view<0 || !wide)return false;
    *wide=view!=WII_VIEW_ORIGINAL;
    catalog.running_known=true;catalog.running_wide=*wide;
    return true;
}
