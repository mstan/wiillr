/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Optional Visual Remix presentation adapter for recomp-remix-api
 * (recomp_remix_api.h). Built only with WIILLR_VISUAL_REMIX; a build without
 * it contains none of this code. See docs/VISUAL_REMIX.md.
 *
 * Presentation only, read-only inputs. The adapter is switched on strictly by
 * an enabled data-only mod package that names the trusted plugin
 * "wiillr.visual_remix" in the engine mod catalog (native/mod_catalog.cpp).
 * It loads no library at run time and reads no environment variable, settings
 * key or command-line flag. With no remix package enabled nothing is logged or
 * allocated and the scanout hook is one null check.
 *
 * The picture is the console's own finished VI scanout (XFB YUY2). It is
 * handed over as a plain frame (RECOMP_REMIX_MODE_3D with no draw list): the
 * host renderer is a separately loaded service that exposes no read-only draw,
 * depth or matrix description of that picture.
 *
 * Every function runs on the machine owner thread, the one that calls
 * wii_gx_tick() and runs the launcher. */
#ifndef WIILLR_REMIX_H
#define WIILLR_REMIX_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define WII_REMIX_PLUGIN_ID "wiillr.visual_remix"

/* Activate from the root directory of an enabled package. Any earlier remix is
 * dropped first. Fails closed with one log line. Returns an RrmxStatus value;
 * 0 is success. */
int wii_remix_activate_package(const char* game_id,const char* display_name,
                               const char* package_root,char* error,size_t error_capacity);
bool wii_remix_active(void);
/* One finished scanout, at present time. yuy2 is never modified. enhanced
 * says the renderer showed its own larger picture (title margins or a higher
 * internal resolution) for the previous scanout; the remix stands down while
 * it does. Returns width*height*2 packed YUY2 bytes (stride width*2) to show
 * instead, or NULL to show yuy2 as it is. The pointer stays valid until the
 * next call or wii_remix_shutdown(). */
const uint8_t* wii_remix_scanout(const uint8_t* yuy2,uint32_t width,uint32_t height,
                                 uint32_t stride,bool enhanced);
/* The renderer, view or internal resolution may have changed: show the next
 * scanout as it is, so the following `enhanced` answer is a fresh one. */
void wii_remix_recheck(void);
/* The scanout was shown from a renderer-owned copy that has no bytes in
 * memory. Says so once per activation; nothing else happens. */
void wii_remix_note_resident(void);
/* Version text for a product caption. With no core linked this returns `base`
 * itself (the same pointer, NULL included) and leaves `out` untouched. */
const char* wii_remix_format_build_version(const char* base,char* out,size_t capacity);
/* Destroys the remix context first, then releases every host buffer. */
void wii_remix_shutdown(void);

#ifdef __cplusplus
}
#endif
#endif
