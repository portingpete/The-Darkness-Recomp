"""Exercise package rejection with real load-command bytes and filesystem data."""
import json
import os
from pathlib import Path
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import package_macos as package


def executable(cpu=0x0100000C, dylib='/usr/lib/libSystem.B.dylib', minimum=14 << 16):
    name = dylib.encode() + b'\0'
    size = (24 + len(name) + 7) & ~7
    library = struct.pack('<6I', 0xC, size, 24, 0, 1, 1) + name
    library += bytes(size - len(library))
    build = struct.pack('<6I', 0x32, 24, 1, minimum, 26 << 16, 0)
    return struct.pack('<8I', 0xFEEDFACF, cpu, 0, 2, 2, len(build + library), 0, 0) + build + library


class PackageMacTests(unittest.TestCase):
    def test_custom_output_cannot_write_into_original_game_or_app(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            build = root / 'build_macos'
            package.validate_output_paths(root, build, build / 'packages')
            for output in (root / 'Darkness/packages', root / 'darkness/packages',
                           build / 'DarkRecomp.app/Contents/Resources/packages'):
                with self.subTest(output=output):
                    with self.assertRaisesRegex(ValueError, 'game dump, or saves'):
                        package.validate_output_paths(root, build, output)

    def test_real_load_commands_reject_wrong_architecture_and_external_dependencies(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / 'DarkRecomp'
            path.write_bytes(executable())
            self.assertEqual(package.macho_metadata(path)['minimum_macos'], '14.0.0')
            path.write_bytes(executable(cpu=0x01000007))  # A thin x86_64 executable.
            with self.assertRaisesRegex(ValueError, 'thin arm64'):
                package.macho_metadata(path)
            for dependency in ('@rpath/libavcodec.dylib', '/opt/homebrew/lib/libavcodec.dylib',
                               '/usr/lib/../../Users/test/libinjected.dylib'):
                with self.subTest(dependency=dependency):
                    path.write_bytes(executable(dylib=dependency))
                    with self.assertRaisesRegex(ValueError, 'Non-system dylib'):
                        package.macho_metadata(path)
            path.write_bytes(executable(minimum=13 << 16))
            with self.assertRaisesRegex(ValueError, '14.0 or newer'):
                package.macho_metadata(path)

    def test_truncated_binary_cannot_supply_unchecked_metadata(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / 'DarkRecomp'
            path.write_bytes(executable()[:-1])
            with self.assertRaisesRegex(ValueError, 'Truncated'):
                package.macho_metadata(path)

    def test_older_source_timestamp_cannot_hide_stale_native_content(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            names = {'CMakeLists.txt': 'project(Fixture)',
                     'tools/update_native_stamp.py': '# fixture tool',
                     'cmake/NativeCompilationStamp.cmake': '# fixture module',
                     'renderer/child.cpp': 'int value() {return 7;}'}
            for name, text in names.items():
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(text)
            build = root / 'build'
            build.mkdir()
            package.native_stamp.update(root, build / 'native_inputs.h')
            fingerprint = json.loads((build / 'native_inputs.json').read_text())['fingerprint']
            self.assertEqual(package.source_snapshot(root, build)['fingerprint'], fingerprint)
            source = root / 'renderer/child.cpp'
            source.write_text('int value() {return 11;}')
            os.utime(source, (1, 1))
            with self.assertRaisesRegex(ValueError, 'stale package'):
                package.source_snapshot(root, build)

    def test_chmod_without_byte_or_mtime_change_cannot_package_unrunnable_app(self):
        with tempfile.TemporaryDirectory() as temporary:
            app = Path(temporary) / 'DarkRecomp.app'
            for name in package.APP_FILES:
                path = app / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(b'fixture')
            binary = app / 'Contents/MacOS/DarkRecomp'
            binary.write_bytes(executable())
            binary.chmod(0o755)
            digest, modified = package.sha256(binary), binary.stat().st_mtime_ns
            binary.chmod(0o644)
            self.assertEqual(package.sha256(binary), digest)
            self.assertEqual(binary.stat().st_mtime_ns, modified)
            with self.assertRaisesRegex(ValueError, 'execute permission'):
                package.verify_app(app)

    def test_bundle_rejects_game_dump_saves_and_symlink_escape(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            app = root / 'DarkRecomp.app'
            for name in package.APP_FILES:
                path = app / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(b'fixture')
            self.assertEqual(set(package.bundle_files(app)), package.APP_FILES)
            for name in ('Contents/Resources/Darkness/default.xex', 'Contents/Resources/saves/save.dat'):
                extra = app / name
                extra.parent.mkdir(parents=True)
                extra.write_bytes(b'private game/user content')
                with self.assertRaisesRegex(ValueError, 'Unexpected bundle'):
                    package.bundle_files(app)
                extra.unlink()
                extra.parent.rmdir()
            binary = app / 'Contents/MacOS/DarkRecomp'
            binary.unlink()
            original = root / 'default.xex'
            original.write_bytes(b'original game bytes')
            binary.symlink_to(original)
            with self.assertRaisesRegex(ValueError, 'Symlinks'):
                package.bundle_files(app)
            self.assertEqual(original.read_bytes(), b'original game bytes')


if __name__ == '__main__':
    unittest.main()
