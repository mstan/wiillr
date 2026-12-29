# SPDX-License-Identifier: GPL-3.0-or-later
"""Adapt declared RSO v1 objects to the shared relocatable function emitter.

The private REL carries only text, instruction fixups and switch destinations.
It never enters the game. The original RSO loader runs normally.
"""
from pathlib import Path
import hashlib
import json
import struct
import subprocess
import sys


def table(data, offset, size, width):
    if offset+size > len(data):
        raise ValueError('Truncated RSO table')
    return struct.iter_unpack('>'+'I'*width, data[offset:offset+size])


def string(data, start):
    return data[start:data.index(b'\0', start)]


def exports(data):
    h = struct.unpack_from('>22I', data)
    return {string(data, h[18]+name): (section, offset)
            for name,offset,section,_ in table(data,h[16],h[17],4)}


def fields(values):
    return ','.join(f'0x{x:x}u' for x in values)


def write_map(data,text,size,starts,pointers,location,output):
    # A pointer inside a local branch span can be a switch label. Keep it
    # in the body and let the shared emitter resolve indirect branches.
    code = data[text:text+size]
    interior = set()
    for pc,(ins,) in enumerate(struct.iter_unpack('>I',code)):
        if ins>>26 not in (16,18) or ins&3:
            continue
        sign = 1 << (15 if ins>>26==16 else 25)
        dst = pc*4 + ((ins & (sign*2-1)) ^ sign) - sign
        lo,hi = sorted((pc*4,dst))
        interior.update(p for p in pointers if lo<p<=hi)
    starts.update(pointers-interior)
    if any(pc%4 or pc>=size for pc in starts|pointers):
        raise ValueError('Invalid module text target')
    starts = sorted(starts)
    output.mkdir(parents=True,exist_ok=True)
    mapping = output/'symbols.txt'
    mapping.write_text(''.join(
        f'fn_{location+pc:08X} = .text:0x{pc:08X}; // type:function size:0x{end-pc:X} scope:global align:4\n'
        for pc,end in zip(starts,starts[1:]+[size])),encoding='ascii')

    return mapping


def emit(data, ident, symbols, tool, output, dol_symbols, location):
    h = struct.unpack_from('>22I', data)
    if h[6]!=1 or h[8]>>8!=0x010101 or h[3]!=0x58 or h[2]<7:
        raise ValueError('Unsupported RSO layout')
    sections = list(table(data,h[3],8*h[2],2))
    text, size = sections[1]
    if text<h[3]+8*h[2] or text+size>len(data) or (size|text)&3 or not 0<size or location+size>0x80000000:
        raise ValueError('Invalid RSO text section')
    bss, = [i for i,(pos,n) in enumerate(sections) if not pos and n]
    if bss!=6:
        raise ValueError('Unsupported RSO BSS index')
    imports = [string(data,h[21]+name) for name,_,_ in table(data,h[19],h[20],3)]
    starts = set(h[9:12]) | {off for sec,off in exports(data).values() if sec==1}
    pointers = set()
    operands = []
    for external,index in enumerate((12,14)):
        for at,info,addend in table(data,h[index],h[index+1],3):
            target, kind = info>>8, info&255
            if not external and target==1:
                if kind==1:
                    pointers.add(addend)
                elif kind in (4,6,10):
                    starts.add(addend)
            if not text<=at<text+size:
                continue
            if kind not in (4,6,10):
                raise ValueError(f'Unsupported RSO instruction relocation {kind}')
            if external:
                value = symbols[imports[target]] + addend
                section = 0
            else:
                if not 1<=target<=bss or (kind==10 and target!=1):
                    raise ValueError('Unsupported internal RSO target')
                value,section = addend,target
            operands.append((at-text,kind,section,value))
    mapping = write_map(data,text,size,starts,pointers,location,output)

    # Section 2 carries only text-pointer fixups, never game data.
    buf = bytearray(128) + data[text:text+size] + bytearray(4*len(pointers))
    imp = len(buf)
    buf += bytearray(16)
    struct.pack_into('>I8xII8xI4xIII',buf,0,ident,3,0x40,1,len(buf),imp,16)
    struct.pack_into('>BBBxIII',buf,0x30,1,1,1,*h[9:12])
    struct.pack_into('>IIII',buf,0x48,129,size,128+size,4*len(pointers))

    def record(delta,kind,target=0,value=0):
        buf.extend(struct.pack('>HBBI',delta,kind,target,value))

    for idx,mod in enumerate((ident,0)):
        struct.pack_into('>II',buf,imp+8*idx,mod,len(buf))
        record(0,202,1)
        prev = 0
        for at,kind,section,value in sorted(operands):
            if bool(section)==bool(mod):
                # REL delta fields are 16-bit even for larger RSO objects.
                while at-prev>0xffff:
                    record(0xfffc,201)  # R_DOLPHIN_NOP
                    prev+=0xfffc
                record(at-prev,kind,section,value)
                prev = at
        if mod and pointers:
            record(0,202,2)
            for j,p in enumerate(sorted(pointers)):
                record(4 if j else 0,1,1,p)
        record(0,203)
    path = output/'code.rel'
    path.write_bytes(buf)
    subprocess.run([tool,'function-native-rel','--guarded-addresses',path,mapping,output,
                    hex(location-128),dol_symbols], check=True)
    checks = ',\n'.join('    {'+fields((kind,section,value))+'}'
                         for _,kind,section,value in sorted(operands))
    offsets = [p for p,_ in sections[:bss+1]]
    return f'''extern const DrNativeRelCode dr_native_rel_code_{ident};
static const WiiRsoFixup rso_fixups_{ident}[] = {{
{checks}
}};
''', ('{'+fields((text,h[2],h[7],bss,*h[9:12],len(operands),h[13]))+
      ',{'+fields(offsets)+'},rso_fixups_'+str(ident)+'}'), size


def main(product,source,tool,output,dol_symbols):
    profile = json.loads(product.read_bytes())['original']['disc']['rso']
    sections = {int(k):int(v,0) for k,v in profile['sections'].items()}

    def read(i):
        data = (source/f'module-{i}.bin').read_bytes()
        if hashlib.sha256(data).hexdigest()!=profile['inputs'][i]['sha256']:
            raise ValueError('RSO input does not match declared revision')
        return data

    symbols = {name:sections[sec]+off for name,(sec,off) in exports(read(0)).items() if sec in sections}
    declarations,modules,entries,includes = [],[],[],[]
    location = 0x70010000
    for i in range(1,len(profile['inputs'])):
        decl,entry,size = emit(read(i),i,symbols,tool,output/str(i),dol_symbols,location)
        location += (size+0xffff)&~0xffff
        declarations.append(decl)
        modules.append(f'&dr_native_rel_code_{i}')
        entries.append(entry)
        includes.append('include("$' + '{CMAKE_CURRENT_LIST_DIR}/'+str(i)+'/native_rel_sources.cmake")\n')
    (output/'rso.inc').write_text(''.join(declarations)+
        'static const DrNativeRelCode* const dr_native_rel_codes[]={'+','.join(modules)+'};\n'
        'static const WiiRso rso_catalog[]={\n'+',\n'.join(entries)+'};\n',encoding='ascii')
    (output/'rso.cmake').write_text(''.join(includes),encoding='ascii')


if __name__=='__main__':
    main(*map(Path,sys.argv[1:]))
