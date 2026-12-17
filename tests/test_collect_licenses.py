# SPDX-License-Identifier: GPL-3.0-or-later
"""Focused closure tests, following GBA's validate-before-staging tests."""
import hashlib
import importlib.util
import json
from pathlib import Path
import shutil
import tempfile
import unittest
from unittest.mock import patch

spec = importlib.util.spec_from_file_location('notices', Path(__file__).parents[1] / 'tools/collect_licenses.py')
notices = importlib.util.module_from_spec(spec)
spec.loader.exec_module(notices)


class NoticeFixture(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.engine, self.ui, self.title, self.stage = [self.root / name for name in ('engine','ui','title','stage')]
        for directory in (self.engine,self.ui,self.title,self.stage):
            directory.mkdir()
        self.write(self.ui/'LICENSE', b'UI notice')
        self.write(self.title/'LICENSE', b'Title notice')
        self.font = b'\x00\x01\x00\x00font fixture'
        self.write(self.ui/'assets/common/fonts/LatoLatin-Regular.ttf', self.font)
        self.write(self.ui/'assets/common/fonts/NOTICE.md', b'Lato attribution')
        self.write(self.engine/'LICENSES/third-party/SDL.txt', b'SDL notice')
        self.write(self.engine/'LICENSES/third-party/Lato.txt', b'OFL notice')
        self.write(self.engine/'LICENSES/third-party/SOURCES.json', json.dumps({
            'SDL3': {'file':'SDL.txt'}, 'Lato': {'file':'Lato.txt'},
            'notice_sha256': {'SDL.txt':hashlib.sha256(b'SDL notice').hexdigest(),
                              'Lato.txt':hashlib.sha256(b'OFL notice').hexdigest()}}).encode())
        self.write(self.stage/'Game.exe', coff_pe(body=b'project fixture', symbols=[('main', 1, 2)]))
        # Minimal static-code catalogue; StaticCodeGate and RealStaticCatalog replace it.
        self.write(self.engine/'LICENSES/third-party'/notices.STATIC_CODE, json.dumps({
            'families': {'fixture-lib': {'symbols': ['^fixture_lib_']}},
            'components': {'fixture-lib-1': {'families': ['fixture-lib'], 'roles': ['gx'], 'notices': ['recomp-ui']}},
        }).encode())
        self.products = {'source_roots':[str(self.engine)], 'consumer':{},
                         'providers':{'recomp-ui':{'path':str(self.ui)}}}

    def write(self,path,data):
        path.parent.mkdir(parents=True,exist_ok=True)
        path.write_bytes(data)

    def collect(self):
        with patch.object(notices,'dependency_sources',return_value={'recomp-ui':[self.ui/'LICENSE']}):
            return notices.collect(stage=self.stage,engine=self.engine,title=self.title,
                products=self.products,project_files={'Game.exe'},provenance={'compiled':'fixed'})

    @staticmethod
    def pe(linker, *contents):
        """PE image with the given linker version, contents and a one-symbol COFF table."""
        return coff_pe(linker=linker, body=b''.join(contents), symbols=[('main', 1, 2)])

    def use_real_catalog(self):
        real = Path(__file__).parents[1]/'LICENSES/third-party'
        catalog = json.loads((real/'SOURCES.json').read_bytes())
        for name in catalog['notice_sha256']:
            self.write(self.engine/'LICENSES/third-party'/name,(real/name).read_bytes())
        for name in ('SOURCES.json', notices.STATIC_CODE):
            self.write(self.engine/'LICENSES/third-party'/name,(real/name).read_bytes())
        return real, catalog


class NoticeCatalog(NoticeFixture):
    def test_only_staged_dependencies_are_selected(self):
        self.write(self.stage/'SDL3.dll', coff_pe(body=b'SDL fixture'))
        self.write(self.stage/'assets/fonts/LatoLatin-Regular.ttf', self.font)
        receipt = self.collect()
        self.assertIn('SDL3',receipt['dependencies'])
        self.assertIn('Lato',receipt['dependencies'])
        self.assertNotIn('Dawn',receipt['dependencies'])
        self.assertEqual(len(receipt['artifacts']),3)
        notices.verify(self.stage,receipt)

    def test_unknown_binary_fails_before_notices_are_staged(self):
        self.write(self.stage/'new-dependency.dll', b'MZunknown')
        with self.assertRaisesRegex(notices.NoticeError,'No notice entry'):
            self.collect()
        self.assertFalse((self.stage/'LICENSES').exists())

    def test_missing_required_notice_fails_before_staging(self):
        (self.ui/'LICENSE').unlink()
        with self.assertRaisesRegex(notices.NoticeError,'Required notice'):
            self.collect()
        self.assertFalse((self.stage/'LICENSES').exists())

    def test_unknown_image_and_changed_font_are_rejected(self):
        image = self.stage/'new.png'
        self.write(image,b'\x89PNG\r\n\x1a\nimage fixture')
        with self.assertRaisesRegex(notices.NoticeError,'staged image'):
            self.collect()
        image.unlink()
        self.write(self.stage/'LatoLatin-Regular.ttf',self.font+b'changed')
        with self.assertRaisesRegex(notices.NoticeError,'staged font'):
            self.collect()

    def test_later_added_payload_and_removed_notice_are_rejected(self):
        receipt = self.collect()
        extra = self.stage/'extra.dll'
        self.write(extra,b'MZlate addition')
        with self.assertRaisesRegex(notices.NoticeError,'matching notice'):
            notices.verify(self.stage,receipt)
        extra.unlink()
        (self.stage/'LICENSES/recomp-ui/LICENSE.txt').unlink()
        with self.assertRaisesRegex(notices.NoticeError,'notice is missing'):
            notices.verify(self.stage,receipt)

    def test_dxil_gets_microsoft_terms_and_dxcompiler_gets_llvm_ncsa(self):
        real = Path(__file__).parents[1]/'LICENSES/third-party'
        names = ('SOURCES.json','DirectXShaderCompiler-LICENSE.txt','DirectXShaderCompiler-dxil-LICENSE-MS.txt')
        for name in names:
            self.write(self.engine/'LICENSES/third-party'/name,(real/name).read_bytes())
        self.write(self.stage/'dxil.dll',coff_pe(body=b'dxil fixture'))
        self.write(self.stage/'dxcompiler.dll',coff_pe(body=b'dxcompiler fixture'))
        receipt = self.collect()
        by_path = {a['path']:a['components'] for a in receipt['artifacts']}
        self.assertEqual(by_path['dxil.dll'],['DirectXShaderCompiler-dxil'])
        self.assertEqual(by_path['dxcompiler.dll'],['DirectXShaderCompiler'])
        ms = (self.stage/'LICENSES/DirectXShaderCompiler-dxil/DirectXShaderCompiler-dxil-LICENSE-MS.txt').read_bytes()
        ncsa = (self.stage/'LICENSES/DirectXShaderCompiler/DirectXShaderCompiler-LICENSE.txt').read_bytes()
        self.assertEqual(ms,(real/names[2]).read_bytes())
        self.assertEqual(ncsa,(real/names[1]).read_bytes())
        self.assertTrue(ms.startswith(b'MICROSOFT SOFTWARE LICENSE TERMS'))
        self.assertIn(b'University of Illinois/NCSA',ncsa)
        self.assertNotIn(b'NCSA',ms)
        notices.verify(self.stage,receipt)

    def test_code_signature_source_archives_and_doc_images_are_classified(self):
        self.write(self.stage/'Game.app/Contents/_CodeSignature/CodeResources',b'<?xml version="1.0"?>')
        self.write(self.stage/'source/wiillr-src.tar.gz',b'\x1f\x8bsource fixture')
        self.write(self.stage/'source/wiillr-src.zip',b'PK\x03\x04source fixture')
        image = b'\x89PNG\r\n\x1a\ndoc image fixture'
        self.write(self.title/'docs/images/wiillr-tools.png',image)
        self.write(self.stage/'docs/images/wiillr-tools.png',image)
        self.write(self.stage/'images/wiillr-tools.png',image)
        receipt = self.collect()
        by_path = {a['path']:a['components'] for a in receipt['artifacts']}
        self.assertEqual(by_path['docs/images/wiillr-tools.png'],['Title'])
        self.assertEqual(by_path['images/wiillr-tools.png'],['Title'])
        notices.verify(self.stage,receipt)
        self.write(self.stage/'docs/images/other.png',image+b'changed')
        with self.assertRaisesRegex(notices.NoticeError,'staged image'):
            self.collect()

    def test_mingw_closure_requires_the_mingw_w64_runtime_notice(self):
        real, catalog = self.use_real_catalog()
        crt = b'Mingw-w64 runtime failure:\n', b'GCC: (Rev1, Built by MSYS2 project) 15.2.0'
        self.write(self.stage/'Game.exe',self.pe(2,*crt))
        self.write(self.stage/'zlib1.dll',self.pe(2,*crt))
        self.write(self.stage/'vcruntime140.dll',self.pe(14,b'MSVC-linked fixture'))
        receipt = self.collect()
        by_path = {a['path']:a['components'] for a in receipt['artifacts']}
        self.assertIn('MinGW-w64-runtime',receipt['dependencies'])
        self.assertIn('MinGW-w64-runtime',by_path['Game.exe'])
        self.assertIn('gcc-runtime',by_path['Game.exe'])
        self.assertEqual(by_path['zlib1.dll'],['zlib','MinGW-w64-runtime','gcc-runtime'])
        self.assertEqual(by_path['vcruntime140.dll'],['Microsoft-VC-Runtime'])
        entry = catalog['MinGW-w64-runtime']
        self.assertEqual(entry['commit'],'40ab95d18df4cce9c283bf2de275dd32b6ef0e6b')
        staged = self.stage/'LICENSES/MinGW-w64-runtime'
        for name in entry['files']:
            target = staged/(Path(name).name if Path(name).suffix == '.txt' else Path(name).name + '.txt')
            self.assertEqual(target.read_bytes(),(real/name).read_bytes())
            self.assertEqual(hashlib.sha256(target.read_bytes()).hexdigest(),catalog['notice_sha256'][name])
        runtime = (staged/'COPYING.MinGW-w64-runtime.txt').read_bytes()
        self.assertTrue(runtime.startswith(b'MinGW-w64 runtime licensing'))
        self.assertIn(b'Redistributions in binary form must reproduce',runtime)
        notices.verify(self.stage,receipt)

    def test_mingw_binary_without_runtime_notice_fails_before_staging(self):
        self.write(self.stage/'Game.exe',self.pe(2,b'Mingw-w64 runtime failure:\n'))
        with self.assertRaisesRegex(notices.NoticeError,'Missing notice entry: MinGW-w64-runtime'):
            self.collect()
        self.assertFalse((self.stage/'LICENSES').exists())
        real, catalog = self.use_real_catalog()
        (self.engine/'LICENSES/third-party/mingw-w64-crt/COPYING.MinGW-w64-runtime.txt').write_bytes(b'changed')
        with self.assertRaisesRegex(notices.NoticeError,'COPYING.MinGW-w64-runtime.txt'):
            self.collect()
        self.assertFalse((self.stage/'LICENSES').exists())

    def test_gnu_linked_binary_without_known_runtime_is_rejected(self):
        self.use_real_catalog()
        self.write(self.stage/'Game.exe',self.pe(2,b'GCC: (unrecognised runtime)'))
        with self.assertRaisesRegex(notices.NoticeError,'without a recognised MinGW-w64 runtime: Game.exe'):
            self.collect()
        self.assertFalse((self.stage/'LICENSES').exists())

    def test_statically_linked_libstdcxx_and_winpthreads_are_noticed(self):
        self.use_real_catalog()
        self.write(self.stage/'Game.exe',self.pe(2,b'Mingw-w64 runtime failure:\n',
            b"terminate called after throwing an instance of '",
            b'Error cleaning up spin_keys for thread %lu.\n'))
        receipt = self.collect()
        by_path = {a['path']:a['components'] for a in receipt['artifacts']}
        for component in ('MinGW-w64-runtime','gcc-runtime','winpthreads'):
            self.assertIn(component,receipt['dependencies'])
            self.assertIn(component,by_path['Game.exe'])
        self.assertTrue((self.stage/'LICENSES/winpthreads/COPYING.txt').is_file())
        self.assertTrue((self.stage/'LICENSES/gcc-runtime/COPYING.RUNTIME.txt').is_file())
        notices.verify(self.stage,receipt)

    def test_runtime_marker_across_a_read_boundary_is_found(self):
        marker = b'Mingw-w64 runtime failure:'
        image = self.pe(2)
        image += bytes(4*1024*1024 - len(image) - 10) + marker
        self.write(self.stage/'Game.exe',image)
        self.assertEqual(notices.static_runtimes(self.stage/'Game.exe','Game.exe'),{'MinGW-w64-runtime'})


def coff_pe(*, body=b'', imports=(), delay_imports=(), symbols=(), linker=14):
    """PE32+ image with one data section, optional import tables and a COFF symbol table.

    symbols are (name, section number, storage class) tuples; names longer
    than eight bytes go to the string table, as GNU ld writes them.
    """
    va, raw = 0x1000, 0x400
    payload = bytearray(body)
    directories = {}

    def table(names, dll):
        start = len(payload)
        hint_names = bytearray()
        offsets = []
        for name in names:
            offsets.append(len(hint_names))
            hint_names += b'\0\0' + name.encode() + b'\0'
        lookup = start
        names_at = lookup + 8 * (len(names) + 1)
        dll_at = names_at + len(hint_names)
        payload.extend(b''.join((va + names_at + o).to_bytes(8, 'little') for o in offsets) + bytes(8))
        payload.extend(hint_names + dll + b'\0')
        return va + lookup, va + dll_at

    if imports:
        lookup, dll = table(imports, b'libfoo.dll')
        descriptor = len(payload)
        payload.extend(lookup.to_bytes(4, 'little') + bytes(8) + dll.to_bytes(4, 'little')
                       + lookup.to_bytes(4, 'little') + bytes(20))
        directories[1] = (va + descriptor, 40)
    if delay_imports:
        lookup, dll = table(delay_imports, b'libdelay.dll')
        descriptor = len(payload)
        payload.extend((1).to_bytes(4, 'little') + dll.to_bytes(4, 'little') + bytes(8)
                       + lookup.to_bytes(4, 'little') + bytes(12) + bytes(32))
        directories[13] = (va + descriptor, 64)
    strings, entries = bytearray(4), bytearray()
    for name, section, storage in symbols:
        encoded = name.encode()
        if len(encoded) <= 8:
            short = encoded.ljust(8, b'\0')
        else:
            short = bytes(4) + len(strings).to_bytes(4, 'little')
            strings += encoded + b'\0'
        entries += short + bytes(4) + section.to_bytes(2, 'little', signed=True) + bytes(2) + bytes([storage, 0])
    strings[:4] = len(strings).to_bytes(4, 'little')
    pointer = raw + len(payload) if symbols else 0
    optional = bytearray(112 + 16 * 8)
    optional[0:3] = b'\x0b\x02' + bytes([linker])
    optional[24:32] = (0x140000000).to_bytes(8, 'little')
    optional[108:112] = (16).to_bytes(4, 'little')
    for index, (rva, size) in directories.items():
        optional[112 + 8 * index:120 + 8 * index] = rva.to_bytes(4, 'little') + size.to_bytes(4, 'little')
    coff = ((0x8664).to_bytes(2, 'little') + (1).to_bytes(2, 'little') + bytes(4) + pointer.to_bytes(4, 'little')
            + len(symbols).to_bytes(4, 'little') + len(optional).to_bytes(2, 'little') + (0x22).to_bytes(2, 'little'))
    section = (b'.data\0\0\0' + len(payload).to_bytes(4, 'little') + va.to_bytes(4, 'little')
               + len(payload).to_bytes(4, 'little') + raw.to_bytes(4, 'little') + bytes(16))
    head = b'MZ' + bytes(58) + (64).to_bytes(4, 'little') + b'PE\0\0' + coff + bytes(optional) + section
    return head + bytes(raw - len(head)) + bytes(payload) + bytes(entries) + bytes(strings)


class StaticCodeGate(NoticeFixture):
    """Third-party code inside project PEs needs a reviewed, byte-pinned notice."""

    FOO = b'Foo licence text\n'

    def setUp(self):
        super().setUp()
        self.write(self.engine/'LICENSES/third-party/Foo.txt', self.FOO)
        self.write(self.engine/'LICENSES/third-party/SOURCES.json', json.dumps({
            'SDL3': {'file':'SDL.txt'}, 'zlib': {'file':'SDL.txt'}, 'Foo': {'file':'Foo.txt'},
            'notice_sha256': {'SDL.txt':hashlib.sha256(b'SDL notice').hexdigest(),
                              'Foo.txt':hashlib.sha256(self.FOO).hexdigest()}}).encode())
        self.write(self.ui/'foo.h', b'#define FOO_VERSION "1.0"\r\n')
        self.static = {
            'families': {
                'libfoo': {'symbols': ['^foo_'], 'markers': ['libfoo banner']},
                'suspicious': {'symbols': ['^bar_']},
                'graphics-only': {'symbols': ['^gfxonly_']},
            },
            'components': {
                'libfoo-1.0': {'families': ['libfoo'], 'roles': ['native'],
                               'evidence': [{'marker': 'libfoo 1\\.0\\x00'}],
                               'absent': [{'symbol': '^foo_docking_'}],
                               'source': [{'path': 'provider:recomp-ui:foo.h', 'contains': '#define FOO_VERSION "1.0"\n'}],
                               'notices': ['Foo']},
                'graphics-only-1': {'families': ['graphics-only'], 'roles': ['gx'], 'notices': ['Foo'],
                                    'optional': 'keeps the fixture catalogue non-empty'},
            },
        }
        self.save_static()
        self.roles = None

    def save_static(self):
        self.write(self.engine/'LICENSES/third-party'/notices.STATIC_CODE, json.dumps(self.static).encode())

    def collect(self):
        with patch.object(notices,'dependency_sources',return_value={'recomp-ui':[self.ui/'LICENSE']}):
            return notices.collect(stage=self.stage,engine=self.engine,title=self.title,
                products=self.products,project_files={'Game.exe'},provenance={'compiled':'fixed'},
                program_roles=self.roles)

    def program(self, **image):
        self.write(self.stage/'Game.exe', coff_pe(**image))

    def refused(self, *needles):
        with self.assertRaises(notices.NoticeError) as raised:
            self.collect()
        for needle in needles:
            self.assertIn(needle, str(raised.exception))
        self.assertFalse((self.stage/'LICENSES').exists())
        return str(raised.exception)

    def test_family_found_by_static_symbol_requires_and_stages_its_notice(self):
        self.program(body=b'libfoo 1.0\0', symbols=[('foo_decode_block', 1, 3)])
        receipt = self.collect()
        self.assertIn('Foo', receipt['dependencies'])
        by_path = {a['path']:a['components'] for a in receipt['artifacts']}
        self.assertIn('Foo', by_path['Game.exe'])
        self.assertEqual((self.stage/'LICENSES/Foo/Foo.txt').read_bytes(), self.FOO)
        notices.verify(self.stage, receipt)

    def test_family_found_by_marker_alone(self):
        self.program(body=b'libfoo banner\0libfoo 1.0\0', symbols=[('main', 1, 2)])
        self.assertIn('Foo', self.collect()['dependencies'])

    def test_evidence_without_its_notice_refuses_and_names_program_and_family(self):
        self.program(body=b'libfoo 1.0\0', symbols=[('foo_decode_block', 1, 2)])
        (self.engine/'LICENSES/third-party/Foo.txt').write_bytes(b'changed')
        self.refused('Game.exe: libfoo-1.0 (libfoo) has no usable notice Foo', 'Foo.txt')
        (self.engine/'LICENSES/third-party/Foo.txt').unlink()
        self.refused('Game.exe: libfoo-1.0')

    def test_family_without_a_catalogued_component_refuses(self):
        del self.static['components']['libfoo-1.0']
        self.save_static()
        self.program(symbols=[('foo_decode_block', 1, 2)])
        self.refused('Game.exe: contains libfoo code (foo_decode_block) with no catalogued component')

    def test_unknown_but_suspicious_library_refuses(self):
        self.program(symbols=[('bar_open_archive', 1, 2)])
        self.refused('Game.exe: contains suspicious code (bar_open_archive)')

    def test_unreviewed_version_refuses(self):
        self.program(body=b'libfoo 2.0\0', symbols=[('foo_decode_block', 1, 2)])
        self.refused('Game.exe: contains libfoo code')

    def test_absent_pattern_rejects_a_different_variant(self):
        self.program(body=b'libfoo 1.0\0', symbols=[('foo_decode_block', 1, 2), ('foo_docking_split', 1, 2)])
        self.refused('Game.exe: contains libfoo code')

    def test_changed_source_refuses(self):
        self.program(body=b'libfoo 1.0\0', symbols=[('foo_decode_block', 1, 2)])
        self.write(self.ui/'foo.h', b'#define FOO_VERSION "1.1"\n')
        self.refused('Game.exe: source of libfoo-1.0 differs from the reviewed version')
        self.static['components']['libfoo-1.0']['source'] = [{'path': 'provider:missing:foo.h', 'contains': 'x'}]
        self.save_static()
        self.refused('source of libfoo-1.0 differs')
        self.write(self.engine/'foo.h', b'FOO')  # an unknown base must not fall back to another root
        for check in ({'path': 'provider:recomp-ui:foo.h'}, {'path': 'build:foo.h', 'contains': 'FOO'}):
            self.static['components']['libfoo-1.0']['source'] = [check]
            self.save_static()
            self.refused('source of libfoo-1.0 differs')

    def test_import_thunks_and_imported_names_are_not_evidence(self):
        imported = ['foo_decode_block', 'libfoo_banner_entry', 'bar_open_archive']
        self.static['families']['libfoo']['markers'] = ['libfoo_banner', 'foo_decode_block']
        self.static['families']['suspicious']['markers'] = ['bar_open_archive']
        self.save_static()
        symbols = [(name, 1, 2) for name in imported] + [('__imp_' + name, 1, 2) for name in imported]
        symbols.append(('bar_undefined_reference', 0, 2))
        self.program(imports=imported, delay_imports=['bar_open_delayed'], symbols=symbols)
        self.static['families']['suspicious']['markers'].append('bar_open_delayed')
        self.save_static()
        receipt = self.collect()
        self.assertNotIn('Foo', receipt['dependencies'])
        image = (self.stage/'Game.exe').read_bytes()
        for name in imported + ['bar_open_delayed']:
            self.assertIn(name.encode(), image)  # the names are in the file, just not as evidence

    def test_role_expectation_refuses_a_stale_catalogue_unless_optional(self):
        self.roles = {'Game.exe': 'native'}
        self.program(body=b'no third-party code', symbols=[('main', 1, 2)])
        self.refused('native program: catalogued component libfoo-1.0 not detected')
        self.static['components']['libfoo-1.0']['optional'] = 'only in debug builds'
        self.save_static()
        self.collect()
        self.roles = {'Game.exe': 'gx'}
        del self.static['components']['libfoo-1.0']['optional']
        self.save_static()
        self.collect()  # not expected in the graphics module

    def test_malformed_catalogue_refuses(self):
        self.program(body=b'x')
        for change, needle in ((lambda c: c['components']['libfoo-1.0'].update(optional=' '), 'needs a reason'),
                               (lambda c: c['components']['libfoo-1.0'].update(families=['nope']), 'unknown family'),
                               (lambda c: c['components']['libfoo-1.0'].pop('roles'), 'needs roles'),
                               (lambda c: c['components']['libfoo-1.0'].update(evidence=[{}]), 'one symbol or marker'),
                               (lambda c: c['families'].update(empty={}), 'no usable evidence'),
                               (lambda c: c['families'].update(typo={'symbols': ['^typo_'], 'marker': ['typo']}), 'no usable evidence')):
            self.setUp()
            change(self.static); self.save_static(); self.program(body=b'x')
            self.refused(needle)
        (self.engine/'LICENSES/third-party'/notices.STATIC_CODE).unlink()
        self.refused('Missing static code catalogue')
        self.roles = {'Game.exe': 'player'}
        self.refused('Unknown program role')

    def test_source_notice_must_match_its_reviewed_upstream_text(self):
        self.static['components']['libfoo-1.0']['notices'] = ['recomp-ui']
        self.static['components']['libfoo-1.0']['text_lf_sha256'] = {
            'recomp-ui': [hashlib.sha256(b'UI notice\n').hexdigest()]}
        self.save_static()
        self.program(body=b'libfoo 1.0\0', symbols=[('foo_decode_block', 1, 2)])
        self.refused('libfoo-1.0 notice recomp-ui differs from the reviewed upstream text')
        self.write(self.ui/'LICENSE', b'UI notice\r\n')  # same text, CRLF checkout
        self.collect()

    def test_elf_programs_are_outside_the_gate(self):
        self.write(self.stage/'Game.exe', b'\x7fELF project fixture')
        self.roles = {'Game.exe': 'native'}
        self.collect()

    # Fail-open sweep: "could not look" must never read as "nothing found".
    def test_unreadable_program_refuses(self):
        self.write(self.stage/'Game.exe', b'MZ not a PE image')  # MZ stub without a PE header
        self.refused('Game.exe: cannot read program for the static code scan')
        self.write(self.stage/'Game.exe', b'MZproject fixture')
        with patch.object(notices, 'pe_static_view', return_value=None):
            self.program(body=b'x', symbols=[('main', 1, 2)])
            self.refused('Game.exe: cannot read program for the static code scan')

    def test_unreadable_bundled_dll_refuses(self):
        self.program(body=b'x', symbols=[('main', 1, 2)])
        self.write(self.stage/'SDL3.dll', b'MZ truncated')
        self.refused('SDL3.dll: cannot read program for the static code scan')

    def test_program_without_symbol_table_refuses(self):
        self.program(body=b'libfoo 1.0\0libfoo banner\0')
        self.refused('Game.exe: no COFF symbol table, so 2 symbol-only families (for example graphics-only, suspicious)')

    def test_empty_catalogue_sections_refuse(self):
        self.program(body=b'x', symbols=[('main', 1, 2)])
        for section in ('families', 'components'):
            self.setUp()
            self.static[section] = {}
            if section == 'families':
                self.static['components'] = {}
            self.save_static(); self.program(body=b'x', symbols=[('main', 1, 2)])
            self.refused('needs families and components')

    def test_role_without_a_staged_program_refuses(self):
        self.program(body=b'libfoo 1.0\0', symbols=[('foo_decode_block', 1, 2)])
        self.roles = {'Game.exe': 'native', 'gcnllr-native-gx.dll': 'gx'}
        with self.assertRaisesRegex(notices.NoticeError, 'role gx is not a staged project file: gcnllr-native-gx.dll'):
            self.collect()
        self.roles = {'Other.exe': 'native'}
        with self.assertRaisesRegex(notices.NoticeError, 'role native is not a staged project file: Other.exe'):
            self.collect()

    def test_project_program_without_a_role_refuses_when_roles_are_given(self):
        self.program(body=b'libfoo 1.0\0', symbols=[('foo_decode_block', 1, 2)])
        self.write(self.stage/'Tool.exe', coff_pe(symbols=[('main', 1, 2)]))
        with patch.object(notices,'dependency_sources',return_value={'recomp-ui':[self.ui/'LICENSE']}):
            with self.assertRaisesRegex(notices.NoticeError, 'Project files without a program role: Tool.exe'):
                notices.collect(stage=self.stage,engine=self.engine,title=self.title,products=self.products,
                                project_files={'Game.exe','Tool.exe'},provenance={},
                                program_roles={'Game.exe': 'native'})

    # Prebuilt and packaged DLLs: the same evidence rule, bound to the file name.
    def bundled_catalogue(self):
        self.static['families']['libbar'] = {'markers': ['libbar internal'], 'wide_markers': ['Bar wide message']}
        self.static['components']['sdl-libbar'] = {'families': ['libbar'], 'roles': ['bundled'],
                                                   'binaries': ['SDL3.dll'], 'notices': ['Foo']}
        self.save_static()

    def test_bundled_dll_family_requires_its_notice(self):
        self.bundled_catalogue()
        self.program(body=b'x', symbols=[('main', 1, 2)])
        self.write(self.stage/'SDL3.dll', coff_pe(body='Bar wide message'.encode('utf-16-le')))
        receipt = self.collect()
        by_path = {a['path']:a['components'] for a in receipt['artifacts']}
        self.assertEqual(by_path['SDL3.dll'], ['SDL3', 'Foo'])
        self.assertNotIn('Foo', by_path['Game.exe'])
        shutil.rmtree(self.stage/'LICENSES')
        (self.engine/'LICENSES/third-party/Foo.txt').write_bytes(b'changed')
        self.refused('SDL3.dll: sdl-libbar (libbar) has no usable notice Foo')

    def test_bundled_family_in_another_dll_or_a_project_program_refuses(self):
        self.bundled_catalogue()
        self.program(body=b'x', symbols=[('main', 1, 2)])
        self.write(self.stage/'zlib1.dll', coff_pe(body=b'libbar internal'))
        self.refused('zlib1.dll: contains libbar code')
        (self.stage/'zlib1.dll').unlink()
        self.program(body=b'libbar internal', symbols=[('main', 1, 2)])
        self.refused('Game.exe: contains libbar code')

    def test_catalogued_prebuilt_identity_and_components(self):
        self.bundled_catalogue()
        image = coff_pe(body=b'libbar internal')
        self.static['prebuilt'] = {'sdl3.dll': {'release': 'https://example.invalid/sdl.tar.gz',
                                                'sha256': [hashlib.sha256(image).hexdigest()],
                                                'components': ['sdl-libbar']}}
        self.save_static()
        self.program(body=b'x', symbols=[('main', 1, 2)])
        self.write(self.stage/'SDL3.dll', image)
        self.collect()
        shutil.rmtree(self.stage/'LICENSES')
        self.write(self.stage/'SDL3.dll', image + b'\0')
        self.refused('SDL3.dll: differs from the catalogued prebuilt binary (https://example.invalid/sdl.tar.gz)')
        other = coff_pe(body=b'no bundled code')
        self.static['prebuilt']['sdl3.dll']['sha256'] = [hashlib.sha256(other).hexdigest()]
        self.save_static()
        self.write(self.stage/'SDL3.dll', other)
        self.refused('SDL3.dll: catalogued bundled component sdl-libbar not detected')

    def test_malformed_bundled_catalogue_refuses(self):
        self.program(body=b'x', symbols=[('main', 1, 2)])
        cases = (({'families': ['libfoo'], 'roles': ['bundled'], 'notices': ['Foo']}, 'needs only the bundled role'),
                 ({'families': ['libfoo'], 'roles': ['bundled', 'native'], 'binaries': ['a.dll'], 'notices': ['Foo']},
                  'needs only the bundled role'),
                 ({'families': ['libfoo'], 'roles': ['native'], 'binaries': ['a.dll'], 'notices': ['Foo']},
                  'needs only the bundled role'))
        for entry, needle in cases:
            self.setUp(); self.program(body=b'x', symbols=[('main', 1, 2)])
            self.static['components']['x'] = entry; self.save_static()
            self.refused(needle)
        for prebuilt, needle in (({'a.dll': {'release': 'u', 'components': []}}, 'needs sha256, release'),
                                 ({'a.dll': {'sha256': ['0'], 'components': []}}, 'needs sha256, release'),
                                 ({'a.dll': {'sha256': ['0'], 'release': 'u', 'components': ['nope']}}, 'known components'),
                                 ({'a.dll': {'sha256': ['0'], 'release': 'u', 'components': ['libfoo-1.0']}},
                                  'not bound to its binary'),
                                 ([], 'prebuilt section must be an object')):
            self.setUp(); self.program(body=b'x', symbols=[('main', 1, 2)])
            self.static['prebuilt'] = prebuilt; self.save_static()
            self.refused(needle)


# Example evidence for each real catalogued family; a family missing here fails
# test_every_real_family_has_test_evidence, so new families get a test.
REAL_FAMILY_EVIDENCE = {
    'tinyfiledialogs': ['tinyfd_openFileDialog'], 'stb_image': ['stbi__parse_png_file'],
    'stb_image_write': ['stbiw__encode_png_line'], 'stb_truetype': ['stbtt_InitFont'],
    'stb_rect_pack': ['stbrp_pack_rects'], 'stb_textedit': ['_ZN5ImStbL16stb_textedit_keyEv'],
    'imgui': ['_ZN5ImGui10BeginChildEv'], 'imgui_freetype': ['_ZL22GImGuiFreeTypeFreeFunc'],
    'imgui_opengl3_loader': ['imgl3wGetProcAddress'], 'fmt': ['_ZN3fmt3v1211assert_failEv'],
    'xxhash': ['XXH3_64bits'], 'mbedtls': ['mbedtls_aes_crypt_cbc'], 'tiny-aes-c': ['AES_ECB_decrypt'],
    'freetype': ['FT_Init_FreeType'], 'abseil': ['_ZN4absl12lts_2024072213hash_internal10CityHash32Ev'],
    'magic_enum': ['_ZN10magic_enum6detail6namesEv'], 'aurora': ['_ZN6aurora10g_gameNameE'],
    'dawn-cpp': ['_ZN4wgpu11AdapterInfo11FreeMembersEv'], 'zlib': ['inflateInit2_'],
    'libpng': ['png_create_read_struct'], 'zstd': ['ZSTD_decompressStream'],
    'bzip2': ['BZ2_bzDecompress'], 'sqlite': ['sqlite3_open_v2'], 'SDL': ['SDL_Init'],
    'lua': ['lua_pcallk'], 'nlohmann-json': ['_ZN8nlohmann6detail5lexerEv'], 'tomlplusplus': ['_ZN4toml2v35parseEv'],
    'spdlog': ['_ZN6spdlog4infoEv'], 'miniz': ['mz_inflateInit'], 'minizip': ['unzOpen64'],
    'lz4': ['LZ4_decompress_safe'], 'lzo': ['lzo1x_decompress'], 'liblzma': ['lzma_code'],
    'brotli': ['BrotliDecoderDecompress'], 'harfbuzz': ['hb_buffer_create'], 'openssl': ['OPENSSL_init_ssl'],
    'glad': ['gladLoadGL'], 'lodepng': ['lodepng_decode32'], 'cjson': ['cJSON_Parse'],
    'picojson': ['_ZN8picojson5valueC1Ev'], 'pugixml': ['_ZN4pugi12xml_documentC1Ev'],
    'tracy': ['___tracy_emit_zone_begin'], 'boost': ['_ZN5boost6system8categoryEv'], 'capstone': ['cs_disasm'],
    'glslang': ['_ZN7glslang7TShaderC1Ev'], 'spirv-tools': ['_ZN8spvtools3opt4PassC1Ev'],
    'spirv-cross': ['_ZN11spirv_cross8CompilerC1Ev'], 'tint': ['_ZN4tint7ProgramC1Ev'],
    'vulkan-memory-allocator': ['vmaCreateAllocator'], 'rmlui': ['_ZN3Rml7ContextC1Ev'],
    'lunasvg': ['plutovg_surface_create'], 'implot': ['_ZN6ImPlot9BeginPlotEv'], 'hidapi': ['hid_enumerate'],
    'libusb': ['libusb_init'], 'curl': ['curl_easy_init'], 'libspng': ['spng_ctx_new'],
    'ed25519': ['ed25519_sign'], 'enet': ['enet_host_create'], 'cubeb': ['cubeb_init'],
    'libiconv': ['libiconv_open'], 'libjpeg': ['jpeg_read_header'], 'libwebp': ['WebPDecodeRGBA'],
    'protobuf': ['_ZN6google8protobuf7MessageC1Ev'], 'googletest': ['_ZN7testing4TestC1Ev'],
    'rcheevos': ['rc_client_create'], 'tinygltf': ['_ZN8tinygltf11TinyGLTFC1Ev'],
    'spirv-headers': [b'SPV_AMD_shader_ballot'],
}
# Evidence a real component asks for beyond its family (symbols and bytes).
REAL_COMPONENT_EVIDENCE = {
    'tinyfiledialogs-3.21.3': ([], b'\x003.21.3\x00'), 'stb_truetype-1.26': (['stbtt_InitFont'], b''),
    'imgui-1.91.9b-imstb': (['_ZN5ImStbL16stb_textedit_keyEv'], b''),
    'imgui-1.91.9b': ([], b'\x001.91.9b\x00'),
    'imgui-docking-1.91.9b': (['_ZN5ImGui16DockContextAddNodeEv'], b'\x001.91.9b\x00'),
    'imgui-docking-1.91.9b-imstb': (['_ZN5ImStbL16stb_textedit_keyEv', '_ZN5ImGui16DockContextAddNodeEv'],
                                    b'\x001.91.9b\x00'),
    'fmt-12.1.0': (['_ZN3fmt3v1211assert_failEv'], b''),
    'abseil-20240722.0': (['_ZN4absl12lts_2024072213hash_internal10CityHash32Ev'], b''),
    'dawn-abseil-a09ceefd': ([], b'?$Hash@_K@hash_internal@absl@@'),
    'dawn-spirv-tools-12a6f05b': ([], b'SPIRV-Tools v2026.2 12a6f05b92753f1cbbbc9e13612adc4c7b1c0c72'),
}
PROJECT_SOURCE_NOTICES = {'Dear-ImGui', 'fmt', 'mbedTLS', 'tiny-aes-c', 'provider-recomp-image-core'}


class RealStaticCatalog(NoticeFixture):
    """The committed catalogue: texts pinned, every family and component exercised."""

    def setUp(self):
        super().setUp()
        self.real, self.catalog = self.use_real_catalog()
        self.static = notices.load_static_catalog(self.real)

    def test_catalogued_texts_are_pinned_to_their_upstream_blobs(self):
        for component in ('stb','tinyfiledialogs','FreeType','abseil-cpp','aurora','magic_enum','xxHash',
                          'SPIRV-Tools','SPIRV-Headers','hidapi'):
            entry = self.catalog[component]
            self.assertTrue(entry['repository'].startswith('https://'))
            self.assertTrue(entry.get('commit'))
            for name in entry['files']:
                data = (self.real/name).read_bytes()
                self.assertEqual(hashlib.sha256(data).hexdigest(), self.catalog['notice_sha256'][name])
                if 'blobs' in entry:
                    blob = hashlib.sha1(b'blob %d\0' % len(data) + data).hexdigest()
                    self.assertEqual(blob, entry['blobs'][name], name)
        free = (self.real/'FreeType/FTL.TXT').read_bytes()
        self.assertIn(b'The FreeType Project LICENSE', free)
        self.assertIn(b'Apache License', (self.real/'abseil-cpp/LICENSE').read_bytes())

    def test_every_component_names_resolvable_notices(self):
        for name, entry in self.static['components'].items():
            for notice in entry['notices']:
                self.assertTrue(notice in self.catalog or notice in PROJECT_SOURCE_NOTICES, (name, notice))
            for notice in entry.get('text_lf_sha256', {}):
                self.assertIn(notice, entry['notices'])

    def test_every_real_family_has_test_evidence(self):
        self.assertEqual(set(REAL_FAMILY_EVIDENCE), set(self.static['families']))

    def image(self, evidence, body=b''):
        """PE with str evidence as defined symbols and bytes evidence in its data."""
        return coff_pe(body=body + b'\0'.join(e for e in evidence if isinstance(e, bytes)),
                       symbols=[(s, 1, 2) for s in evidence if isinstance(s, str)] or [('main', 1, 2)])

    def scan(self, evidence, body=b'', relative='Game.exe', bundled=False):
        with patch.object(notices, '_source_holds', return_value=True):
            return notices.static_code(self.image(evidence, body), relative, self.static, {}, bundled)

    def test_each_present_family_requires_its_reviewed_notice(self):
        covered = set()
        for name, entry in self.static['components'].items():
            symbols, body = REAL_COMPONENT_EVIDENCE.get(name, ([], b''))
            family = entry['families'][0]
            bundled = notices.BUNDLED in entry['roles']
            relative = entry['binaries'][0] if bundled else 'Game.exe'
            found, problems = self.scan([*REAL_FAMILY_EVIDENCE[family], *symbols], body, relative, bundled)
            self.assertEqual(problems, [], name)
            self.assertIn(name, {n for n, _ in found}, name)
            covered.update(entry['families'])
            if bundled:
                continue  # the staged flow for bundled DLLs is StaticCodeGate's, with fixture identities
            # Project source notices (Dear ImGui, mbedTLS, ...) are not in this fixture;
            # their refusal is test_source_notice_components_refuse_without_their_texts.
            if any(set(e['notices']) & (PROJECT_SOURCE_NOTICES - set(self.catalog)) for _, e in found):
                continue
            self.write(self.stage/'Game.exe', self.image([*REAL_FAMILY_EVIDENCE[family], *symbols], body))
            with patch.object(notices, '_source_holds', return_value=True):
                receipt = self.collect()
            for notice in entry['notices']:
                self.assertIn(notice, receipt['dependencies'])
                item = self.catalog[notice]
                for file in item.get('files', [item.get('file')]):
                    staged = self.stage/'LICENSES'/notice/(Path(file).name if Path(file).suffix.lower() in
                                                            ('.txt', '.md') else Path(file).name + '.txt')
                    self.assertEqual(staged.read_bytes(), (self.real/file).read_bytes())
            notices.verify(self.stage, receipt)
            shutil.rmtree(self.stage/'LICENSES')
        self.assertEqual(covered, {f for e in self.static['components'].values() for f in e['families']})

    def test_families_without_a_component_refuse(self):
        reviewed = {f for e in self.static['components'].values() if notices.BUNDLED not in e['roles']
                    for f in e['families']}
        unknown = sorted(set(self.static['families']) - reviewed)
        self.assertGreater(len(unknown), 40)
        for family in unknown:
            found, problems = self.scan(REAL_FAMILY_EVIDENCE[family])
            self.assertEqual(len(problems), 1, family)
            self.assertIn(f'contains {family} code', problems[0])

    def test_source_notice_components_refuse_without_their_texts(self):
        for name, entry in self.static['components'].items():
            missing = set(entry['notices']) & (PROJECT_SOURCE_NOTICES - set(self.catalog))
            if not missing:
                continue
            symbols, body = REAL_COMPONENT_EVIDENCE.get(name, ([], b''))
            self.write(self.stage/'Game.exe', self.image([*REAL_FAMILY_EVIDENCE[entry['families'][0]], *symbols], body))
            with patch.object(notices, '_source_holds', return_value=True):
                with self.assertRaisesRegex(notices.NoticeError, f'{name} .* has no usable notice'):
                    self.collect()
            self.assertFalse((self.stage/'LICENSES').exists())


if __name__ == '__main__':
    unittest.main()
