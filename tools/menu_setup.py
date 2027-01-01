# SPDX-License-Identifier: GPL-3.0-or-later
"""Reconstruct the Menu's linked setup code from the original system backup."""

import hashlib
import re
import struct
import zlib

BOOT = "26116613f624061ba99c8d1a299aaa6efa85670d"
RESOURCE = "ab8f9acdf2d0066c9d2dbc740cffc70804735797"
SHARED = "f5dd17b3200dd4d6be2b25b577c99e5f941b7324"
RSO = "5f3a44ccc127fd153c90eae8e876cda3582ce65c9dfca61f864088fd2a1d1f0b"
SEL = "9627d44d0f83977ddb482254150eadb32a0b9222"


def inputs(nand, content, metadata):
    """Resolve by TMD identity. NAND shared file numbers vary by installation."""
    records = {item["index"]: item for item in metadata["contents"]}
    resource, shared = records[1], records[2]
    if (
        resource["sha1"] != RESOURCE
        or shared["sha1"] != SHARED
        or resource["flags"] & 0x8000
        or not shared["flags"] & 0x8000
    ):
        raise ValueError("Unsupported Wii Menu setup library")
    directory = nand / "shared1"
    mapping = (directory / "content.map").read_bytes()
    if len(mapping) % 28:
        raise ValueError("Incomplete NAND shared content map")
    for number, digest in struct.iter_unpack(">8s20s", mapping):
        if digest.hex() == SHARED and re.fullmatch(rb"[a-fA-F0-9]{8}", number):
            return content.with_name(resource["id"] + ".app"), directory / (number.decode() + ".app")
    raise ValueError("The original system backup lacks the Wii Menu setup library")


def extract(paths, destination):
    from recomp_compression import LZ10, decode

    resource, shared = (path.read_bytes() for path in paths)
    if hashlib.sha1(resource).hexdigest() != RESOURCE or hashlib.sha1(shared).hexdigest() != SHARED:
        raise ValueError("Wii Menu setup content differs from original metadata")
    # Fixed U8 member extents are valid only for the exact archives above.
    module, _ = decode(LZ10, shared[0x60:], 16 << 20)
    rso, sel = destination / "www.rso", destination / "main.sel"
    rso.write_bytes(module)
    sel.write_bytes(resource[0x7E0 : 0x7E0 + 0x1DC0])
    return rso, sel


def code_pages(rso, sel):
    lib, main = rso.read_bytes(), sel.read_bytes()
    if hashlib.sha256(lib).hexdigest() != RSO or hashlib.sha1(main).hexdigest() != SEL:
        raise ValueError("Unexpected Wii Menu setup module or export table")
    base, start, length, text = relocate(lib, main)
    # The first and last partial pages share storage with live data. Never
    # assume their contents or mask differences in the runtime page guard.
    pages = {}
    for address in range((base + start + 4095) & ~4095, (base + start + length) & ~4095, 4096):
        offset = address - base
        data = bytes(text[offset : offset + 4096])
        pages[f"{address:08x}_{zlib.crc32(data):08x}.bin"] = (data, hashlib.sha256(data).hexdigest())
    return pages


def relocate(lib, main):
    """Apply only the REL24, LO, HA and ADDR32 fixups targeting .text.

    The loader allocates the module at 0x80080420 and section 5 (BSS)
    separately at 0x80ac4520. This is compilation input only. The guest
    still links its own copy and must match the entire page to dispatch.
    """
    base = 0x80080420
    text = bytearray(lib)

    def word(data, offset):
        return struct.unpack_from(">I", data, offset)[0]

    def name(data, offset):
        return data[offset : data.index(0, offset)]

    def table(data, offset, fmt):
        start, size = struct.unpack_from(">II", data, offset)
        return struct.iter_unpack(fmt, data[start : start + size])

    # Original Menu export-section bases for this build of main.sel.
    sections = {1: 0x81330000, 2: 0x81332120, 6: 0x81634120, 8: 0x81696040}
    exports = {
        name(main, word(main, 0x48) + n): (section, addend)
        for n, addend, section, _ in table(main, 0x40, ">4I")
    }
    imports = [exports[name(lib, word(lib, 0x54) + n)] for n, _, _ in table(lib, 0x4C, ">3I")]
    start, length = struct.unpack_from(">II", lib, word(lib, 0x0C) + 8)
    for external, offset in ((False, 0x30), (True, 0x38)):
        for at, info, addend in table(lib, offset, ">3I"):
            if not start <= at < start + length:
                continue
            index, kind = info >> 8, info & 255
            if external:
                section, value = imports[index]
                target = sections[section] + value + addend
            else:
                section = word(lib, word(lib, 0x0C) + 8 * index)
                if not section and index != 5:
                    raise ValueError("Unknown setup section")
                target = (base + section if section else 0x80AC4520) + addend
            if kind == 10:  # R_PPC_REL24
                delta = target - base - at
                if delta & 3 or not -(1 << 25) <= delta < (1 << 25):
                    raise ValueError("Out-of-range Wii branch")
                struct.pack_into(">I", text, at, (word(lib, at) & 0xFC000003) | (delta & 0x03FFFFFC))
            elif kind in (4, 6):  # R_PPC_ADDR16_LO / HA
                value = target if kind == 4 else (target + 0x8000) >> 16
                struct.pack_into(">H", text, at, value & 0xFFFF)
            elif kind == 1:
                struct.pack_into(">I", text, at, target)
            else:
                raise ValueError("Unsupported Wii code relocation")
    return base, start, length, text
