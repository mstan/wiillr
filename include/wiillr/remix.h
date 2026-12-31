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
 * With a graphics service that has the native picture extension
 * (wiillr/native_picture.h) the remix works on the picture that service is
 * about to show, at the size it shows it: title margins, higher internal
 * resolution, the depth buffer behind it and what was drawn over the 3D scene.
 * Without it only the console's finished VI scanout (XFB YUY2) is in reach, so
 * the remix runs only while that is all the player would see.
 *
 * Every function runs on the machine owner thread, the one that calls
 * wii_gx_tick() and runs the launcher. With the extension the core works on a
 * thread of its own, on one picture at a time.
 *
 * A picture is presented as soon as the core is done with it, within its own
 * field. Only when that keeps making the game late is the next picture read
 * while the core still has the last one. Then each is presented one field later,
 * after the next one was begun, and never later than the field after that. */
#ifndef WIILLR_REMIX_H
#define WIILLR_REMIX_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "gcnllr/native_presentation.h"
#include "wiillr/native_picture.h"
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
typedef enum {
    WII_REMIX_NORMAL=0, /* show the scanout as it is */
    WII_REMIX_REPLACED, /* show *replacement, packed YUY2 with stride width*2 */
    WII_REMIX_PRESENTED /* wii_remix_service() presents it, do not present */
} WiiRemixResult;
/* One finished scanout, in place of its present. yuy2 is never modified.
 * xfb_address is where it lies in console memory. enhanced says the renderer
 * draws at more than console resolution. *replacement stays valid until the
 * next call or wii_remix_shutdown(). */
WiiRemixResult wii_remix_scanout(const uint8_t* yuy2,uint32_t width,uint32_t height,uint32_t stride,
                                 uint32_t xfb_address,bool enhanced,const uint8_t** replacement);
/* A picture is still to be presented. */
bool wii_remix_pending(void);
/* Presents it if it is due and the core is done with it. Call it often, and
 * with `wait` before the machine thread sleeps: unless pictures are read ahead
 * that waits for the core. False only when the renderer has failed. */
bool wii_remix_service(bool wait);
/* A new field, before its scanout. Presents what must be out before another
 * picture can be read. period_seconds is the length of a field, 0 when nothing
 * paces the game: then no picture is read ahead. False as above. */
bool wii_remix_field(double period_seconds);
/* Forgets every picture unshown, for another that must be the last one. */
void wii_remix_cancel(void);
/* The graphics service of a session: its presentation service and, if it has
 * one, its picture extension. Returns the presentation service to use. With no
 * extension that is a table which passes every call on unchanged and notes,
 * while a remix is active, which display buffers got title margins. Two NULLs
 * forget the service. */
const GcWiiNativePresentationApi* wii_remix_attach(const GcWiiNativePresentationApi* service,
                                                   const GcWiiNativePictureApi* pictures);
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
