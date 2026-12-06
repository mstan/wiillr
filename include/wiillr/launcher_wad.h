/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef WIILLR_LAUNCHER_WAD_H
#define WIILLR_LAUNCHER_WAD_H
#include "wiillr/wad.h"
#include "recomp_launcher.h"
/* A title declares identity and its own controls/hooks; the engine owns input
 * selection, original-file validation, imports, profiles and launcher startup. */
typedef struct WiiLauncherWadTitle {
    const char *name,*region;
    WiiWadBaseIdentity original;
    const unsigned char (*boot_sha256)[32];
    int num_boot_hashes;
    uint64_t dlc_title;
    void (*configure)(RecompLauncherCGameInfo*);
} WiiLauncherWadTitle;
#endif
