/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Engine mod catalog on the shared recomp-mod-core: package import (.rmod),
 * catalog, persisted selections and plugin activation. The launcher's Mods
 * tab shows this catalog first, followed by the title's own provider.
 *
 * Widescreen is an engine package. On a Wii it is the console's own display
 * setting (SYSCONF IPL.AR, read by every title) plus the host view; turned
 * off, titles return to 4:3. The view choices offered are only those the
 * title renders: the guest's 16:9 picture fitted to the window, plus fixed
 * views when the title's renderer implements them.
 */
#ifndef WIILLR_MOD_CATALOG_H
#define WIILLR_MOD_CATALOG_H
#include <stdbool.h>
#include "recomp_launcher.h"
#ifdef __cplusplus
extern "C" {
#endif

enum {
    WII_VIEW_ORIGINAL=0, /* 4:3 */
    WII_VIEW_16_9=1,
    WII_VIEW_21_9=2,
    WII_VIEW_FIT=3
};

/* Open (or reopen) the catalog under directory/mods for one launch target.
 * original_sha256 identifies the original boot image the catalog targets.
 * renderer_views: the title's renderer implements fixed 16:9 and 21:9 views.
 * Returns false with wii_mod_catalog_error() set; the title provider still
 * works without the engine catalog. */
bool wii_mod_catalog_open(const char* directory,const char* game_id,
                          const unsigned char original_sha256[32],bool renderer_views);
bool wii_mod_catalog_ready(void);
const char* wii_mod_catalog_error(void);
/* Provider listing the engine catalog, then `product` (which may be NULL).
 * The returned provider stays valid until the next open. */
const RecompLauncherCModProvider* wii_mod_catalog_provider(const RecompLauncherCModProvider* product,
                                                            bool in_session);
/* Activate the committed selection's plugins. Call after the launcher
 * committed (PLAY or in-session resume). */
bool wii_mod_catalog_activate(void);
/* Host view for the staged/committed Widescreen choice (WII_VIEW_*). */
int wii_mod_catalog_view(void);
/* Console widescreen (IPL.AR) for a title booting now. False when no
 * catalog selection is known; the console setting is then left unchanged. */
bool wii_mod_catalog_console_widescreen(bool* widescreen);

#ifdef __cplusplus
}
#endif
#endif
