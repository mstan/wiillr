/* SPDX-License-Identifier: MIT */
#ifndef WIILLR_SYSTEM_BACKUP_H
#define WIILLR_SYSTEM_BACKUP_H
#include <stdbool.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Original BootMii NAND image with its appended system backup. No writes to
 * the source, no downloaded or built-in keys, and no individually extracted
 * retail input. Import atomically stores only the required WAD import key in
 * the player's preferences; it is never a build or packaging input. */
bool wii_system_backup_check(const char* source,char* error,size_t capacity);
bool wii_system_backup_import(const char* source,const char* destination,
                              char* error,size_t capacity);
#ifdef __cplusplus
}
#endif
#endif
