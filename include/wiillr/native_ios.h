/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef WIILLR_NATIVE_IOS_H
#define WIILLR_NATIVE_IOS_H
#include <stdint.h>
typedef struct WiiNativeIosProfile {
    uint64_t title;
    uint16_t revision;
} WiiNativeIosProfile;
/* The native reload/boot contract and ES presence use this same catalogue.
 * These are host provider versions, not signed tickets or firmware images. */
static inline const WiiNativeIosProfile* wii_native_ios_profile(uint64_t title) {
    static const WiiNativeIosProfile profiles[]={
        {UINT64_C(0x0000000100000004),3},
        {UINT64_C(0x0000000100000011),1032},
        {UINT64_C(0x0000000100000015),1039},
        {UINT64_C(0x000000010000001c),1807},
        {UINT64_C(0x0000000100000021),3608},
        {UINT64_C(0x0000000100000023),3608},
        {UINT64_C(0x0000000100000024),3608},
        {UINT64_C(0x0000000100000025),5663},
        {UINT64_C(0x0000000100000026),4124},
        {UINT64_C(0x0000000100000035),5663},
        {UINT64_C(0x0000000100000037),5663},
        {UINT64_C(0x0000000100000038),5662},
        {UINT64_C(0x0000000100000050),6944},
    };
    for(unsigned i=0;i<sizeof profiles/sizeof *profiles;++i)
        if(profiles[i].title==title)return profiles+i;
    return 0;
}
#endif
