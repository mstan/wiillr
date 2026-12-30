# SPDX-License-Identifier: MIT
"""Produce the native catalog from original disc/channel/system files and public source."""
from __future__ import annotations
import hashlib,json,os,re,subprocess,sys,tempfile
from pathlib import Path
from build import ROOT,digest,find_tool,run
from product import load

DONORS={
    'recompcore':'https://github.com/chrissotraidis/RecompCore.git',
    'bluewake':'https://github.com/chrissotraidis/bluewake.git',
}

def decode_program(raw:bytes,description:dict)->bytes:
    if hashlib.sha1(raw).hexdigest()!=description['sha1']:raise ValueError('Unsupported original program content')
    if description.get('compression')=='lz11':
        from recomp_compression import LZ11, decode
        if not raw or raw[0]!=0x11:raise ValueError('Original program compression differs')
        return decode(LZ11, raw, 64 << 20)[0]
    if description.get('compression') is None:return raw
    raise ValueError('Unsupported program compression')

def original_wad_boot(source:Path,key_file:Path,output:Path,expected_title:str,expected_boot:str,program:dict|None=None):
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
    offset=sections['content']['offset'];end=offset+sections['content']['size'];boot=None;selected=None
    for item in info['contents']:
        amount=(item['size']+15)&~15
        if offset+amount>end:raise ValueError('Truncated channel content')
        content=decrypt(title_key,item['index'].to_bytes(2,'big')+bytes(14),raw[offset:offset+amount])[:item['size']]
        if hashlib.sha1(content).hexdigest()!=item['sha1']:raise ValueError('Original channel content hash differs')
        if item['index']==info['boot_index']:boot=content
        if program and item['index']==program['content_index']:selected=decode_program(content,program)
        offset+=(amount+63)&~63
    del title_key
    if boot is None:raise ValueError('Original channel has no boot content')
    if hashlib.sha1(boot).hexdigest()!=expected_boot:raise ValueError('Select the supported original retail channel; patches are runtime mods')
    if program and selected is None:raise ValueError('Original channel program content is missing')
    output.write_bytes(selected if program else boot)
    return {'kind':'wad','sha256':digest(source),'title_id':info['title_id'],'boot_sha256':digest(output)}

def checkout(destination:Path,url:str,revision:str):
    import maintainer_tools
    from source_checkout import checkout_exact
    return checkout_exact(destination,url,revision)

def original_programs(product:dict,directory:Path,providers:dict|None=None)->list[dict]:
    """Every composed title supplies its original-program identity as data."""
    from provider_provenance import resolve_consumer
    descriptions=[product]
    for name,provider in (providers if providers is not None else resolve_consumer(product,directory/'source-providers')).items():
        if not name.startswith('title:'):continue
        path=Path(provider['path'])/'product.json'
        descriptions.append(json.loads(path.read_text(encoding='utf-8')))
    result=[]
    for description in descriptions:
        relative=Path(description['package']['Boot'])
        if relative.is_absolute() or '..' in relative.parts or len(relative.parts)!=5 or relative.parts[0]!='title':
            raise ValueError('Invalid title boot path')
        title=(relative.parts[1]+relative.parts[2]).lower()
        expected=description.get('original',{}).get('boot_sha1','')
        if not re.fullmatch('[0-9a-f]{16}',title) or not re.fullmatch('[0-9a-f]{40}',expected):
            raise ValueError('Each composed title must declare its original program identity')
        original=description['original']
        row={'title_id':title,'boot_sha1':expected,'program':original.get('program'),
             'code_ranges':original.get('code_ranges',[])}
        if description['package'].get('Import')=='disc':
            disc=original.get('disc',{})
            if (not re.fullmatch('[A-Z0-9]{6}',disc.get('id','')) or
                    any(type(disc.get(k)) is not int or not 0<=disc[k]<=255 for k in ('number','revision')) or
                    not re.fullmatch('[0-9a-f]{64}',disc.get('dol_sha256','')) or
                    title!='00010000'+disc['id'][:4].encode('ascii').hex() or row['program']):
                raise ValueError('Invalid original Wii disc identity')
            if 'secondary_dol' in disc:
                secondary=disc['secondary_dol']
                if (not isinstance(secondary,dict) or not isinstance(secondary.get('path'),str) or
                        not re.fullmatch(r'sys/(?:[\w.-]+/)*[\w.-]+\.dol',secondary['path'],re.I) or
                        any(part in ('.','..') for part in secondary['path'].split('/')) or
                        secondary['path'].lower()=='sys/main.dol' or
                        not isinstance(secondary.get('sha256'),str) or
                        not re.fullmatch('[0-9a-f]{64}',secondary['sha256'])):
                    raise ValueError('Invalid secondary Wii disc executable identity')
            row['disc']={**disc,'ios':int(description['package']['Ios']),'group_id':int(description['package']['Gid'])}
        if row['program'] and (not re.fullmatch('[0-9a-f]{40}',row['program'].get('sha1','')) or
                               not isinstance(row['program'].get('content_index'),int)):
            raise ValueError('Invalid original program content identity')
        if any(old['title_id']==title and old!=row for old in result):
            raise ValueError('Conflicting original program identities')
        if row not in result:result.append(row)
    return result

def disc_modules(disc):
    if 'rso' in disc and 'rel' in disc:
        raise ValueError('Mixed REL and RSO catalogs are not supported')
    return disc.get('rel',disc.get('rso',{})).get('inputs',[])


def read_disc(reader:Path,source:Path,common_key:Path|None,program:dict,directory:Path):
    """Keep the supported DOL and declared native module inputs. No keys or disc contents in receipts."""
    expected=program['disc']
    with tempfile.TemporaryDirectory(dir=directory) as tmp:
        dest=Path(tmp)/'inspection'
        cmd=[str(reader),'inspect',str(source)]
        if common_key:cmd.append(str(common_key.resolve(strict=True)))
        modules=disc_modules(expected)
        for item in modules:cmd.extend(['--module',item['path']])
        report=json.loads(subprocess.check_output([*cmd,'--extract',str(dest)]))
        boot=dest/'sys/main.dol'
        if (report['disc_id']!=expected['id'] or report['disc_number']!=expected['number'] or
                report['revision']!=expected['revision'] or report['title_id']!=program['title_id'] or
                int(report['ios'],16)!=0x100000000+expected['ios'] or report['group_id']!=expected['group_id'] or
                report['executables'][0]['sha1']!=program['boot_sha1'] or digest(boot)!=expected['dol_sha256']):
            raise ValueError('Select the supported original Wii disc and revision')
        if 'secondary_dol' in expected:
            secondary=expected['secondary_dol']
            matches=[item for item in report['executables'][1:] if item['path']==secondary['path']]
            if len(matches)!=1:raise ValueError('Expected one secondary executable '+secondary['path'])
            path=dest/secondary['path']
            data=path.read_bytes()
            if (len(data)!=matches[0]['size'] or hashlib.sha1(data).hexdigest()!=matches[0]['sha1'] or
                    hashlib.sha256(data).hexdigest()!=secondary['sha256']):
                raise ValueError('Wrong secondary executable '+secondary['path'])
            path.replace(directory/'secondary-0.dol')
            loader=dest/'apploader.img'
            if (loader.stat().st_size!=report['apploader']['size'] or
                    hashlib.sha1(loader.read_bytes()).hexdigest()!=report['apploader']['sha1']):
                raise ValueError('Wrong disc loader input')
            loader.replace(directory/'apploader.img')
        for i,item in enumerate(modules):
            path=dest/f'module-{i}.bin'
            if digest(path)!=item['sha256']:raise ValueError('Wrong original module '+item['path'])
            path.replace(directory/path.name)
        return boot.read_bytes(),dict(kind='disc',title_id=program['title_id'],boot_sha256=expected['dol_sha256'],
                                      apploader=report['apploader'],game_partition=report['game_partition'])

def prepare(product:dict,source:Path,backup:Path|None,directory:Path,jobs:int,common_key:Path|None=None)->Path:
    source=source.resolve(strict=True);directory=directory.resolve();directory.mkdir(parents=True,exist_ok=True)
    programs=original_programs(product,directory)
    disc='disc' in programs[0]
    if disc and (len(programs)!=1 or backup or not source.is_file()):
        raise ValueError('A disc product requires a single original Wii disc image')
    if common_key and not disc:raise ValueError('--common-key is for disc products')
    channel=not disc and source.is_file() and source.suffix.lower()=='.wad'
    if channel and backup is None:raise ValueError('Channel preparation needs your original BootMii system backup')
    system=(backup.resolve(strict=True) if channel else source)
    from wii import boot_content
    directory_programs=[]
    if system.is_dir():
        for program in programs:
            content,tmd,metadata=boot_content(system,program['title_id'])
            directory_programs.append({'title_id':program['title_id'],'boot_sha256':digest(content),'tmd_sha256':digest(tmd)})
            if program['program']:
                item=next(c for c in metadata['contents'] if c['index']==program['program']['content_index'])
                path=content.parent/(item['id']+'.app')
                directory_programs[-1]['program_sha256']=digest(path)
    source_identity={'path':str(source),'sha256':digest(source) if source.is_file() else None,
                     'system_sha256':digest(system) if not disc and system.is_file() else None,
                     'programs':programs,'directory_programs':directory_programs,
                     'generator_sha256':{name:digest(ROOT/'tools'/name) for name in ('source_inputs.py','prepare_ppc.py')}}
    if any((entry.get('program') or {}).get('compression') == 'lz11' for entry in programs):
        core = Path(os.environ.get('WIILLR_COMPRESSION_SOURCE_DIR', ROOT / 'external/recomp-compression-core'))
        bindings = directory / 'compression'
        subprocess.run([sys.executable, '-B', str(core / 'tools/build_decoder.py'),
                        '--target-dir', str(directory / 'cpu/shared-compression/cargo'),
                        '--python-dir', str(bindings)], check=True)
        sys.path.insert(0, str(bindings))
        import recomp_compression
        source_identity["generator_sha256"]["compression_binding"] = digest(Path(recomp_compression.__file__))
        source_identity["generator_sha256"]["compression_runtime"] = digest(Path(recomp_compression.__file__).with_name(recomp_compression._LIB))
    import maintainer_tools
    source_identity['overlay_generator_sha256']=digest(maintainer_tools.ROOT/'gen_overlay_module.py')
    compiler_root=Path(os.environ.get('WIILLR_POWERPC_SOURCE_DIR',ROOT/'external/powerpc-recomp-core'))
    compiler_files=subprocess.check_output(['git','-C',str(compiler_root),'ls-files','-z','--','src','include','CMakeLists.txt','cmake']).split(b'\0')
    compiler_identity=hashlib.sha256()
    for name in sorted(filter(None,compiler_files)):
        path=compiler_root/os.fsdecode(name)
        if path.is_file():compiler_identity.update(name+b'\0'+bytes.fromhex(digest(path)))
    source_identity['compiler_sources_sha256']=compiler_identity.hexdigest()
    if disc:
        for name in ('src/disc.cpp','src/disc_image.cpp','tools/build-inputs.json'):
            source_identity['generator_sha256'][name]=digest(ROOT/name)
    key=hashlib.sha256(json.dumps(source_identity,sort_keys=True).encode()).hexdigest()[:20]
    destination=directory/'source-inputs'/key;destination.mkdir(parents=True,exist_ok=True)
    stamp=destination/'inputs.json'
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
    from provider_provenance import PROVIDERS,resolve,cmake_definitions
    definitions=[name+'='+os.environ[name] for name in PROVIDERS.values() if os.environ.get(name)]
    definitions+=['WIILLR_DSP_DONOR_SOURCE='+str(destination/'deps/recompcore'),
                  'WIILLR_DSP_HOST_SOURCE='+str(destination/'deps/bluewake')]
    providers=resolve(ROOT,None,False,definitions)
    run(['cmake','-S',str(ROOT),'-B',str(tools),'-G','Ninja','-C',str(ROOT/'cmake/ReleaseBuild.cmake'),
         '-DWIILLR_RELEASE_PRODUCT=wiillr','-DBUILD_TESTING=OFF','-DCMAKE_BUILD_TYPE=Release',
         '-DWIILLR_SOURCE_TOOLS_ONLY=ON',
         *compiler_options,
         *['-D'+value for value in cmake_definitions(providers)]],environment=environment)
    reader='wiillr-disc-image' if disc else 'wiillr-nand-setup'
    run(['cmake','--build',str(tools),'--parallel',str(jobs),'--target','dolrecomp',reader],environment=environment)
    setup=find_tool(tools,reader,extension)
    compiler=find_tool(tools,'dolrecomp',extension)
    # Both products compose their partner's native code. Read those original
    # programs from the same system backup, never from a private catalog.
    nand=system
    if not disc and system.is_file():
        nand=directory/'source-nand'
        if not nand.exists():run([str(setup),'import',str(system),str(nand)])
    from wii import boot_content
    originals=[];boots=[]
    for index,program in enumerate(programs):
        title=program['title_id'];expected_boot=program['boot_sha1']
        boot=destination/('original-'+title+'.dol')
        if disc:
            data,original=read_disc(setup,source,common_key,program,destination)
            boot.write_bytes(data)
        elif channel and index==0:
            key=destination/'build-key.pending'
            if key.exists():raise ValueError('A previous key import needs review before resuming')
            try:
                run([str(setup),'import-system-key',str(system),str(key)])
                original=original_wad_boot(source,key,boot,title,expected_boot,program['program'])
            finally:
                if key.exists():key.unlink()
        else:
            content,tmd,metadata=boot_content(nand,title)
            original_bytes=content.read_bytes()
            if hashlib.sha1(original_bytes).hexdigest()!=expected_boot:
                raise ValueError('Select a backup containing the supported original program '+title)
            if program['program']:
                item=next(c for c in metadata['contents'] if c['index']==program['program']['content_index'])
                if item['flags']&0x8000:raise ValueError('Original executable content must be title-owned')
                content_program=content.parent/(item['id']+'.app');raw=content_program.read_bytes()
                if len(raw)!=item['size'] or hashlib.sha1(raw).hexdigest()!=item['sha1']:raise ValueError('Original executable differs from its metadata')
                original_bytes=decode_program(raw,program['program'])
            boot.write_bytes(original_bytes)
            original={'kind':'nand','title_id':metadata['title_id'],'tmd_sha256':digest(tmd),'boot_sha256':digest(boot)}
        originals.append(original);boots.extend(['--dol',str(boot)])
        if disc and 'secondary_dol' in program['disc']:
            boots.extend(['--dol',str(destination/'secondary-0.dol'),'--apploader',str(destination/'apploader.img')])
        for start,end in program['code_ranges']:
            boots.extend(['--program-code-range',str(boot),str(start),str(end)])
    catalog=destination/'catalog'
    if catalog.exists():raise ValueError('Incomplete catalog retained; use prepare_ppc directly to diagnose it')
    run([sys.executable,str(ROOT/'tools/prepare_ppc.py'),*boots,'--compiler',str(compiler),'--work-root',str(catalog)])
    files={str(p.relative_to(destination)).replace('\\','/'):digest(p)
           for p in catalog.rglob('*') if p.is_file() and 'temp' not in p.relative_to(catalog).parts}
    if disc:
        if 'secondary_dol' in programs[0]['disc']:
            files['apploader.img']=digest(destination/'apploader.img')
            files['secondary-0.dol']=programs[0]['disc']['secondary_dol']['sha256']
        for i,item in enumerate(disc_modules(programs[0]['disc'])):
            files[f'module-{i}.bin']=item['sha256']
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
           'recipe':{'name':'original-programs-v2','input':source_identity,'originals':originals,'generator_sha256':digest(Path(__file__))}}
    pending=stamp.with_suffix('.pending');pending.write_text(json.dumps(value,indent=2)+'\n');pending.replace(stamp)
    return destination
