/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "wiillr/startup_mods.h"
static struct {
    bool staged,running,in_session;
    char path[32768],error[128];
} startup_mods={.staged=true,.running=true};
static const char* startup_package="wii.startup";
static const char* startup_feature="skip-remote-warning";

bool wii_startup_mods_prepare(const char* directory) {
    memset(&startup_mods,0,sizeof startup_mods);
    startup_mods.staged=startup_mods.running=true;
    if(snprintf(startup_mods.path,sizeof startup_mods.path,"%s/startup-mods.cfg",directory)>=
       (int)sizeof startup_mods.path)return false;
    size_t size=0;char* saved=SDL_LoadFile(startup_mods.path,&size);
    const char off[]="skip-remote-warning=0\n";
    if(saved && size==sizeof off-1 && !memcmp(saved,off,size))startup_mods.staged=false;
    SDL_free(saved);return true;
}
int wii_startup_mods_package_get(RecompLauncherCModPackage* out) {
    if(!out)return 0;memset(out,0,sizeof *out);
    snprintf(out->id,sizeof out->id,"%s",startup_package);
    strcpy(out->version,"1.0");strcpy(out->name,"Wii startup");
    strcpy(out->license,"GPL-3.0-or-later");
    strcpy(out->description,"Startup preferences supported by this game.");
    out->enabled=startup_mods.staged;return 1;
}
int wii_startup_mods_feature_get(RecompLauncherCModFeature* out) {
    if(!out)return 0;memset(out,0,sizeof *out);
    snprintf(out->id,sizeof out->id,"%s",startup_feature);
    snprintf(out->package_id,sizeof out->package_id,"%s",startup_package);
    strcpy(out->package_version,"1.0");strcpy(out->package_name,"Wii startup");
    strcpy(out->name,"Skip Wii Remote warning");strcpy(out->group,"Startup");
    strcpy(out->description,"Start at the game's opening logo. Turn off to show the original Wii Remote warning.");
    out->enabled=startup_mods.staged;
    strcpy(out->status,startup_mods.in_session && startup_mods.staged!=startup_mods.running?
        "Restart the game to apply.":startup_mods.staged?"Enabled":"Disabled");
    return 1;
}
bool wii_startup_mods_matches(const char* package,const char* feature) {
    return package && feature && !strcmp(package,startup_package) && !strcmp(feature,startup_feature);
}
int wii_startup_mods_enable(int enabled) {
    startup_mods.staged=enabled!=0;startup_mods.error[0]=0;return 1;
}
int wii_startup_mods_commit(void) {
    char data[]="skip-remote-warning=1\n";data[20]=startup_mods.staged?'1':'0';
    startup_mods.error[0]=0;
    if(!recomp_atomic_file_store(startup_mods.path,data,sizeof data-1)) {
        strcpy(startup_mods.error,"Cannot save startup preferences.");return 0;
    }
    return 1;
}
const char* wii_startup_mods_error(void){return startup_mods.error;}
void wii_startup_mods_start(void){startup_mods.running=startup_mods.staged;}
void wii_startup_mods_in_session(void){startup_mods.in_session=true;}
bool wii_startup_skip_remote_warning(void){return startup_mods.running;}
