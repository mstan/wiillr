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
        sources['provider-' + name.replace(':', '-')] = files
    donor = products.get('providers', {}).get('recompcore', {}).get('path')
    if donor:
        sources['mbedTLS'] = [Path(donor) / 'Externals/mbedtls/LICENSE']
        sources['RecompCore-GXRuntime'] = [Path(donor) / 'GXRuntime/LICENSE']
    return sources


def collect(*, stage: Path, engine: Path, title: Path, products: dict,
            project_files: set[str], provenance: dict, build_dir: Path | None = None) -> dict:
    """Validate the staged closure, then copy selected notices and its receipt."""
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
        if relative in project_files:
            components = sorted(selected)
        elif kind == 'binary':
            component = LIBRARIES.get(library_name(path.name))
            if not component:
                raise NoticeError('No notice entry for staged binary: ' + relative)
            select(component); components = [component]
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
            artifact['components'] = project_components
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
