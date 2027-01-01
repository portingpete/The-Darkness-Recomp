"""Host AES decoding and malformed-input checks without original game files."""
from pathlib import Path
from importlib.util import find_spec
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from xex_image import decrypt, decode_xex


class XexImageTests(unittest.TestCase):
    @unittest.skipUnless(sys.platform in ('darwin', 'win32') or
                         (sys.platform.startswith('linux') and find_spec('cryptography')), 'AES provider')
    def test_aes_cbc_zero_iv_without_padding(self):
        # AES-128's all-zero single-block known answer. This independently
        # checks provider selection, operation, IV, key size, and padding.
        ciphertext = bytes.fromhex('66e94bd4ef8a2c3b884cfa59ca342b2e')
        self.assertEqual(decrypt(ciphertext, bytes(16)), bytes(16))

    def test_encrypted_payload_must_be_nonempty_complete_blocks(self):
        for size in (0, 1, 15, 17, 31):
            with self.subTest(size=size), self.assertRaises(ValueError):
                decrypt(bytes(size), bytes(16))

    def test_truncated_headers_are_rejected_before_decryption(self):
        for source in (b'', b'XEX2', b'XEX2' + bytes(20), bytes(64)):
            with self.subTest(length=len(source)), self.assertRaises(ValueError):
                decode_xex(source)


if __name__ == '__main__':
    unittest.main()
