/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef WIILLR_PACKAGE_H
#define WIILLR_PACKAGE_H
#include <stddef.h>
#include <stdbool.h>
#include "wiillr/nand_setup.h"
#include "wiillr/wad.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct WiiPackage WiiPackage;
typedef bool (*WiiPackageValidate)(const char* image,const char* nand,unsigned uid,unsigned gid);
/* Read package-local game.ini. Seed user/nand atomically only when absent;
 * existing native progress, imported licenses and settings are never replaced.
 * Returned argument storage remains valid until close. No UI is opened. */
/* Menu packages additionally hold a nonblocking, same-profile lifetime lease.
 * Other hosts and direct CLI callers retain their own ownership contract. */
WiiPackage* wii_package_open(const char* base,const char* user,WiiPackageValidate,char* error,size_t capacity);
/* Package identity is independent of the installed game's mutable settings. */
const char* wii_package_name(const char* base);
bool wii_package_system_kind(const char* base);
bool wii_package_menu(WiiPackage*);
/* A clean Menu package is openable before system import. Pending packages
 * cannot yield guest arguments. Refresh validates without changing settings. */
bool wii_package_ready(const WiiPackage*);
const char* wii_package_nand(const WiiPackage*);
bool wii_package_refresh(WiiPackage*,WiiNandSetupInfo*,char* error,size_t capacity);
/* Always imports to a new managed profile, then atomically selects it. Existing
 * NAND, native progress and the previous selection survive any failure. */
bool wii_package_import_system(WiiPackage*,const char* source,const char* keys,
    WiiNandSetupInfo*,char* error,size_t capacity);
/* Borrowed until the next package import/close. Copy paths used by a launcher
 * worker; importing may replace the active binding while its UI is open. */
typedef struct WiiPackageGameInfo {
    const char *boot,*nand,*user;
    unsigned uid,gid,ios;
    bool original_system;
} WiiPackageGameInfo;
bool wii_package_game_info(const WiiPackage*,WiiPackageGameInfo*);
/* WAD selects the fresh managed profile; a full backup/folder selects a new
 * original-system copy. Neither operation merges over another profile's saves.
 * Validation and publication happen before replacing the active binding. */
typedef bool (*WiiPackageWadInstall)(const char*,const char*,const char*,
    const WiiWadBaseIdentity*,WiiWadBaseInstallResult*,char*,size_t);
bool wii_package_import_game(WiiPackage*,const char* source,const char* common_key,
    const WiiWadBaseIdentity*,WiiPackageWadInstall,char* error,size_t capacity);
void wii_package_close(WiiPackage*);
void wii_package_arguments(WiiPackage*,const char* executable,const char* action,int* argc,char*** argv);
const char* wii_package_log(WiiPackage*);
bool wii_package_standalone(WiiPackage*);
/* Hidden, default-on for game packages, default-off for the Wii Menu title.
 * A consumer may override this with package.DisableHomeMenu (0 or 1). */
bool wii_package_home_menu_disabled(const WiiPackage*);
#ifdef __cplusplus
}
#endif
#endif
