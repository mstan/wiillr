# SPDX-License-Identifier: GPL-3.0-or-later
"""Build a native catalog for Wii REL v3 files linked by the original program."""
from pathlib import Path
import hashlib
import json
import struct
import subprocess
import sys
import tempfile

from rso_functions import fields, write_map


def unpack(data, offset):
    return struct.unpack_from('>I', data, offset)[0]


def paired_forward_thunk(data, text, size, pc, pointers):
    """Two address-taken argument shims can tail-call different later functions."""
    if pc < 16 or pc+16 > size or pc-16 not in pointers:
        return False
    targets = []
    for start in (pc-16, pc):
        high, move, low, branch = struct.unpack_from('>4I', data, text+start)
        # lis base,ha / mr r4,r3 / addi r3,base,lo / b function
        base = (high >> 21) & 31
        if (not base or high & 0xfc1f0000 != 0x3c000000 or move != 0x7c641b78
                or low >> 16 != (0x3860 | base) or branch & 0xfe000003 != 0x48000000):
            return False
        target = start+12+(branch & 0x01fffffc)
        if target < pc+16 or target+8 > size or unpack(data, text+target) >> 16 != 0x9421:
            return False
        if unpack(data, text+target+4) != 0x7c0802a6:
            return False
        targets.append(target)
    return targets[0] != targets[1]


def sibling_tail(data, text, size, dst, prev):
    """Recognize adjacent argument setup thunks to the same earlier callee."""
    if prev & 0xfe000003 != 0x4a000000:
        return False
    callee = dst - 4 + (prev & 0x03fffffc) - 0x04000000
    if callee < 0:
        return False
    for pc in range(dst, size, 4):
        ins = unpack(data, text+pc)
        if ins & 0xfc1f0000 == 0x38000000 and 3 <= (ins >> 21 & 31) <= 10:
            continue  # li into an ABI argument register
        return (pc > dst and ins & 0xfe000003 == 0x4a000000
                and pc + (ins & 0x03fffffc) - 0x04000000 == callee)
    return False


def u8_members(data):
    """Read program entries by index. Archive names never become host paths."""
    if len(data) < 32:
        raise ValueError('Truncated U8 header')
    table, length, payload = struct.unpack_from('>III', data, 4)
    end = table + length
    if not (32 <= table <= end-12 and end <= payload <= len(data)):
        raise ValueError('Invalid U8 metadata bounds')
    root, parent, count = struct.unpack_from('>III', data, table)
    names = table + 12*count
    if root != 0x01000000 or parent or not count or names >= end:
        raise ValueError('Invalid U8 root')
    directories = [(0, count)]
    for i in range(1, count):
        while i >= directories[-1][1]:
            directories.pop()
        tag, offset, size = struct.unpack_from('>III', data, table+12*i)
        start = names + (tag & 0xffffff)
        stop = data.find(b'\0', start, end)
        if stop < 0:
            raise ValueError('Invalid U8 member name')
        if tag >> 24 == 1:
            if offset != directories[-1][0] or not i < size <= directories[-1][1]:
                raise ValueError('Invalid U8 directory')
            directories.append((i, size))
        elif tag >> 24 or offset < payload or offset+size > len(data):
            raise ValueError('Invalid U8 member bounds')
        elif data[start:stop].lower().endswith(b'.rel'):
            yield data[offset:offset+size]


def programs(raw):
    if raw[:4] == b'RARC':
        return members(raw)
    if raw[:4] == b'\x55\xaa\x38\x2d':
        return u8_members(raw)
    return (raw,)


def members(data):
    # RARC directory entries reference other nodes. Only the bounded file
    # payload matters here. Names are never used as host paths.
    if data[:4] != b'RARC' or unpack(data, 4) != len(data):
        raise ValueError('Invalid REL archive')
    info, start = struct.unpack_from('>II', data, 8)
    count, table, length, names = struct.unpack_from('>4I', data, info+8)
    strings = data[info+names:info+names+length]
    if len(strings) != length or info+table+20*count > len(data):
        raise ValueError('Truncated archive tables')
    for i in range(count):
        flags, name, offset, size = struct.unpack_from('>HHII', data, info+table+20*i+4)
        if flags & 0x200:
            continue
        end = strings.index(b'\0', name)
        if strings[name:end].lower().endswith(b'.rel'):
            pos = info+start+offset
            if not size or pos+size > len(data):
                raise ValueError('Truncated archived module')
            yield data[pos:pos+size]


def relocations(data, head):
    if head[11] % 8 or head[10]+head[11] > len(data):
        raise ValueError('Invalid import table')
    for pos in range(head[10], head[10]+head[11], 8):
        owner, cursor = struct.unpack_from('>II', data, pos)
        section = offset = 0
        while True:
            delta, kind, target, value = struct.unpack_from('>HBBI', data, cursor)
            cursor += 8
            offset += delta
            if kind == 203:
                break
            if kind == 202:
                section, offset = target, 0
            elif kind not in (0, 201):
                yield section, offset, kind, owner, target, value


def load(profile, source):
    from recomp_compression import LZ10, YAZ0, decode
    modules = {}
    for i, item in enumerate(profile['inputs']):
        raw = (source/f'module-{i}.bin').read_bytes()
        if hashlib.sha256(raw).hexdigest() != item['sha256']:
            raise ValueError('REL input differs from declared revision')
        # A one-byte LZ10 marker alone is ambiguous with a raw module ID.
        # Decode only a declared wrapper, after checking the original file.
        if item.get('compression') == 'lz10':
            raw = decode(LZ10, raw, 8 << 20)[0]
        elif item.get('compression') is not None:
            raise ValueError('Unsupported REL input compression')
        for payload in programs(raw):
            data = decode(YAZ0, payload, 8 << 20)[0] if payload[:4] == b'Yaz0' else payload
            h = struct.unpack_from('>19I', data)
            ident = h[0]
            if not ident or ident in modules or h[7] != 3 or h[4] != 76 or h[12] >> 8 != 0x010101:
                raise ValueError(f'Invalid or duplicate REL v3 module {ident}')
            text, size = struct.unpack_from('>II', data, h[4]+8)
            if (not 2 <= h[3] <= 4096 or text-1 < h[4]+8*h[3] or text & 3 != 1 or
                    not size or size % 4 or text-1+size > len(data)):
                raise ValueError('Invalid REL text')
            modules[ident] = (data, h, text-1, size)
    if len(modules) != profile['count']:
        raise ValueError('Incomplete REL catalog')
    return modules


def main(product, source, tool, output, dol_symbols, compression, build):
    bindings = build/'rel-decoder'
    subprocess.run([sys.executable, '-B', compression/'tools/build_decoder.py',
                    '--target-dir', build/'shared-compression/cargo',
                    '--python-dir', bindings], check=True)
    sys.path.insert(0, str(bindings))
    profile = json.loads(product.read_bytes())['original']['disc']['rel']
    modules = load(profile, source)
    starts = {i:set(h[13:16]) for i, (_,h,_,_) in modules.items()}
    pointers = {i:set() for i in modules}
    # REL24 branches to another image are rebound by OSLink. Their stored
    # displacement can look like a forward jump across callback entries.
    external_tails = {i:set() for i in modules}
    switch_cases = {i:set() for i in modules}
    for data, h, text, size in modules.values():
        for section, offset, kind, target, index, value in relocations(data, h):
            if (section == 1 and kind == 10 and target != h[0] and offset + 4 <= size
                    and unpack(data, text+offset) & 0xfc000003 == 0x48000000):
                external_tails[h[0]].add(offset+4)
            if target and index == 1:
                if kind == 1:
                    pointers[target].add(value)
                elif kind in (4,5,6,10):
                    starts[target].add(value)
        # A compare tree can jump forward to a case immediately after a
        # different case's blr. Defer that weak entry hint until its target:
        # a conditional branch reaching it or beyond still needs the same body.
        # Calls, prologues, relocations and callback evidence remain independent.
        forward_tails = set()
        branch_end = 0
        switch_end = 0
        for pc in range(0, size, 4):
            if pc < switch_end:
                switch_cases[h[0]].add(pc)
            if pc in forward_tails and pc > branch_end:
                starts[h[0]].add(pc)
            word = unpack(data, text+pc)
            if word == 0x4e800420 and pc >= 8:  # bctr
                load_ins = unpack(data, text+pc-8)
                move = unpack(data, text+pc-4)
                # A virtual tail call ends the callback. A bounded indexed
                # jump instead owns the case labels up to its default arm,
                # even where the preceding case returned independently.
                if move == 0x7d8903a6 and load_ins >> 16 == 0x818c:
                    external_tails[h[0]].add(pc+4)
                elif (move & 0xfc1fffff == 0x7c0903a6
                      and load_ins & 0xfc0007ff == 0x7c00002e
                      and (load_ins ^ move) & 0x03e00000 == 0):
                    switch_end = branch_end
            # Relative bc without link, positive BD, BO actually conditional.
            if word & 0xfc008003 == 0x40000000 and word & 0x02800000 != 0x02800000:
                end = pc + (word & 0x7ffc)
                if end < size:
                    branch_end = max(branch_end, end)
            if word & 0xfc000002 == 0x48000000:
                # Include tail-call destinations of callback thunks. A
                # relocated branch initially has a zero displacement.
                disp = ((word & 0x03fffffc) ^ 0x02000000) - 0x02000000
                dst = pc + disp
                if disp and 0 <= dst < size:
                    prev = unpack(data, text+dst-4) if dst else 0
                    if word & 1 or prev == 0x48000000 or unpack(data, text+dst) >> 16 == 0x9421:
                        starts[h[0]].add(dst)
                    elif prev == 0x4e800020 or (disp > 0 and sibling_tail(data, text, size, dst, prev)):
                        if disp > 0:
                            forward_tails.add(dst)
                        else:
                            starts[h[0]].add(dst)
            if pc and unpack(data, text+pc-4) == 0x4e800020 and word >> 16 == 0x9421:
                starts[h[0]].add(pc)
    declarations, refs, entries, includes = [], [], [], []
    location = 0x70000000
    for ident, (data, h, text, size) in sorted(modules.items()):
        dest = output/str(ident)
        if location+len(data) >= 0x80000000:
            raise ValueError('REL catalog address limit exceeded')
        # A tail call to an earlier function (often the common destructor)
        # can span most of a module. Don't discard callback table entries
        # after a return, a tail branch or at an ABI stack-frame prologue.
        for pc in pointers[ident]:
            if pc < 4 or pc >= size or pc in switch_cases[ident]:
                continue
            prev = unpack(data, text+pc-4)
            # Address-taken leaf functions may follow up to three words
            # of zero padding to the next 16-byte boundary. Require the
            # preceding routine to terminate before accepting that gap.
            if not prev and not (text+pc) % 16:
                for back in (8, 12, 16):
                    if pc < back:
                        break
                    end = unpack(data, text+pc-back)
                    if end:
                        if end in (0x4e800020, 0x4e800420) or end & 0xfc000003 == 0x48000000:
                            starts[ident].add(pc)
                        break
            first = unpack(data, text+pc)
            # A forward skip over another case is part of the same
            # switch. Require paired, address-taken shims for forward tails.
            thunk = prev == 0x48000000 or prev & 0xfe000003 == 0x4a000000
            if pc in external_tails[ident] or prev == 0x4e800020 or thunk or first >> 16 == 0x9421 or \
                    paired_forward_thunk(data, text, size, pc, pointers[ident]):
                starts[ident].add(pc)
        symbols = write_map(data, text, size, starts[ident], pointers[ident], location+text, dest)
        path = dest/'input.rel'
        path.write_bytes(data)
        # Changing one module or the adapter must not rebuild every
        # translation unit. Only publish changed sources after emission.
        with tempfile.TemporaryDirectory(dir=dest) as stage:
            subprocess.run([tool,'function-native-rel','--guarded-addresses',path,symbols,stage,
                            hex(location),dol_symbols], check=True)
            for generated in Path(stage).iterdir():
                target = dest/generated.name
                if not target.is_file() or generated.read_bytes() != target.read_bytes():
                    generated.replace(target)
        location += (len(data)+0xffff) & ~0xffff
        declarations.append(f'extern const DrNativeRelCode dr_native_rel_code_{ident};')
        refs.append(f'&dr_native_rel_code_{ident}')
        entries.append('{'+fields((text,h[3],h[8],0,*h[13:16]))+'}')
        includes.append('include("$'+'{CMAKE_CURRENT_LIST_DIR}/'+str(ident)+'/native_rel_sources.cmake")')
    (output/'rso.inc').write_text('#define WIILLR_REL_V3 1\n'+'\n'.join(declarations)+
        '\nstatic const DrNativeRelCode* const dr_native_rel_codes[]={'+','.join(refs)+'};\n'
        'static const WiiRso rso_catalog[]={\n'+',\n'.join(entries)+'};\n',encoding='ascii')
    (output/'rso.cmake').write_text('\n'.join(includes)+'\n',encoding='ascii')


if __name__ == '__main__':
    main(*map(Path,sys.argv[1:]))
