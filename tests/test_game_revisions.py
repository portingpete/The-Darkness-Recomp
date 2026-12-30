"""Check approved revision pairs and shared AOT contracts using synthetic XEXs."""
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import game_revisions
from check_game_revision import execution_info, inspect_revision
import native_imports
from xex_image import decode_xex


BASE = 0x82000000


def digest(data):
    return hashlib.sha256(data).hexdigest()


def fixture():
    header, image = bytearray(0x400), bytearray(0x1000)
    def be(offset, value):
        struct.pack_into('>I', header, offset, value)
    be(0, 0x58455832); be(8, len(header)); be(16, 0x80); be(20, 5)
    for index, (key, value) in enumerate(((0x3ff, 0x70), (0x10100, BASE + 0x400),
                                         (0x10201, BASE), (0x103ff, 0x240), (0x20104, 0x200))):
        be(24 + index * 8, key); be(28 + index * 8, value)
    be(0x70, 8); be(0x74, 0)
    be(0x84, len(image)); be(0x190, BASE)
    struct.pack_into('>IIII', header, 0x200, 64, BASE + 0x700, 8, 4)
    strings = b'xboxkrnl.exe\0\0\0\0'
    library_size = 48
    struct.pack_into('>III', header, 0x240, 12 + len(strings) + library_size, len(strings), 1)
    header[0x24c:0x24c + len(strings)] = strings
    library = 0x24c + len(strings)
    be(library, library_size)
    struct.pack_into('>HHII', header, library + 36, 0, 2, BASE + 0x800, BASE + 0x820)
    image[:2] = b'MZ'
    struct.pack_into('<I', image, 0x3c, 0x80)
    image[0x80:0x84] = b'PE\0\0'
    struct.pack_into('<HHIIIHH', image, 0x84, 0x1f2, 3, 0, 0, 0, 0xe0, 0x102)
    struct.pack_into('<H', image, 0x98, 0x10b)
    for index, (name, rva, size, flags) in enumerate(((b'.text', 0x400, 0x40, 0x60000020),
                                                    (b'.pdata', 0x500, 0x10, 0x40000040),
                                                    (b'.rdata', 0x600, 0x80, 0x40000040))):
        offset = 0x178 + index * 40
        image[offset:offset + len(name)] = name
        struct.pack_into('<II', image, offset + 8, size, rva)
        struct.pack_into('<I', image, offset + 36, flags)
    image[0x400:0x404] = bytes.fromhex('4e800020')
    struct.pack_into('>I', image, 0x800, 0x42)
    struct.pack_into('>I', image, 0x820, 0x01000043)
    return bytes(header), bytes(image)


class GameRevisionTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix='darkrecomp-revisions-')
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        (self.root / 'config').mkdir()
        self.header, self.image = fixture()
        self.catalog = self.root / 'config/game_revisions.toml'

    def write_catalog(self, revisions, fingerprint=None):
        if fingerprint is None:
            fingerprint = game_revisions.compatibility_sha256(self.header, self.image)
        text = f'format = 1\ncompatibility_sha256 = "{fingerprint}"\n'
        for name, xex, image in revisions:
            text += ('\n[[revision]]\n' + f'name = {json.dumps(name)}\n'
                     + f'xex_sha256 = "{digest(xex)}"\nimage_sha256 = "{digest(image)}"\n')
        self.catalog.write_text(text)

    def test_localization_changes_preserve_shared_profile(self):
        localized = bytearray(self.image)
        localized[0x607] = 0xff
        stock_xex = self.header + self.image
        localized_xex = self.header + localized
        self.write_catalog([('Original', stock_xex, self.image), ('Russian', localized_xex, localized)])
        for xex in (stock_xex, localized_xex):
            header, image = decode_xex(xex)
            self.assertEqual(len(game_revisions.validate_image(self.root, xex, header, image)), 2)

    def test_unknown_whole_file_is_rejected_despite_matching_code(self):
        approved = self.header + self.image
        self.write_catalog([('Original', approved, self.image)])
        localized = bytearray(self.image)
        localized[0x607] = 0xff
        with self.assertRaisesRegex(RuntimeError, 'Unsupported default.xex revision'):
            game_revisions.validate_image(self.root, self.header + localized, self.header, localized)

    def test_read_only_report_distinguishes_profile_from_approval(self):
        stock = self.header + self.image
        self.write_catalog([('Original', stock, self.image)])
        before = self.catalog.read_bytes()
        known = inspect_revision(stock, self.catalog)
        self.assertTrue(known['approved'])
        self.assertEqual(known['revision'], 'Original')
        for offset, matches in ((0x607, True), (0x400, False)):
            changed = bytearray(self.image)
            changed[offset] ^= 1
            report = inspect_revision(self.header + changed, self.catalog)
            self.assertEqual(report['matches_aot_profile'], matches)
            self.assertFalse(report['approved'])
            self.assertIsNone(report['revision'])
        bad = inspect_revision(b'bad', self.catalog)
        self.assertFalse(bad['approved'])
        self.assertEqual(bad['xex_sha256'], digest(b'bad'))
        self.assertIn('error', bad)
        self.assertEqual(self.catalog.read_bytes(), before)

    def test_isolated_inspector_imports_the_staged_execution_parser(self):
        tools = self.root / 'tools'
        tools.mkdir()
        for name in ('check_game_revision.py', 'game_revisions.py', 'xex_image.py', 'setup_linux.py'):
            (tools / name).write_bytes((ROOT / 'tools' / name).read_bytes())
        script = (
            'import sys\n'
            'from pathlib import Path\n'
            'tools = Path(sys.argv[1]).resolve()\n'
            'sys.path.insert(0, str(tools))\n'
            'import check_game_revision, setup_linux\n'
            'assert Path(check_game_revision.__file__).resolve().parent == tools\n'
            'assert Path(setup_linux.__file__).resolve().parent == tools\n'
            'assert check_game_revision.execution_info is setup_linux.execution_info\n'
        )
        result = subprocess.run(
            [sys.executable, '-I', '-B', '-c', script, str(tools)],
            cwd=self.root, capture_output=True, text=True, timeout=20,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_execution_info_survives_decode_failure_without_approving_a_copy(self):
        self.write_catalog([('Original', self.header + self.image, self.image)])
        header = bytearray(self.header)
        struct.pack_into('>I', header, 20, 6)
        struct.pack_into('>II', header, 64, 0x40006, len(header) - 24)
        struct.pack_into('>IIII', header, len(header) - 24,
                         0x20fb0d97, 0x10000101, 0x10000100, 0x545407ee)
        expected = {'title_id': '545407EE', 'media_id': '20FB0D97',
                    'version': '10000101', 'base_version': '10000100'}
        for raw in (header, header + self.image):
            result = inspect_revision(bytes(raw), self.catalog)
            self.assertEqual(result['execution_info'], expected)
            self.assertFalse(result['approved'])
        self.assertIn('error', inspect_revision(bytes(header), self.catalog))
        self.assertIsNone(execution_info(self.header))
        for field, value in ((0, 0), (8, 23), (8, len(header) + 1), (20, 0xffffffff),
                             (24, 0x40006), (68, 64), (68, len(header) - 23), (68, 0xffffffff)):
            invalid = bytearray(header)
            struct.pack_into('>I', invalid, field, value)
            self.assertIsNone(execution_info(invalid), (field, value))

    def test_moving_xex_payload_offsets_preserves_contracts(self):
        moved = bytearray(self.header)
        moved[0x300:0x310] = self.header[0x200:0x210]
        struct.pack_into('>I', moved, 28 + 4 * 8, 0x300)
        self.assertEqual(game_revisions.compatibility_sha256(moved, self.image),
                         game_revisions.compatibility_sha256(self.header, self.image))

    def test_raw_and_decoded_hashes_must_match_the_same_record(self):
        xex = self.header + self.image
        wrong_image = bytearray(self.image)
        wrong_image[0x607] = 0xff
        self.write_catalog([('Original', xex, wrong_image)])
        with self.assertRaisesRegex(RuntimeError, 'differs from its approved revision'):
            game_revisions.validate_image(self.root, xex, self.header, self.image)

    def test_new_hash_pair_cannot_bypass_code_or_loader_contracts(self):
        baseline = game_revisions.compatibility_sha256(self.header, self.image)
        mutations = {
            'code': ('image', 0x403),
            'unwind metadata': ('image', 0x500),
            'section layout': ('image', 0x178 + 8),
            'entry point': ('header', 28 + 8),
            'TLS slots': ('header', 0x203),
            'TLS template': ('image', 0x700),
            'import ordinal': ('image', 0x803),
            'import thunk': ('image', 0x82f),
            'import library metadata': ('header', 0x25c + 12),
        }
        for name, (target, offset) in mutations.items():
            with self.subTest(contract=name):
                header, image = bytearray(self.header), bytearray(self.image)
                (header if target == 'header' else image)[offset] ^= 1
                xex = header + image
                self.write_catalog([('Changed', xex, image)], baseline)
                with self.assertRaisesRegex(RuntimeError, 'contracts differ'):
                    game_revisions.validate_image(self.root, xex, header, image)

    def test_malformed_layout_metadata_is_bounded(self):
        mutations = (
            ('header', 20, 0xffffffff, '>I'),  # optional-header count
            ('header', 28 + 3 * 8, 0xfffffff0, '>I'),  # imports outside header
            ('header', 0x244, 0xffffffff, '>I'),  # import string-table size
            ('header', 0x248, 0xffffffff, '>I'),  # library count
            ('header', 0x25c, 0xffffffff, '>I'),  # library size
            ('header', 0x25c + 38, 0xffff, '>H'),  # descriptor count
            ('header', 0x204, BASE - 4, '>I'),  # TLS template below image
            ('image', 0x3c, 0xffffffff, '<I'),  # PE header outside image
            ('image', 0x178 + 8, 0xffffffff, '<I'),  # code section size
        )
        for target, offset, value, form in mutations:
            with self.subTest(target=target, offset=offset):
                header, image = bytearray(self.header), bytearray(self.image)
                struct.pack_into(form, header if target == 'header' else image, offset, value)
                with self.assertRaises(ValueError):
                    game_revisions.compatibility_sha256(header, image)

    def test_duplicate_revision_identity_is_rejected(self):
        xex = self.header + self.image
        self.write_catalog([('Original', xex, self.image), ('Duplicate', xex, self.image)])
        with self.assertRaisesRegex(ValueError, 'Duplicate game revision'):
            game_revisions.load_catalog(self.catalog)

    def test_duplicate_optional_header_is_rejected(self):
        header = bytearray(self.header)
        struct.pack_into('>I', header, 24 + 4 * 8, 0x103ff)
        with self.assertRaisesRegex(ValueError, 'Duplicate XEX optional header'):
            game_revisions.compatibility_sha256(header, self.image)

    def test_generation_emits_all_approved_records_for_either_source(self):
        localized = bytearray(self.image)
        localized[0x607] = 0xff
        stock_xex, localized_xex = self.header + self.image, self.header + localized
        self.write_catalog([('Original', stock_xex, self.image), ('Russian', localized_xex, localized)])
        out = self.root / 'generated'
        out.mkdir()
        (out / 'ppc_recomp_shared.h').write_text('PPC_EXTERN_FUNC(__imp__FixtureCall)\n')
        (self.root / 'runtime/native').mkdir(parents=True)
        exports = self.root / 'refs/UnleashedRecomp/tools/XenonRecomp/XenonUtils/xbox'
        exports.mkdir(parents=True)
        for library in ('xam', 'xboxkrnl'):
            (exports / f'{library}_table.inc').write_text('XE_EXPORT(module, 0x42, FixtureData, type)\n')
        (self.root / 'Darkness').mkdir()
        for xex, image in ((stock_xex, self.image), (localized_xex, localized)):
            with self.subTest(source=digest(xex)):
                (self.root / 'Darkness/default.xex').write_bytes(xex)
                native_imports.generate(self.root, out)
                metadata = (out / 'ppc_image_metadata.h').read_text()
                self.assertIn('DarkRecomp::Native::GameRevision kGameRevisions[]', metadata)
                self.assertIn(digest(stock_xex), metadata)
                self.assertIn(digest(localized_xex), metadata)
                self.assertIn(f'kGameImageSha256[] = "{digest(image)}"', metadata)
                self.assertIn('{0x82000800, "FixtureData"}', metadata)

    def test_unknown_source_is_rejected_before_decode(self):
        self.write_catalog([('Original', self.header + self.image, self.image)])
        (self.root / 'Darkness').mkdir()
        (self.root / 'Darkness/default.xex').write_bytes(b'unapproved executable')
        with patch.object(game_revisions, 'decode_xex') as decode:
            with self.assertRaisesRegex(RuntimeError, 'Unsupported default.xex revision'):
                game_revisions.validate_source(self.root)
            decode.assert_not_called()


if __name__ == '__main__':
    unittest.main()
