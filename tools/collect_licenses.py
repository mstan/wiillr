#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Collect notices for the files actually staged in a Wii desktop package.

The validate-before-staging flow and SOURCES.md/dependencies.json layout follow
gbarecomp/tools/collect_licenses.py at b2c15e27862c8db12f46892ad17e0e12f7d43feb.
This Wii adapter selects dependencies from the completed binary/asset closure.
It performs no downloads and never guesses a license for an unknown payload.
"""
from __future__ import annotations

import hashlib
import json
from pathlib import Path
import re
import shutil


class NoticeError(ValueError):
    pass


LIBRARIES = {
    'recomp_compression_core': 'provider-recomp-compression-core',
    'librecomp_compression_core': 'provider-recomp-compression-core',
    'webgpu_dawn': 'Dawn', 'libwebgpu_dawn': 'Dawn',
    'dxcompiler': 'DirectXShaderCompiler', 'dxil': 'DirectXShaderCompiler-dxil',
    'libstdc++-6': 'gcc-runtime', 'libstdc++': 'gcc-runtime',
    'libgcc_s_seh-1': 'gcc-runtime', 'libgcc_s': 'gcc-runtime',
    'libwinpthread-1': 'winpthreads', 'libwinpthread': 'winpthreads',
    'sdl3': 'SDL3', 'libsdl3': 'SDL3',
    'libzstd': 'zstd', 'libbz2-1': 'bzip2', 'libbz2': 'bzip2',
    'libpng16-16': 'libpng', 'libpng16': 'libpng',
    'zlib1': 'zlib', 'libz': 'zlib',
    'libsqlite3-0': 'SQLite', 'libsqlite3': 'SQLite',
    'msvcp140': 'Microsoft-VC-Runtime',
    'msvcp140_atomic_wait': 'Microsoft-VC-Runtime',
    'vcruntime140': 'Microsoft-VC-Runtime',
    'vcruntime140_1': 'Microsoft-VC-Runtime',
}
FONT_SETS = {
    'LatoLatin-Regular.ttf': 'Lato', 'LatoLatin-Bold.ttf': 'Lato',
    'NotoSansSymbols2-Regular.ttf': 'NotoSansSymbols2',
    'OpenMoji-black-glyf.ttf': 'OpenMoji',
}
UI_IMAGES = {'brand_mark.tga', 'verdict_bad.tga', 'verdict_none.tga',
             'verdict_ok.tga', 'verdict_warn.tga'}
# Runtime code a Windows GNU toolchain links into a program rather than ships as
# a DLL. Each marker is a literal from that runtime's own source, so a hit is
# positive evidence; DLL copies are covered through LIBRARIES and the closure.
STATIC_RUNTIMES = (
    # mingw-w64-crt/crt/pseudo-reloc.c, reached from the crtexe.c and crtdll.c
    # startup code that every MinGW-w64 program and DLL links.
    ('MinGW-w64-runtime', b'Mingw-w64 runtime failure:'),
    # libstdc++-v3/libsupc++/vterminate.cc (-static-libstdc++ or -static).
    ('gcc-runtime', b"terminate called after throwing an instance of '"),
    # mingw-w64-libraries/winpthreads/src/thread.c (-static).
    ('winpthreads', b'Error cleaning up spin_keys for thread'),
)
# GCC's .ident in .rdata$zzz. A GCC-driven MinGW link always adds libgcc.a.
GCC_IDENT = b'GCC: ('
GNU_LD_MAJOR = 2  # GNU ld writes the binutils version as the PE linker version
IMAGE_SUFFIXES = {'.png', '.tga', '.jpg', '.jpeg', '.gif', '.svg', '.bmp', '.webp'}
TEXT_SUFFIXES = {'.md', '.txt', '.json', '.ini', '.cfg', '.csv', '.tsv', '.py', '.sh',
                 '.cmd', '.bat', '.xml', '.plist', '.rml', '.rcss', '.css', '.html', '._pth'}


def digest(path: Path) -> str:
    result = hashlib.sha256()
    with path.open('rb') as stream:
        while block := stream.read(1024 * 1024):
            result.update(block)
    return result.hexdigest()


def library_name(name: str) -> str:
    name = name.lower()
    return re.sub(r'(?:\.dll|\.so(?:\.\d+)*|(?:\.\d+)*\.dylib)$', '', name)


def file_kind(path: Path) -> str:
    if '_CodeSignature' in path.parts or (path.parent.name == 'source' and path.name.endswith(('.tar.gz', '.zip'))):
        return 'text'  # signatures and audited corresponding-source archives carry no payload notice
    with path.open('rb') as stream:
        magic = stream.read(12)
    if magic.startswith((b'MZ', b'\x7fELF', b'\xcf\xfa\xed\xfe', b'\xfe\xed\xfa\xcf',
                         b'\xca\xfe\xba\xbe', b'\xca\xfe\xba\xbf')):
        return 'binary'
    if magic.startswith((b'\x00\x01\x00\x00', b'OTTO', b'ttcf')) or path.suffix.lower() in {'.ttf', '.otf'}:
        return 'font'
    if magic.startswith((b'\x89PNG\r\n\x1a\n', b'\xff\xd8\xff')) or path.suffix.lower() in IMAGE_SUFFIXES:
        return 'image'
    if path.suffix.lower() in TEXT_SUFFIXES:
        return 'text'
    raise NoticeError('Unmapped release payload: ' + path.name)


def same_file(staged: Path, original: Path) -> bool:
    return original.is_file() and digest(staged) == digest(original)


def pe_linker_major(path: Path) -> int | None:
    """MajorLinkerVersion of a PE image, or None for anything else."""
    with path.open('rb') as stream:
        dos = stream.read(64)
        if len(dos) < 64 or not dos.startswith(b'MZ'):
            return None
        stream.seek(int.from_bytes(dos[0x3c:0x40], 'little'))
        header = stream.read(27)  # PE signature, COFF header, optional-header magic and linker version
    return header[26] if len(header) == 27 and header.startswith(b'PE\0\0') else None


def contained_markers(path: Path, markers: set[bytes]) -> set[bytes]:
    found, tail, keep = set(), b'', max(map(len, markers)) - 1
    with path.open('rb') as stream:
        while block := stream.read(4 * 1024 * 1024):
            window = tail + block
            found.update(marker for marker in markers - found if marker in window)
            tail = window[-keep:]
    return found


def static_runtimes(path: Path, relative: str) -> set[str]:
    """Notice components for runtime code linked statically into a PE image."""
    linker = pe_linker_major(path)
    if linker is None:
        return set()
    found = contained_markers(path, {marker for _, marker in STATIC_RUNTIMES} | {GCC_IDENT})
    components = {component for component, marker in STATIC_RUNTIMES if marker in found}
    if 'MinGW-w64-runtime' in components and GCC_IDENT in found:
        components.add('gcc-runtime')
    if linker == GNU_LD_MAJOR and 'MinGW-w64-runtime' not in components:
        raise NoticeError('GNU-linked binary without a recognised MinGW-w64 runtime: ' + relative)
    return components


# Third-party code compiled into the project's own PE programs. Port of
# ndsrecomp tools/nds_tools/static_notices.py at dc1d795b; the catalogue,
# LICENSES/third-party/static-code.json, documents the evidence rules.
STATIC_CODE = 'static-code.json'
PROGRAM_ROLES = {'native', 'gx', 'tool'}
BUNDLED = 'bundled'  # component role: code inside a staged prebuilt or packaged DLL


def _u16(data, offset: int) -> int:
    return int.from_bytes(data[offset:offset + 2], 'little')


def _u32(data, offset: int) -> int:
    return int.from_bytes(data[offset:offset + 4], 'little')


def _pe_layout(data: bytes) -> dict | None:
    """Section table, data directories and COFF symbol table of a PE image."""
    if len(data) < 64 or data[:2] != b'MZ':
        return None
    header = _u32(data, 0x3c)
    if data[header:header + 4] != b'PE\0\0':
        return None
    coff = header + 4
    optional, optional_size = coff + 20, _u16(data, coff + 16)
    magic = _u16(data, optional)
    wide = magic == 0x20b
    directories = []
    if magic in (0x10b, 0x20b):
        base = optional + (112 if wide else 96)
        count = min(_u32(data, optional + (108 if wide else 92)), 16)
        for index in range(count):
            if base + 8 * index + 8 <= optional + optional_size:
                directories.append((_u32(data, base + 8 * index), _u32(data, base + 8 * index + 4)))
    sections = []
    table = optional + optional_size
    for index in range(_u16(data, coff + 2)):
        entry = table + 40 * index
        if entry + 40 > len(data):
            break
        sections.append((_u32(data, entry + 12), max(_u32(data, entry + 8), _u32(data, entry + 16)),
                         _u32(data, entry + 20), _u32(data, entry + 16)))
    image_base = int.from_bytes(data[optional + 24:optional + 32], 'little') if wide else _u32(data, optional + 28)
    return {'wide': wide, 'directories': directories, 'sections': sections, 'image_base': image_base,
            'symbols': _u32(data, coff + 8), 'symbol_count': _u32(data, coff + 12)}


def _file_offset(layout: dict, rva: int) -> int | None:
    for address, size, raw, raw_size in layout['sections']:
        if address <= rva < address + size and rva - address < raw_size:
            return raw + rva - address
    return None


def _blank_string(data: bytes, masked: bytearray, offset: int | None) -> None:
    if offset is None or not 0 <= offset < len(data):
        return
    end = data.find(b'\0', offset)
    end = len(data) if end < 0 else end
    masked[offset:end] = bytes(end - offset)


def _blank_names(data: bytes, masked: bytearray, layout: dict, table: int | None) -> None:
    """Blank the hint/name entries a thunk table points at."""
    width = 8 if layout['wide'] else 4
    ordinal = 1 << (8 * width - 1)
    while table is not None and 0 <= table and table + width <= len(data):
        value = int.from_bytes(data[table:table + width], 'little')
        if not value:
            break
        if not value & ordinal:
            hint = _file_offset(layout, value & 0x7fffffff)
            _blank_string(data, masked, None if hint is None else hint + 2)
        table += width


def pe_static_view(data: bytes) -> tuple[set[str], bytearray, bool] | None:
    """Defined non-thunk COFF symbols and the image bytes minus import names.

    Import names (import and delay-import tables) and the COFF symbol and
    string tables are blanked in the byte view, so a marker hit is code or data
    the program carries, never a name it imports. A symbol X that also has an
    __imp_X entry is an import thunk and is not returned. The flag says whether
    the image has a readable COFF symbol table at all.
    """
    try:
        layout = _pe_layout(data)
        if layout is None:
            return None
        masked = bytearray(data)
        directories = layout['directories']
        if len(directories) > 1 and directories[1][0]:
            descriptor = _file_offset(layout, directories[1][0])
            while descriptor is not None and descriptor + 20 <= len(data):
                lookup, name, thunks = _u32(data, descriptor), _u32(data, descriptor + 12), _u32(data, descriptor + 16)
                if not (lookup or name or thunks):
                    break
                _blank_string(data, masked, _file_offset(layout, name))
                for table in {lookup, thunks} - {0}:
                    _blank_names(data, masked, layout, _file_offset(layout, table))
                descriptor += 20
        if len(directories) > 13 and directories[13][0]:
            descriptor = _file_offset(layout, directories[13][0])
            while descriptor is not None and descriptor + 32 <= len(data):
                attributes, name, names = _u32(data, descriptor), _u32(data, descriptor + 4), _u32(data, descriptor + 16)
                if not (attributes or name or names):
                    break
                rebase = 0 if attributes & 1 else layout['image_base']
                _blank_string(data, masked, _file_offset(layout, name - rebase))
                _blank_names(data, masked, layout, _file_offset(layout, names - rebase))
                descriptor += 32
        symbols: set[str] = set()
        pointer, count = layout['symbols'], layout['symbol_count']
        strings = pointer + 18 * count
        table = bool(pointer and count and strings + 4 <= len(data))
        if table:
            index = 0
            while index < count:
                entry = data[pointer + 18 * index:pointer + 18 * index + 18]
                section = int.from_bytes(entry[12:14], 'little', signed=True)
                if section > 0 and entry[16] in (2, 3):  # defined external or static
                    if entry[:4] == b'\0\0\0\0':
                        start = strings + _u32(entry, 4)
                        end = data.find(b'\0', start)
                        name = data[start:end if end >= 0 else len(data)]
                    else:
                        name = entry[:8].split(b'\0', 1)[0]
                    if name and not name.startswith(b'.'):
                        symbols.add(name.decode('latin-1'))
                index += 1 + entry[17]
            end = min(len(data), strings + max(_u32(data, strings), 4))
            masked[pointer:end] = bytes(end - pointer)
        imports = {name[6:] for name in symbols if name.startswith('__imp_')}
        return {name for name in symbols if not name.startswith('__imp_') and name not in imports}, masked, table
    except (IndexError, ValueError):
        return None


def lf_sha256(path: Path) -> str:
    """SHA-256 with CRLF folded to LF, so a checkout's line endings do not matter."""
    return hashlib.sha256(path.read_bytes().replace(b'\r\n', b'\n')).hexdigest()


def load_static_catalog(root: Path) -> dict:
    """Read and validate the static-code catalogue; a malformed one stops packaging."""
    path = root / STATIC_CODE
    if not path.is_file():
        raise NoticeError('Missing static code catalogue: ' + STATIC_CODE)
    catalog = json.loads(path.read_bytes())
    families, components = catalog.get('families'), catalog.get('components')
    prebuilt = catalog.setdefault('prebuilt', {})
    if not isinstance(families, dict) or not isinstance(components, dict) or not families or not components:
        raise NoticeError('Static code catalogue needs families and components')
    if not isinstance(prebuilt, dict):
        raise NoticeError('Static code catalogue prebuilt section must be an object')
    compiled = {}
    for family, rules in families.items():
        if set(rules) - {'symbols', 'markers', 'wide_markers'}:
            raise NoticeError('Static code family has no usable evidence: ' + family)
        patterns = [('symbols', re.compile(p)) for p in rules.get('symbols', ())]
        patterns += [('markers', re.compile(p.encode('latin-1'))) for p in rules.get('markers', ())]
        # UTF-16LE literals, as Windows code keeps wide-character messages.
        patterns += [('markers', re.compile(re.escape(p.encode('utf-16-le')))) for p in rules.get('wide_markers', ())]
        if not patterns:
            raise NoticeError('Static code family has no usable evidence: ' + family)
        compiled[family] = patterns
    for name, entry in components.items():
        roles = entry.get('roles')
        if not entry.get('families') or set(entry['families']) - families.keys():
            raise NoticeError('Static code component names an unknown family: ' + name)
        if not roles or set(roles) - PROGRAM_ROLES - {BUNDLED} or not entry.get('notices'):
            raise NoticeError('Static code component needs roles and notices: ' + name)
        if (BUNDLED in roles) != bool(entry.get('binaries')) or (BUNDLED in roles and len(roles) > 1):
            raise NoticeError('Static code component for bundled code needs only the bundled role and its binaries: ' + name)
        if 'optional' in entry and not str(entry['optional']).strip():
            raise NoticeError('Optional static code component needs a reason: ' + name)
        for check in [*entry.get('evidence', ()), *entry.get('absent', ())]:
            if set(check) not in ({'symbol'}, {'marker'}):
                raise NoticeError('Static code evidence must be one symbol or marker: ' + name)
    for binary, entry in prebuilt.items():
        expected = entry.get('components', [])
        if not entry.get('sha256') or not entry.get('release') or set(expected) - components.keys():
            raise NoticeError('Catalogued prebuilt binary needs sha256, release and known components: ' + binary)
        if any(binary.lower() not in {b.lower() for b in components[name].get('binaries', ())} for name in expected):
            raise NoticeError('Catalogued prebuilt component is not bound to its binary: ' + binary)
    catalog['_compiled'] = compiled
    return catalog


def _evidence(check: dict, symbols: set[str], masked: bytearray) -> bool:
    if 'symbol' in check:
        pattern = re.compile(check['symbol'])
        return any(pattern.search(symbol) for symbol in symbols)
    return re.search(check['marker'].encode('latin-1'), masked) is not None


def _source_holds(check: dict, roots: dict) -> bool:
    base, _, relative = check['path'].rpartition(':')
    if base == 'engine':
        root = roots.get('engine')
    elif base.startswith('provider:'):
        root = roots.get('providers', {}).get(base.removeprefix('provider:'))
    else:
        return False
    path = Path(root) / relative if root else None
    if path is None or not path.is_file():
        return False
    if 'sha256_lf' in check and lf_sha256(path) != check['sha256_lf']:
        return False
    if 'contains' in check and check['contains'].encode('utf-8') not in path.read_bytes().replace(b'\r\n', b'\n'):
        return False
    return 'sha256_lf' in check or 'contains' in check


def static_code(data: bytes, relative: str, catalog: dict, roots: dict,
                bundled: bool = False) -> tuple[list[tuple[str, dict]], list[str]]:
    """Reviewed third-party components found in one PE, and the gaps found.

    Returns ([(component, entry)], [problem]); an empty problem list means
    every library family with evidence in the program has a reviewed
    component whose evidence and source checks hold. A project program
    (bundled False) is matched against project components and must carry a
    COFF symbol table; a bundled DLL is matched only against bundled
    components bound to its file name, by marker evidence.
    """
    view = pe_static_view(data)
    if view is None:
        return [], [f'{relative}: cannot read program for the static code scan']
    symbols, masked, table = view
    if not bundled and not table:
        blind = sorted(f for f, patterns in catalog['_compiled'].items() if all(k == 'symbols' for k, _ in patterns))
        if blind:
            return [], [f'{relative}: no COFF symbol table, so {len(blind)} symbol-only families '
                        f'(for example {", ".join(blind[:3])}) cannot be checked']
    ordered = sorted(symbols)
    name = Path(relative).name.lower()
    families = {}
    for family, patterns in catalog['_compiled'].items():
        for kind, pattern in patterns:
            if kind == 'symbols':
                hit = next((symbol for symbol in ordered if pattern.search(symbol)), None)
            else:
                match = pattern.search(masked)
                hit = match.group(0).decode('latin-1', 'replace') if match else None
            if hit is not None:
                families[family] = hit
                break
    problems, found, matched = [], [], set()
    for component, entry in catalog['components'].items():
        if (BUNDLED in entry['roles']) != bundled:
            continue
        if bundled and name not in {b.lower() for b in entry['binaries']}:
            continue
        if not set(entry['families']) & families.keys():
            continue
        if not all(_evidence(check, symbols, masked) for check in entry.get('evidence', ())):
            continue
        if any(_evidence(check, symbols, masked) for check in entry.get('absent', ())):
            continue
        if not all(_source_holds(check, roots) for check in entry.get('source', ())):
            problems.append(f'{relative}: source of {component} differs from the reviewed version')
            continue
        matched.update(entry['families'])
        found.append((component, entry))
    for family in sorted(families.keys() - matched):
        problems.append(f'{relative}: contains {family} code ({families[family]}) with no catalogued '
                        'component and notice (unreviewed version or unknown library)')
    return found, problems


def dependency_sources(products: dict, compiled_engine: Path, ui: Path) -> dict[str, list[Path]]:
    """Source notices for the code compiled into the project's own modules."""
    sources = {
        'wiillr': [compiled_engine / 'LICENSE', compiled_engine / 'LICENSING.md'],
        'recomp-ui': [ui / 'LICENSE'],
        'Dear-ImGui': [ui / 'src/third_party/imgui/LICENSE.txt'],
        'tiny-aes-c': [compiled_engine / 'third_party/tiny-aes-c/unlicense.txt'],
        'Dolphin-Bluetooth': [compiled_engine / 'third_party/dolphin-bluetooth/COPYING'],
        'Dolphin-IOS-FS': [compiled_engine / 'third_party/dolphin-ios-fs/COPYING'],
    }
    for name, provider in products.get('providers', {}).items():
        root = Path(provider['path'])
        files = [root / p for p in ('LICENSE', 'LICENSE.txt', 'LICENSE.md', 'COPYING', 'LICENSING.md') if (root / p).is_file()]
        if not files:
            raise NoticeError('Required source notice is missing: ' + name)
        # Shared cores keep donor notices and grants for extracted code beside
        # their own license (for example presentation pacing, audio bridge).
        if name.startswith('recomp-') and name.endswith('-core'):
            for folder in ('LICENSES', 'licenses'):
                if (root / folder).is_dir():
                    files += sorted(p for p in (root / folder).iterdir() if p.is_file())
            if (root / 'LICENSE-SCOPE.md').is_file():
                files.append(root / 'LICENSE-SCOPE.md')
        sources['provider-' + name.replace(':', '-')] = files
    donor = products.get('providers', {}).get('recompcore', {}).get('path')
    if donor:
        sources['mbedTLS'] = [Path(donor) / 'Externals/mbedtls/LICENSE']
        sources['RecompCore-GXRuntime'] = [Path(donor) / 'GXRuntime/LICENSE']
    return sources


def collect(*, stage: Path, engine: Path, title: Path, products: dict,
            project_files: set[str], provenance: dict, build_dir: Path | None = None,
            program_roles: dict[str, str] | None = None) -> dict:
    """Validate the staged closure, then copy selected notices and its receipt.

    program_roles maps project files to native, gx or tool; a project file
    without a role is a tool. Components expected for a role present in the
    package must be detected in a program of that role.
    """
    stage, engine, title = stage.resolve(), engine.resolve(), title.resolve()
    providers = products.get('providers', {})
    ui = Path(providers['recomp-ui']['path']) if 'recomp-ui' in providers else None
    compiled_engine = Path(products['source_roots'][0])
    notice_root = engine / 'LICENSES/third-party'
    catalog = json.loads((notice_root / 'SOURCES.json').read_bytes())
    sources = dependency_sources(products, compiled_engine, ui) if ui else {'wiillr': [compiled_engine / 'LICENSE']}
    sources['Title'] = [title / 'LICENSE', title / 'LICENSING.md'] if (title / 'LICENSING.md').is_file() else [title / 'LICENSE']
    if build_dir:
        cache = {}
        for line in (build_dir / 'cpu/CMakeCache.txt').read_text().splitlines():
            if ':' in line and '=' in line and not line.startswith(('#', '//')):
                key, value = line.split('=', 1); cache[key.split(':', 1)[0]] = value
        if cache.get('fmt_SOURCE_DIR'):
            sources['fmt'] = [Path(cache['fmt_SOURCE_DIR']) / 'LICENSE']
        elif cache.get('fmt_DIR') and not cache['fmt_DIR'].endswith('-NOTFOUND'):
            sources['fmt'] = [Path(cache['fmt_DIR']).parents[2] / 'share/licenses/fmt/LICENSE']
    project_components = sorted(sources)
    selected = set(sources)
    artifacts = []
    linked_runtimes: dict[str, set[str]] = {}
    cover = Path(products['consumer']['cover']) if products.get('consumer', {}).get('cover') else None

    def select(component: str) -> None:
        if component not in sources:
            try:
                item = catalog[component]
            except KeyError as error:
                raise NoticeError('Missing notice entry: ' + component) from error
            files = item.get('files', [item['file']] if 'file' in item else [])
            if not files:
                raise NoticeError('Missing notice files: ' + component)
            paths = [notice_root / name for name in files]
            for name, path in zip(files, paths):
                if not path.is_file() or digest(path) != catalog['notice_sha256'].get(name):
                    raise NoticeError('Required upstream notice is missing or changed: ' + name)
            sources[component] = paths
        selected.add(component)

    program_roles = program_roles or {}
    if set(program_roles.values()) - PROGRAM_ROLES:
        raise NoticeError('Unknown program role: ' + ', '.join(sorted(set(program_roles.values()) - PROGRAM_ROLES)))
    for relative in sorted(program_roles):
        if relative not in project_files or not (stage / relative).is_file():
            raise NoticeError(f'Program with role {program_roles[relative]} is not a staged project file: {relative}')
    if program_roles and project_files - program_roles.keys():
        raise NoticeError('Project files without a program role: ' + ', '.join(sorted(project_files - program_roles.keys())))
    static_catalog = None
    static_roots = {'engine': compiled_engine,
                    'providers': {name: Path(row['path']) for name, row in providers.items() if row.get('path')}}
    static_problems: list[str] = []
    static_components: dict[str, set[str]] = {}
    detected: dict[str, set[str]] = {}

    def static_scan(path: Path, relative: str, bundled: bool = False) -> set[str]:
        """Gate one staged PE: every third-party family needs a reviewed notice.

        Returns the notice components the scan selected for this file.
        """
        nonlocal static_catalog
        names: set[str] = set()
        if pe_linker_major(path) is None:
            with path.open('rb') as stream:
                if stream.read(2) == b'MZ':
                    static_problems.append(f'{relative}: cannot read program for the static code scan')
            return names  # ELF and Mach-O binaries are outside this gate
        if static_catalog is None:
            static_catalog = load_static_catalog(notice_root)
        data = path.read_bytes()
        found, problems = static_code(data, relative, static_catalog, static_roots, bundled)
        static_problems.extend(problems)
        if bundled:
            identity = {k.lower(): v for k, v in static_catalog['prebuilt'].items()}.get(path.name.lower())
            if identity is not None:
                if hashlib.sha256(data).hexdigest() not in identity['sha256']:
                    static_problems.append(f'{relative}: differs from the catalogued prebuilt binary '
                                           f'({identity["release"]}); review its bundled code')
                for name in sorted(set(identity.get('components', [])) - {n for n, _ in found}):
                    static_problems.append(f'{relative}: catalogued bundled component {name} not detected '
                                           '(stale catalogue or evidence no longer visible)')
        else:
            role = program_roles.get(relative, 'tool')
            detected.setdefault(role, set()).update(n for n, _ in found)
        for name, entry in found:
            for notice in entry['notices']:
                try:
                    select(notice)
                except NoticeError as error:
                    static_problems.append(f'{relative}: {name} ({", ".join(entry["families"])}) has no usable '
                                           f'notice {notice}: {error}')
                    continue
                for expected in entry.get('text_lf_sha256', {}).get(notice, ()):
                    if expected not in {lf_sha256(p) for p in sources[notice] if p.is_file()}:
                        static_problems.append(f'{relative}: {name} notice {notice} differs from the reviewed '
                                               f'upstream text ({expected})')
                names.add(notice)
        return names

    if products.get('gx_library'):
        # fmt is linked into the native graphics module. A source build may
        # keep fmt's normal (non-cache) CMake variable out of CMakeCache.txt.
        if 'fmt' not in sources:
            select('fmt')
        project_components = sorted(set(project_components) | {'fmt'})

    for path in sorted(stage.rglob('*')):
        if not path.is_file() or path.is_relative_to(stage / 'LICENSES'):
            continue
        relative = path.relative_to(stage).as_posix()
        kind = file_kind(path)
        if kind == 'text':
            continue
        components = []
        runtimes = static_runtimes(path, relative) if kind == 'binary' else set()
        for runtime in sorted(runtimes):
            select(runtime)
        if runtimes:
            linked_runtimes[relative] = runtimes
        if relative in project_files:
            if kind == 'binary':
                static_components[relative] = static_scan(path, relative)
            components = sorted(selected)
        elif kind == 'binary':
            component = LIBRARIES.get(library_name(path.name))
            if not component:
                raise NoticeError('No notice entry for staged binary: ' + relative)
            select(component)
            bundled = static_scan(path, relative, bundled=True) - {component}
            components = [component] + sorted((runtimes | bundled) - {component})
        elif kind == 'font':
            component = FONT_SETS.get(path.name)
            if not component or ui is None or not same_file(path, ui / 'assets/common/fonts' / path.name):
                raise NoticeError('No notice entry for staged font: ' + relative)
            select(component)
            sources.setdefault('launcher-fonts', [ui / 'assets/common/fonts/NOTICE.md'])
            selected.add('launcher-fonts'); components = [component, 'launcher-fonts']
        elif kind == 'image':
            if cover and relative.endswith('/boxart.tga') and same_file(path, cover):
                components = ['Title']
            elif (doc := relative.removeprefix('docs/')).startswith('images/') and same_file(path, title / 'docs' / doc):
                components = ['Title']
            elif ui and path.name == 'flags.png' and same_file(path, ui / 'assets/common/img/flags.png'):
                select('NotoEmoji')
                sources.setdefault('launcher-images', [ui / 'assets/common/img/NOTICE.md'])
                selected.add('launcher-images'); components = ['NotoEmoji', 'launcher-images']
            elif ui and path.name in UI_IMAGES and same_file(path, ui / 'assets/common/img' / path.name):
                components = ['recomp-ui']
            else:
                raise NoticeError('No notice entry for staged image: ' + relative)
        artifacts.append({'path': relative, 'sha256': digest(path), 'components': components})

    if static_catalog is not None:
        for role in sorted(detected):
            for name, entry in static_catalog['components'].items():
                if role in entry['roles'] and name not in detected[role] and not entry.get('optional'):
                    static_problems.append(f'{role} program: catalogued component {name} not detected '
                                           '(stale catalogue or evidence no longer visible)')
    if static_problems:
        raise NoticeError('Refusing packaging, static code notices are incomplete:\n  ' + '\n  '.join(static_problems))

    # Like the GBA collector, validate all selected sources before staging any.
    for component in selected:
        for path in sources[component]:
            if not path.is_file() or not path.stat().st_size:
                raise NoticeError('Required notice is missing: ' + component)
    output = stage / 'LICENSES'
    component_records = {}
    for component in sorted(selected):
        directory = output / re.sub(r'[^A-Za-z0-9_.-]', '-', component)
        directory.mkdir(parents=True, exist_ok=True)
        records = []
        for source in sources[component]:
            name = source.name if source.suffix.lower() in {'.md', '.txt'} else source.name + '.txt'
            destination = directory / name
            shutil.copyfile(source, destination)
            records.append({'path': destination.relative_to(stage).as_posix(), 'sha256': digest(destination)})
        component_records[component] = {'notices': records}
    for artifact in artifacts:
        if artifact['path'] in project_files:
            artifact['components'] = sorted(set(project_components) | linked_runtimes.get(artifact['path'], set())
                                            | static_components.get(artifact['path'], set()))
    receipt = {'dependencies': sorted(selected), 'components': component_records,
               'artifacts': artifacts, 'sources': provenance}
    (output / 'dependencies.json').write_text(json.dumps(receipt, indent=2) + '\n', encoding='utf-8')
    lines = ['# Source identities', '', 'Compiled inputs, documentation and packaging tools are recorded separately.', '']
    for label, value in provenance.items():
        lines.append(f'- {label}: {value}')
    lines.extend(['', 'Original game artwork retains its original rights; the source-code licenses do not relicense it.', ''])
    (output / 'SOURCES.md').write_text('\n'.join(lines), encoding='utf-8')
    return receipt


def verify(stage: Path, receipt: dict) -> None:
    """Keep additions or edits after collection from bypassing the registry."""
    stored = json.loads((stage / 'LICENSES/dependencies.json').read_bytes())
    if stored != receipt:
        raise NoticeError('Staged notice receipt changed after collection')
    indexed = {entry['path']: entry for entry in receipt['artifacts']}
    for path in stage.rglob('*'):
        if not path.is_file() or path.is_relative_to(stage / 'LICENSES'):
            continue
        if file_kind(path) == 'text':
            continue
        name = path.relative_to(stage).as_posix()
        if name not in indexed or digest(path) != indexed[name]['sha256']:
            raise NoticeError('Staged payload has no matching notice entry: ' + name)
    for component in receipt['components'].values():
        for notice in component['notices']:
            path = stage / notice['path']
            if not path.is_file() or digest(path) != notice['sha256']:
                raise NoticeError('Staged notice is missing or changed: ' + notice['path'])
