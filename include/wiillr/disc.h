/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef WIILLR_DISC_H
#define WIILLR_DISC_H
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct WiiDisc WiiDisc;
/* Read-only original Wii disc image through the pinned recomp-image-core:
 * plain ISO, Wii CISO, GCZ, WIA, RVZ or WBFS, chosen by content. The image is
 * never written.
 *
 * common_key is optional: the player's own 16-byte Wii common-key file. WIA
 * and RVZ carry their partitions' title keys and need none. Plain ISO, CISO,
 * GCZ and WBFS need it to decrypt the game partition; without it opening
 * fails with a "keys required" reason. Keys live only inside the core's disc
 * object, are never logged or written, and are wiped on close.
 *
 * On failure returns NULL and writes a reason into error (when capacity>0).
 * The core checks the H0 hashes of the game partition's first cluster to
 * reject a wrong key; ticket/TMD signatures and H1-H3 are not checked. */
WiiDisc* wii_disc_open(const char* image,const char* common_key,char* error,size_t capacity);
void wii_disc_close(WiiDisc*);
/* Decrypted game-partition user data (0x7C00 bytes per cluster). */
bool wii_disc_read(WiiDisc*,uint64_t offset,void* output,size_t size);
uint32_t wii_disc_ios(const WiiDisc*);
/* Current game partition's 0xd8-byte ES view, independent of installed NAND. */
bool wii_disc_ticket_view(const WiiDisc*,uint8_t* out);
/* Borrowed original partition metadata. Valid until the disc is closed. */
const uint8_t* wii_disc_tmd(const WiiDisc*,uint32_t* size);
uint64_t wii_disc_partition(const WiiDisc*);
/* Logical disc size: the original disc, whatever the container. */
uint64_t wii_disc_size(const WiiDisc*);
bool wii_disc_boot_header(WiiDisc*,void* output,size_t size);
/* Stable container name from the core: wii-iso, wii-ciso, gcz, wia, rvz, wbfs. */
const char* wii_disc_container(const WiiDisc*);
/* Logical bytes the container does not store (scrubbed WBFS/CISO); they read
 * as zero, so such an image cannot reproduce the original disc exactly. */
uint64_t wii_disc_absent_bytes(const WiiDisc*);
/* Path of a plain logical image for the shared drive's raw reads. A plain ISO
 * is used in place. Any other container is expanded once into
 * <cache root>/disc-cache, keyed by the source's path, size and time, and
 * reused while the source is unchanged. cache_root NULL or empty selects
 * WIILLR_USER_DIR, else the per-user local data folder. */
bool wii_disc_mount_image(WiiDisc*,const char* cache_root,char* path,size_t path_capacity,
                          char* error,size_t error_capacity);
#ifdef __cplusplus
}
#endif
#endif
