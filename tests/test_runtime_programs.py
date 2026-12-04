# SPDX-License-Identifier: GPL-3.0-or-later
"""Regression: stale program declarations must fail before compilation."""
import copy
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from runtime_programs import write_program_table


class RuntimeProgramReceipt(unittest.TestCase):
    def test_declaration_must_match_original_compiler_input(self):
        program = {'content_index': 1, 'sha1': '2' * 40, 'compression': 'lz11'}
        product = {'package': {'Boot': 'title/00010001/41424344/content/0000000a.app'},
                   'original': {'boot_sha1': '1' * 40, 'program': program}}
        manifest = {'catalog': {'path': 'catalog'}, 'recipe': {
            'originals': [{'title_id': '0001000141424344', 'boot_sha256': '3' * 64}],
            'input': {'programs': [{'title_id': '0001000141424344',
                                   'boot_sha1': '1' * 40, 'program': program}]}}}
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / 'catalog').mkdir()
            (root / 'inputs.json').write_text(json.dumps(manifest))
            (root / 'catalog/prepared.json').write_text(json.dumps({
                'dol_inputs': [{'sha256': '3' * 64, 'entry': 0x80004000}]}))
            output = root / 'original-programs.inc'
            write_program_table(product, {}, root, output)
            accepted = output.read_bytes()
            for field, value in (('sha1', '4' * 40), ('content_index', 2)):
                with self.subTest(field=field):
                    changed = copy.deepcopy(product)
                    changed['original']['program'][field] = value
                    with self.assertRaisesRegex(ValueError, 'compiler input receipt'):
                        write_program_table(changed, {}, root, output)
                    self.assertEqual(output.read_bytes(), accepted)


if __name__ == '__main__':
    unittest.main()
