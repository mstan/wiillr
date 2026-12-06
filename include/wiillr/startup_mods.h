/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef WIILLR_STARTUP_MODS_H
#define WIILLR_STARTUP_MODS_H
#include <stdbool.h>
struct RecompLauncherCModPackage;
struct RecompLauncherCModFeature;
/* A title opts in only when it supplies a verified warning-screen hook.
 * Append this package/feature to its provider; unsupported titles omit it. */
bool wii_startup_mods_prepare(const char* directory);
int wii_startup_mods_package_get(struct RecompLauncherCModPackage*);
int wii_startup_mods_feature_get(struct RecompLauncherCModFeature*);
bool wii_startup_mods_matches(const char* package,const char* feature);
int wii_startup_mods_enable(int enabled);
int wii_startup_mods_commit(void);
const char* wii_startup_mods_error(void);
void wii_startup_mods_start(void);
void wii_startup_mods_in_session(void);
/* Session-latched; changing a launcher preference never changes live startup. */
bool wii_startup_skip_remote_warning(void);
#endif
