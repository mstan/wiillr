/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include <cstdint>
#include <cstring>

/* Project a v0 ticket into the public ES view. The ticket ID and fields
 * following it are visible, the title key is not. No signature assertion. */
inline bool wii_ticket_view_v0(const uint8_t* ticket,uint32_t size,uint8_t* view) {
    if(!ticket || !view || size!=0x2a4 || ticket[0] || ticket[1]!=1 ||
       ticket[2] || ticket[3]!=1 || ticket[0x1bc]!=0)return false;
    std::memmove(view+4,ticket+0x1d0,0xd4);
    std::memset(view,0,4);
    return true;
}
