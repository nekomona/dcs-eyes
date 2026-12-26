"""Run with python -B -m unittest discover -s gui -p test_view_discovery.py."""
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from cockpit_config import export_cockpit as exporter


class ViewDiscovery(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.module = Path(tmp.name) / 'Aircraft'
        self.module.mkdir()
        self.calls = []

    def add(self, name, text=''):
        path = self.module / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding='utf-8')
        return str(path)

    def probe(self, folder, path, flag):
        self.assertEqual(flag, '--views-only')
        self.calls.append(path)
        return subprocess.CompletedProcess([], 0, Path(path).read_bytes(), b'')

    def find(self):
        return exporter._find_views(str(self.module), self.probe)

    row = '#view\t1\t0 0 0\t3 0.94 0\t\t\t\n'

    def test_working_default_does_not_search(self):
        root = self.add('Views.lua', self.row)
        self.add('Other/Views.lua', self.row.replace('0.94', '0.80'))
        with patch.object(exporter.os, 'walk', side_effect=AssertionError('unexpected search')):
            self.assertEqual(self.find(), (root, None))
        self.assertEqual(self.calls, [root])

    def test_numbered_mixed_case_and_unrelated_files(self):
        for name in ['entry.lua', 'SnapViews.lua', 'Views.lua.bak', 'Display/viewport.lua', 'Other.lua']:
            self.add(name, self.row)
        nested = self.add('Entry/03_vIeWs.LUA', self.row)
        self.assertEqual(self.find(), (nested, None))
        self.assertEqual(self.calls, [nested])

    def test_bad_default_and_malformed_candidates(self):
        self.add('Views.lua', '')
        self.add('A/Views.lua', self.row.replace('0.94', 'nan'))
        self.add('B/Views.lua', self.row.replace('3 0.94 0', '3 0.94'))
        self.add('C/Views.lua', self.row.replace('\t\t\t', '\t2 1\t\t'))
        self.add('D/Views.lua', self.row * 2)
        nested = self.add('Pilot/Setup/Views.lua', self.row)
        self.assertEqual(self.find(), (nested, None))

    def test_conflicting_variants(self):
        self.add('One/Views.lua', self.row)
        self.add('Two/Views.lua', self.row.replace('0.94', '0.8'))
        with self.assertRaisesRegex(ValueError, 'Conflicting cockpit views'):
            self.find()

    def test_equivalent_variants_have_stable_order(self):
        self.add('Two/Views.lua', self.row)
        first = self.add('One/Views.lua', self.row)
        self.assertEqual(self.find(), (first, None))

    def test_no_view_or_failed_candidate(self):
        self.assertIsNone(self.find()[0])
        self.add('Views.lua')
        failure = subprocess.CompletedProcess([], 1, b'', b'missing dependency')
        path, reason = exporter._find_views(str(self.module), lambda *args: failure)
        self.assertIsNone(path)
        self.assertIn('Views.lua: missing dependency', reason)

    def test_redirected_file_and_directory_are_not_followed(self):
        # Simulate a junction and a file symlink even on Windows without symlink privileges.
        link = self.add('Views.lua', self.row)
        self.add('OtherModule/Views.lua', self.row)
        redirected = {link, str(self.module / 'OtherModule')}
        resolve = exporter.os.path.realpath

        def realpath(path):
            if path in redirected:
                return str(self.module.parent / 'outside')
            return resolve(path)

        with patch.object(exporter.os.path, 'realpath', side_effect=realpath):
            self.assertIsNone(self.find()[0])
        self.assertEqual(self.calls, [])

    def test_real_interpreter(self):
        dcs = exporter.default_dcs_folder()
        if not dcs or not (Path(dcs) / 'bin' / 'luae.exe').is_file():
            self.skipTest('Set DCS_ROOT to run the offline Lua test')
        self.add('Views.lua', 'stale = true; error("broken root")')
        self.add('Entry/point.lua', 'return {3, 0.94, 0}')
        nested = self.add('Entry/03_Views.lua', '''
            assert(not stale)
            local p = dofile(current_mod_path .. '/Entry/point.lua')
            ViewSettings = {Cockpit = {[2] = {EyePoint={0,0,0}, CockpitLocalPoint=p}}}
        ''')
        self.add('Cockpit/clickabledata.lua', 'assert(ViewSettings.Cockpit[2]); elements = {}')
        result = exporter.export_aircraft(dcs, str(self.module), 'Example')
        self.assertEqual(result['sources']['views'], nested)
        self.assertEqual(result['seats'][0]['seat'], 2)
        self.assertEqual(result['seats'][0]['cockpit_local_point'], [3, 0.94, 0])


if __name__ == '__main__':
    unittest.main()
