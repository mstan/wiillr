/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef WIILLR_PROGRAM_H
#define WIILLR_PROGRAM_H
#include "wiillr/fs.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Host-native channel loader. The owned original boot image is replaced only
 * after its identity, installed content and decoded program all verify.
 * A title without a separate program retains its original boot boundary. */
bool wii_program_prepare(WiiFs*,WiiTitleLaunch*,bool* direct_entry);
/* True when this build compiled in at least one original-program identity. */
bool wii_program_declared(void);
#ifdef __cplusplus
}
#endif
#endif
