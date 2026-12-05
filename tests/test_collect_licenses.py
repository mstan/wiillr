# SPDX-License-Identifier: GPL-3.0-or-later
"""Focused closure tests, following GBA's validate-before-staging tests."""
import hashlib
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

spec = importlib.util.spec_from_file_location('notices', Path(__file__).parents[1] / 'tools/collect_licenses.py')
notices = importlib.util.module_from_spec(spec)
spec.loader.exec_module(notices)


class NoticeCatalog(unittest.TestCase):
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
        self.write(self.stage/'Game.exe', b'MZproject fixture')
        self.products = {'source_roots':[str(self.engine)], 'consumer':{},
                         'providers':{'recomp-ui':{'path':str(self.ui)}}}

    def write(self,path,data):
        path.parent.mkdir(parents=True,exist_ok=True)
        path.write_bytes(data)

    def collect(self):
        with patch.object(notices,'dependency_sources',return_value={'recomp-ui':[self.ui/'LICENSE']}):
            return notices.collect(stage=self.stage,engine=self.engine,title=self.title,
                products=self.products,project_files={'Game.exe'},provenance={'compiled':'fixed'})

    def test_only_staged_dependencies_are_selected(self):
        self.write(self.stage/'SDL3.dll', b'MZSDL fixture')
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
        self.write(self.stage/'dxil.dll',b'MZdxil fixture')
        self.write(self.stage/'dxcompiler.dll',b'MZdxcompiler fixture')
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


if __name__ == '__main__':
    unittest.main()
