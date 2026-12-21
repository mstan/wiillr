/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef WIILLR_LAUNCHER_H
#define WIILLR_LAUNCHER_H
#include <stdbool.h>
#include <stddef.h>
#include "wiillr/gx.h"
struct WiiPackage;
#ifdef WIILLR_DISC_PRODUCT
#include "wiillr/disc.h"
WiiDisc* wii_launcher_read_disc(const char* path,uint8_t** data,size_t* size,char* error,size_t capacity);
#endif
/* Package startup can import missing system files before producing boot args. */
int wii_launcher_menu_package(struct WiiPackage*,bool force,bool check_only);
/* -1 means a legacy consumer keeps the normal argument-based launcher entry. */
int wii_launcher_game_package(struct WiiPackage*,bool force,bool check_only);
/* Optional native-build launcher. No UI or file picker in check-only mode. */
int wii_launcher_start(const char* image,const char* nand,unsigned uid,unsigned gid,
    bool force,bool check_only,char* selected,size_t capacity);
bool wii_launcher_verify(const void* image,size_t size);
/* Installed System Menu package: actual startup launcher (Launch/Quit/Skip),
 * separate from the direct CLI session attachment below. Check mode has no UI. */
int wii_launcher_menu_start(const char* image,const char* nand,unsigned uid,unsigned gid,
    bool force,bool check_only,char* selected,size_t capacity,unsigned ios_profile);
bool wii_launcher_menu_verify(const void* image,size_t size);
bool wii_launcher_window(WiiGx*);
/* Operates on this session's SDL window without activating it. */
bool wii_launcher_window_extent(WiiGx*,unsigned*,unsigned*,bool resize);
#endif
