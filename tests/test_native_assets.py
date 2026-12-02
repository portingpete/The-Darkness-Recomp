"""Real menu/template generation must disregard restored old timestamps."""
import json
import os
from pathlib import Path
import plistlib
import shutil
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import verify_native_assets as assets
import update_native_stamp as stamp


class NativeAssetsTests(unittest.TestCase):
    def fixture(self, directory):
        root = Path(directory) / 'source'
        build = Path(directory) / 'build'
        for name in ('tools/verify_native_assets.py', 'tools/update_native_stamp.py',
                     'tools/compile_native_menu_text.py', 'assets/localization/native_menu_ru.json',
                     'assets/localization/subtitle_menu.json', 'app/macos/Info.plist.in'):
            target = root / name
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(ROOT / name, target)
        return root, build

    def test_backdated_actual_generator_changes_generated_bytes(self):
        with tempfile.TemporaryDirectory() as directory:
            root, build = self.fixture(directory)
            assets.synchronize(root, build, groups=('menu_text',))
            header = build / 'native_assets/native_menu_text.generated.h'
            old = header.read_bytes()
            script = root / 'tools/compile_native_menu_text.py'
            script.write_text(script.read_text() + '\nif __name__ == "__main__":\n'
                              '    args.output.write_bytes(args.output.read_bytes() + b"\\n// changed generator\\n")\n')
            os.utime(script, (1, 1))
            with self.assertRaisesRegex(ValueError, 'stale'):
                assets.synchronize(root, build, verify=True, groups=('menu_text',))
            assets.synchronize(root, build, groups=('menu_text',))
            self.assertNotEqual(header.read_bytes(), old)
            self.assertTrue(header.read_bytes().endswith(b'// changed generator\n'))

    def test_backdated_catalog_regenerates_real_header_and_changes_source_stamp(self):
        with tempfile.TemporaryDirectory() as directory:
            root, build = self.fixture(directory)
            (root / 'CMakeLists.txt').write_text('project(Fixture)')
            (root / 'cmake').mkdir()
            (root / 'cmake/NativeCompilationStamp.cmake').write_text('# fixture')
            assets.synchronize(root, build, groups=('menu_text',))
            header = build / 'native_assets/native_menu_text.generated.h'
            old = header.read_bytes()
            fingerprint = stamp.snapshot(root)['fingerprint']
            path = root / 'assets/localization/native_menu_ru.json'
            catalog = json.loads(path.read_text())
            key = next(key for key, value in catalog['strings'].items() if value['max_glyphs'] >= 4)
            catalog['strings'][key]['text'] = 'ТЕСТ'
            path.write_text(json.dumps(catalog, ensure_ascii=False))
            os.utime(path, (1, 1))
            self.assertNotEqual(stamp.snapshot(root)['fingerprint'], fingerprint)
            with self.assertRaisesRegex(ValueError, 'stale'):
                assets.synchronize(root, build, verify=True, groups=('menu_text',))
            assets.synchronize(root, build, groups=('menu_text',))
            self.assertNotEqual(header.read_bytes(), old)

    def test_generated_corruption_is_repaired_and_identical_outputs_keep_mtime(self):
        with tempfile.TemporaryDirectory() as directory:
            root, build = self.fixture(directory)
            assets.synchronize(root, build, groups=('menu_text',))
            header = build / 'native_assets/native_menu_text.generated.h'
            expected, modified = header.read_bytes(), header.stat().st_mtime_ns
            assets.synchronize(root, build, groups=('menu_text',))
            self.assertEqual(header.stat().st_mtime_ns, modified)
            header.write_bytes(b'corrupted cached header')
            os.utime(header, (1, 1))
            with self.assertRaisesRegex(ValueError, 'stale'):
                assets.synchronize(root, build, verify=True, groups=('menu_text',))
            assets.synchronize(root, build, groups=('menu_text',))
            self.assertEqual(header.read_bytes(), expected)
            self.assertEqual(header.stat().st_mode & 0o777, 0o644)

    def test_backdated_info_template_is_not_a_stale_bundle_configuration(self):
        with tempfile.TemporaryDirectory() as directory:
            root, build = self.fixture(directory)
            assets.synchronize(root, build, groups=('info',))
            source = root / 'app/macos/Info.plist.in'
            source.write_text(source.read_text().replace('The Darkness Recomp', 'Fixture renamed'))
            os.utime(source, (1, 1))
            with self.assertRaisesRegex(ValueError, 'stale'):
                assets.synchronize(root, build, verify=True, groups=('info',))
            assets.synchronize(root, build, groups=('info',))
            plist = plistlib.loads((build / 'DarkRecomp.app/Contents/Info.plist').read_bytes())
            self.assertEqual(plist['CFBundleDisplayName'], 'Fixture renamed')
            self.assertEqual(plist['LSMinimumSystemVersion'], '14.0')


if __name__ == '__main__':
    unittest.main()
