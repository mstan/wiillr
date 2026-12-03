# SPDX-License-Identifier: MIT
"""Produce the native catalog from original channel/system files and public source."""
from __future__ import annotations
import hashlib,json,os,re,subprocess,sys
from pathlib import Path
from build import ROOT,digest,find_tool,run
from product import load

DONORS={
    'recompcore':'https://github.com/chrissotraidis/RecompCore.git',
    'bluewake':'https://github.com/chrissotraidis/bluewake.git',
}

def original_wad_boot(source:Path,key_file:Path,output:Path,expected_title:str,expected_boot:str):
    from install_wad import decrypt,signature_base
    from wii_inputs import wad_metadata
    info=wad_metadata(source)
    if info['title_id']!=expected_title:raise ValueError('Original channel belongs to another title')
    raw=source.read_bytes();sections=info['sections']
    ticket=raw[sections['ticket']['offset']:sections['ticket']['offset']+sections['ticket']['size']]
    base=signature_base(ticket)
    if len(ticket)<base+0xb2 or ticket[base+0xb1]!=0:raise ValueError('Unsupported original ticket')
    title=int(info['title_id'],16)
    if int.from_bytes(ticket[base+0x9c:base+0xa4],'big')!=title:raise ValueError('Ticket/title mismatch')
    key=key_file.read_bytes()
    if len(key)!=16:raise ValueError('Invalid imported system data')
    title_key=decrypt(key,title.to_bytes(8,'big')+bytes(8),ticket[base+0x7f:base+0x8f]);del key
    offset=sections['content']['offset'];end=offset+sections['content']['size'];boot=None
    for item in info['contents']:
        amount=(item['size']+15)&~15
        if offset+amount>end:raise ValueError('Truncated channel content')
        content=decrypt(title_key,item['index'].to_bytes(2,'big')+bytes(14),raw[offset:offset+amount])[:item['size']]
        if hashlib.sha1(content).hexdigest()!=item['sha1']:raise ValueError('Original channel content hash differs')
        if item['index']==info['boot_index']:boot=content
        offset+=(amount+63)&~63
    del title_key
    if boot is None:raise ValueError('Original channel has no boot content')
    if hashlib.sha1(boot).hexdigest()!=expected_boot:raise ValueError('Select the supported original retail channel; patches are runtime mods')
    output.write_bytes(boot)
    return {'kind':'wad','sha256':digest(source),'title_id':info['title_id'],'boot_sha256':digest(output)}

def checkout(destination:Path,url:str,revision:str):
    import maintainer_tools
    from source_checkout import checkout_exact
    return checkout_exact(destination,url,revision)

def prepare(product:dict,source:Path,backup:Path|None,directory:Path,jobs:int)->Path:
    source=source.resolve(strict=True);directory=directory.resolve();directory.mkdir(parents=True,exist_ok=True)
    expected_boot=product.get('original',{}).get('boot_sha1','')
    if not re.fullmatch('[0-9a-f]{40}',expected_boot):raise ValueError('The title must declare its original boot identity')
    destination=directory/'source-inputs';destination.mkdir(exist_ok=True)
    stamp=destination/'inputs.json'
    source_identity={'path':str(source),'sha256':digest(source) if source.is_file() else None,
                     'boot':product['package']['Boot'],'original_boot_sha1':expected_boot,'generator_sha256':digest(Path(__file__))}
    if stamp.exists():
        previous=json.loads(stamp.read_text())
        if previous.get('recipe',{}).get('input')!=source_identity:raise ValueError('Source-input cache belongs to another original input')
        return destination
    specification=json.loads((ROOT/'tools/build-inputs.json').read_text());sources={}
    for name,url in DONORS.items():
        row=specification['providers'][name];path=destination/row['path']
        checkout(path,url,row['revision'])
        if name=='recompcore':
            run(['git','-C',str(path),'submodule','update','--init','--','Externals/xxhash/xxHash'])
        sources[row['path']]={'commit':row['revision'],'repository':url}
    extension='.exe' if os.name=='nt' else ''
    tools=directory/'source-tools'
    import maintainer_tools
    from native_toolchain import select
    environment,compiler_options=select(os.environ)
    run(['cmake','-S',str(ROOT),'-B',str(tools),'-G','Ninja','-C',str(ROOT/'cmake/ReleaseBuild.cmake'),
         '-DWIILLR_RELEASE_PRODUCT=wiillr','-DBUILD_TESTING=OFF','-DCMAKE_BUILD_TYPE=Release',
         *compiler_options,
         '-DWIILLR_DSP_DONOR_SOURCE='+str(destination/'deps/recompcore'),
         '-DWIILLR_DSP_HOST_SOURCE='+str(destination/'deps/bluewake')],environment=environment)
    run(['cmake','--build',str(tools),'--parallel',str(jobs),'--target','dolrecomp','wiillr-nand-setup'],environment=environment)
    setup=find_tool(tools,'wiillr-nand-setup',extension)
    compiler=find_tool(tools,'dolrecomp',extension)
    boot=destination/'original-boot.dol'
    relative=Path(product['package']['Boot'])
    if relative.is_absolute() or '..' in relative.parts or len(relative.parts)<5:raise ValueError('Invalid title boot path')
    title=relative.parts[1]+relative.parts[2]
    if source.is_file() and source.suffix.lower()=='.wad':
        if backup is None:raise ValueError('Channel preparation needs your original BootMii system backup')
        key=destination/'build-key.pending'
        if key.exists():raise ValueError('A previous key import needs review before resuming')
        try:
            run([str(setup),'import-system-key',str(backup.resolve(strict=True)),str(key)])
            original=original_wad_boot(source,key,boot,title,expected_boot)
        finally:
            if key.exists():key.unlink()
    else:
        from wii import boot_content
        nand=source
        if source.is_file():
            nand=directory/'source-nand'
            run([str(setup),'import',str(source),str(nand)])
        content,_,metadata=boot_content(nand,title)
        original_bytes=content.read_bytes()
        if hashlib.sha1(original_bytes).hexdigest()!=expected_boot:raise ValueError('Select the supported original system backup; patches are runtime mods')
        boot.write_bytes(original_bytes)
        original={'kind':'nand','title_id':metadata['title_id'],'boot_sha256':digest(boot)}
    catalog=destination/'catalog'
    if catalog.exists():raise ValueError('Incomplete catalog retained; use prepare_ppc directly to diagnose it')
    run([sys.executable,str(ROOT/'tools/prepare_ppc.py'),'--dol',str(boot),'--compiler',str(compiler),'--work-root',str(catalog)])
    files={str(p.relative_to(destination)).replace('\\','/'):digest(p)
           for p in catalog.rglob('*') if p.is_file() and 'temp' not in p.relative_to(catalog).parts}
    for name,url in DONORS.items():
        row=specification['providers'][name];path=destination/row['path']
        paths=subprocess.check_output(['git','-C',str(path),'ls-files','-z','--recurse-submodules']).split(b'\0')
        for item in paths:
            if item:
                file=path/os.fsdecode(item)
                if file.is_file():files[file.relative_to(destination).as_posix()]=digest(file)
    nested=destination/specification['providers']['recompcore-xxhash']['path']
    sources[specification['providers']['recompcore-xxhash']['path']]={'commit':subprocess.check_output(['git','-C',str(nested),'rev-parse','HEAD'],text=True).strip()}
    value={'schema':1,'files':files,'sources':sources,'catalog':{'path':'catalog','prepared_sha256':digest(catalog/'prepared.json')},
           'recipe':{'name':'original-channel-v1','input':source_identity,'original':original,'generator_sha256':digest(Path(__file__))}}
    pending=stamp.with_suffix('.pending');pending.write_text(json.dumps(value,indent=2)+'\n');pending.replace(stamp)
    return destination
