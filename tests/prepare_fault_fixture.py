# SPDX-License-Identifier: GPL-3.0-or-later
"""Generate original synthetic guest instructions with the real page compiler."""
from pathlib import Path
import hashlib,json,re,struct,subprocess,sys

compiler=Path(sys.argv[1]);out=Path(sys.argv[2]);out.mkdir(parents=True,exist_ok=True)
engine=Path(__file__).resolve().parents[1]
page=bytearray(4096)
for offset,opcode in ((0,0x8c640004),(0x20,0x84640004),(0x40,0x94640004),(0x60,0x90640000)):
    struct.pack_into('>III',page,offset,opcode,0x38a50001,0x4e800020) # lbzu/lwzu/stwu; addi; blr
dol=bytearray(0x100)+page
for offset,value in ((0,0x100),(0x48,0x80004000),(0x90,4096),(0xe0,0x80004000)):
    struct.pack_into('>I',dol,offset,value)
identity=hashlib.sha256(dol+Path(__file__).read_bytes()+compiler.read_bytes()).hexdigest()[:16]
work=out/identity;work.mkdir(exist_ok=True)
original=work/'synthetic.dol'
if not original.exists():original.write_bytes(dol)
assert original.read_bytes()==dol
prepared=work/'prepared'
if not (prepared/'prepared.json').exists():
    subprocess.run([sys.executable,'-B',str(engine/'tools/prepare_ppc.py'),'--dol',str(original),
                    '--compiler',str(compiler),'--work-root',str(prepared)],check=True)
chunks=list((prepared/'generated/chunks').glob('*.c'));assert len(chunks)==1
text=chunks[0].read_text();name=re.search(r'void (func_80004000_h[A-Z0-9]+)\(CPUState\* ctx\)',text)[1]
wrapper='#include "'+chunks[0].as_posix()+'"\nvoid wii_fault_fixture(CPUState* cpu){'+name+'(cpu);}\n'
target=out/'fault_fixture.c'
if not target.exists() or target.read_text()!=wrapper:target.write_text(wrapper)
