"""Exercise Linux setup with local archives and fake launchers only."""
from contextlib import redirect_stdout
from dataclasses import replace
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
import urllib.error
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import package_release
import setup_linux


def write_archive(path, root, entries):
    """Write (relative name, kind, payload) entries beneath a fixture root."""
    with tarfile.open(path, "w:gz") as archive:
        directory = tarfile.TarInfo(root)
        directory.type = tarfile.DIRTYPE
        directory.mode = 0o755
        archive.addfile(directory)
        for name, kind, payload in entries:
            member = tarfile.TarInfo(f"{root}/{name}" if root else name)
            member.mode = 0o755 if kind in ("dir", "executable") else 0o644
            if kind == "dir":
                member.type = tarfile.DIRTYPE
            elif kind in ("symlink", "hardlink"):
                member.type = tarfile.SYMTYPE if kind == "symlink" else tarfile.LNKTYPE
                member.linkname = payload
            elif kind == "fifo":
                member.type = tarfile.FIFOTYPE
            elif kind == "device":
                member.type = tarfile.CHRTYPE
                member.devmajor = 1
                member.devminor = 3
            else:
                member.type = tarfile.REGTYPE
                payload = payload.encode() if isinstance(payload, str) else payload
                member.size = len(payload)
                archive.addfile(member, io.BytesIO(payload))
                continue
            archive.addfile(member)
    return hashlib.sha256(path.read_bytes()).hexdigest()


FAKE_UMU = """#!/usr/bin/env python3
import json, os, pathlib, sys
capture = os.environ.get("SETUP_TEST_CAPTURE")
if capture:
    pathlib.Path(capture).write_text(json.dumps({
        "argv": sys.argv[1:], "cwd": os.getcwd(),
        "environment": {key: value for key, value in os.environ.items()
                        if key in ("WINEPREFIX", "GAMEID", "PROTONPATH", "WINEDLLOVERRIDES", "UMU_FOLDERS_PATH",
                                   "LD_LIBRARY_PATH", "LIBGL_DRIVERS_PATH", "MESA_D3D12_DEFAULT_ADAPTER_NAME",
                                   "GALLIUM_DRIVER", "SETUP_TEST_GRAPHICS", "PRESSURE_VESSEL_BWRAP",
                                   "DARKRECOMP_REAL_BWRAP", "DARKRECOMP_RUNTIME_PARENT",
                                   "DARKRECOMP_SETUP_LOG_DIR", "PRESSURE_VESSEL_VARIABLE_DIR",
                                   "PRESSURE_VESSEL_GC_RUNTIMES", "PROTON_USE_WINED3D",
                                   "PROTON_LOG", "WINEDEBUG", "UMU_RUNTIME_UPDATE")}
    }))
sys.exit(int(os.environ.get("SETUP_TEST_EXIT", "0")))
"""


class SetupFixture(unittest.TestCase):
    def setUp(self):
        environment = patch.dict(os.environ, RECOMPLAUNCHER_DATA="")
        environment.start()
        self.addCleanup(environment.stop)
        temporary = tempfile.TemporaryDirectory(prefix="dark Linux setup & test! ")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.source = self.root / "source checkout"
        self.source.mkdir()
        (self.source / "Launch.sh").write_bytes((ROOT / "Launch.sh").read_bytes())
        self.binary = self.source / "build_native/Release"
        self.binary.mkdir(parents=True)
        for name in package_release.BINARIES + package_release.CRT_REQUIRED:
            (self.binary / name).write_bytes(("fixture " + name).encode())
        self.game = self.root / "private game dump"
        (self.game / "Content").mkdir(parents=True)
        (self.game / "System").mkdir()
        (self.game / "default.xex").write_bytes(b"private game fixture")
        (self.game / "Content/data.bin").write_bytes(b"private content fixture")
        (self.game / "System/data.bin").write_bytes(b"private system fixture")
        self.install = self.root / "Linux installation"
        self.crt = self.root / "mixed case runtime"
        self.crt.mkdir()
        for name in package_release.CRT_REQUIRED:
            (self.crt / name.upper()).write_bytes(("CRT " + name).encode())
        self.umu_archive = self.root / "umu-fixture.tar.gz"
        self.proton_archive = self.root / "proton-fixture.tar.gz"
        umu_hash = write_archive(self.umu_archive, "umu", [
            ("umu-run", "executable", FAKE_UMU),
            ("umu_run.py", "symlink", "umu-run"),
        ])
        proton_hash = write_archive(self.proton_archive, "GE-Proton-fixture", [
            ("proton", "executable", "#!/bin/sh\nexit 99\n"),
            ("version", "file", "fixture\n"),
            ("files", "dir", None),
            ("files/lib", "dir", None),
            ("files/lib/library.so.1", "file", b"library fixture"),
            ("files/lib/library.so", "symlink", "library.so.1"),
        ])
        self.umu = setup_linux.ToolSpec("UMU", "fixture", "https://example.invalid/umu",
                                        umu_hash, "umu", ("umu-run",))
        self.proton = setup_linux.ToolSpec("GE-Proton", "fixture", "https://example.invalid/proton",
                                           proton_hash, "GE-Proton-fixture", ("proton",))
        for name, value in (("UMU", self.umu), ("PROTON", self.proton)):
            mock = patch.object(setup_linux, name, value)
            mock.start()
            self.addCleanup(mock.stop)
        no_network = patch("urllib.request.urlopen", side_effect=AssertionError("Unexpected network access"))
        no_network.start()
        self.addCleanup(no_network.stop)
        tools = self.source / "tools"
        tools.mkdir()
        (tools / "wsl_graphics.py").write_text(
            "#!/usr/bin/env python3\nimport os, sys\n"
            "os.environ['SETUP_TEST_GRAPHICS'] = 'called'\n"
            "os.execvp(sys.argv[1], sys.argv[1:])\n", encoding="utf-8")

    def setup(self, **options):
        defaults = dict(source=self.source, game_dir=self.game, install=self.install,
                        umu_archive=self.umu_archive, proton_archive=self.proton_archive,
                        skip_download=True, wsl=False)
        defaults.update(options)
        with redirect_stdout(io.StringIO()):
            return setup_linux.setup(**defaults)

    def snapshot(self, directory):
        """Capture contents and times without following any directory links."""
        snapshot = {}
        if not directory.exists():
            return snapshot
        for parent, directories, files in os.walk(directory, followlinks=False):
            for name in directories + files:
                path = Path(parent) / name
                stat = path.lstat()
                relative = str(path.relative_to(directory))
                if path.is_symlink():
                    contents = ("link", os.readlink(path))
                elif path.is_file():
                    contents = ("file", path.read_bytes())
                else:
                    contents = ("directory",)
                snapshot[relative] = (contents, stat.st_mtime_ns, stat.st_mode & 0o7777)
        return snapshot

    def seed_existing_tools(self):
        self.install.mkdir(mode=0o700)
        for spec, archive in ((self.umu, self.umu_archive), (self.proton, self.proton_archive)):
            staging = self.root / ("existing-" + spec.root)
            extracted = setup_linux.extract_archive(archive, staging, spec.root)
            extracted.rename(self.install / spec.root)
            staging.rmdir()


class AtomicInstallTests(unittest.TestCase):
    """Exercise the file commit step with tiny fixtures and no external tools."""

    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="atomic install ")
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.install = self.root / 'install'
        self.install.mkdir()
        self.source = self.root / 'payload'
        self.source.write_bytes(b'original file')
        self.relative = Path('game/payload')
        self.destination = self.install / self.relative

    def sync(self):
        files = {self.relative: (self.source, True)}
        with patch.dict(os.environ, RECOMPLAUNCHER_DATA=""), \
                patch.object(setup_linux, 'installed_tool', return_value=True), redirect_stdout(io.StringIO()):
            return setup_linux.sync_install(self.root, self.root, self.install, files, [],
                                            None, None, True, False, False)

    def test_malformed_install_receipt_preserves_current_install(self):
        self.sync()
        receipt = self.install / setup_linux.MANIFEST
        original = receipt.read_bytes()
        bad_umu = {setup_linux.UMU.name: None}
        bad_files = {setup_linux.PROTON.name: {"files": []}}
        for label, contents in (
            ("duplicate", b'{"tools": {},' + original[1:]),
            ("record", json.dumps(dict(json.loads(original), tools=bad_umu)).encode()),
            ("files", json.dumps(dict(json.loads(original), tools=bad_files)).encode()),
            ("deep", b'[' * 4096 + b']' * 4096),
        ):
            with self.subTest(label=label):
                receipt.write_bytes(contents)
                with self.assertRaisesRegex(setup_linux.SetupError, 'manifest'):
                    self.sync()
                self.assertEqual(receipt.read_bytes(), contents)
                self.assertEqual(self.destination.read_bytes(), b'original file')
                self.assertFalse((self.install / setup_linux.UPDATE_MARKER).exists())

    def test_nonregular_receipt_rejected_before_read(self):
        receipt = self.install / setup_linux.MANIFEST
        receipt.mkdir()
        with self.assertRaisesRegex(setup_linux.SetupError, 'manifest'):
            self.sync()
        self.assertTrue(receipt.is_dir())
        self.assertFalse(self.destination.exists())

    def test_changed_source_cannot_publish_a_stale_manifest(self):
        publish = setup_linux.atomic_bytes

        def replace_source(path, *args):
            publish(path, *args)
            if path.name == setup_linux.UPDATE_MARKER:
                # A concurrent replacement after hashing can be exactly the same length.
                self.source.write_bytes(b'modified file')

        with patch.object(setup_linux, 'atomic_bytes', replace_source):
            with self.assertRaisesRegex(setup_linux.SetupError, 'changed'):
                self.sync()
        self.assertFalse(self.destination.exists())
        self.assertFalse((self.install / setup_linux.MANIFEST).exists())
        self.assertTrue((self.install / setup_linux.UPDATE_MARKER).is_file())
        self.source.write_bytes(b'original file')
        manifest = self.sync()
        self.assertEqual(manifest['files'][str(self.relative)], setup_linux.hash_file(self.destination))

    def test_failed_publish_cleans_only_its_own_file(self):
        previous = self.install / '.play-linux.sh-untouched'
        previous.write_bytes(b'private fixture')
        original_replace = Path.replace

        def deny(temporary, path):
            if path == self.destination or path.name == 'play-linux.sh':
                raise OSError('simulated commit failure')
            return original_replace(temporary, path)

        with patch.object(Path, 'replace', deny):
            with self.assertRaisesRegex(OSError, 'simulated commit failure'):
                self.sync()
        self.assertEqual(list(self.install.glob('.play-linux.sh-*')), [previous])
        self.assertEqual(previous.read_bytes(), b'private fixture')
        self.assertTrue((self.install / setup_linux.UPDATE_MARKER).is_file())
        self.sync()

        self.destination.unlink()
        with patch.object(Path, 'replace', deny):
            with self.assertRaisesRegex(OSError, 'simulated commit failure'):
                self.sync()
        self.assertFalse(list(self.destination.parent.glob('.payload-*')))
        self.sync()
        self.assertEqual(self.destination.read_bytes(), b'original file')

    def test_broken_download_leaves_no_partial_archive(self):
        class Broken(io.BytesIO):
            def read(self, size=-1):
                if self.tell():
                    raise OSError('simulated dropped connection')
                return super().read(size)

        with patch('urllib.request.urlopen', side_effect=[Broken(b'partial'), Broken(b'partial')]) as fetch:
            with self.assertRaisesRegex(setup_linux.SetupError, 'stopped after 7 bytes.*--umu-archive'):
                setup_linux.get_archive(setup_linux.UMU, None, self.install, False)
        self.assertEqual(fetch.call_count, 2)
        self.assertEqual(list((self.install / 'downloads').iterdir()), [])

    def test_bad_proton_digest_retries_once_from_the_pinned_asset(self):
        contents = b'complete'
        tool = replace(setup_linux.PROTON, sha256=hashlib.sha256(contents).hexdigest(), archive_bytes=len(contents))
        log = io.StringIO()
        with patch('urllib.request.urlopen', side_effect=[io.BytesIO(b'badbytes'), io.BytesIO(contents)]) as fetch, \
                redirect_stdout(log):
            result = setup_linux.get_archive(tool, None, self.install, False)
        self.assertEqual(result.read_bytes(), contents)
        self.assertEqual(list(result.parent.iterdir()), [result])
        self.assertIn('SHA256 mismatch', log.getvalue())
        primary, retry = [call.args[0] for call in fetch.call_args_list]
        self.assertEqual(primary.full_url, tool.url)
        self.assertEqual(retry.full_url,
                         'https://api.github.com/repos/GloriousEggroll/proton-ge-custom/releases/assets/566986538')
        self.assertEqual(retry.get_header('Accept'), 'application/octet-stream')
        self.assertEqual(retry.get_header('Accept-encoding'), 'identity')
        self.assertEqual(retry.get_header('Cache-control'), 'no-cache')

    def test_torn_or_wrong_tool_transfers_are_never_published(self):
        contents = b'full'
        tool = replace(setup_linux.UMU, sha256=hashlib.sha256(contents).hexdigest(), archive_bytes=len(contents))
        partial = io.BytesIO(contents)
        partial.status = 206
        bad_header = io.BytesIO(contents)
        bad_header.headers = {'Content-Length': '99'}
        for first, reason in ((partial, 'HTTP 206'), (bad_header, 'Content-Length'), (io.BytesIO(b'fu'), '2 of 4'),
                              (io.BytesIO(b'full!'), 'exceeds 4'), (io.BytesIO(b'junk'), 'SHA256 mismatch')):
            log = io.StringIO()
            with self.subTest(reason=reason), redirect_stdout(log), \
                    patch('urllib.request.urlopen', side_effect=[first, io.BytesIO(b'JUNK')]) as fetch:
                with self.assertRaisesRegex(setup_linux.SetupError, 'SHA256 mismatch.*' + tool.sha256 + '.*--umu-archive'):
                    setup_linux.get_archive(tool, None, self.install, False)
                self.assertIn(reason, log.getvalue())
                self.assertTrue(first.closed)
                self.assertEqual(fetch.call_count, 2)
                self.assertEqual(list((self.install / 'downloads').iterdir()), [])

    def test_network_failure_does_not_expose_signed_urls_or_retry_local_errors(self):
        tool = replace(setup_linux.UMU, sha256=hashlib.sha256(b'ok').hexdigest(), archive_bytes=2)
        url = 'https://example.invalid/?secret=private'
        error = urllib.error.HTTPError(url, 503, url, {}, io.BytesIO())
        log = io.StringIO()
        with patch('urllib.request.urlopen', side_effect=[error, TimeoutError(url)]), redirect_stdout(log):
            with self.assertRaisesRegex(setup_linux.SetupError, 'TimeoutError.*--umu-archive') as caught:
                setup_linux.get_archive(tool, None, self.install, False)
        self.assertIn('HTTP 503', log.getvalue())
        self.assertNotIn('secret', log.getvalue() + str(caught.exception))
        self.assertTrue(error.closed)
        with patch('urllib.request.urlopen', return_value=io.BytesIO(b'ok')) as fetch, \
                patch.object(setup_linux, 'atomic_output', side_effect=OSError('disk full')):
            with self.assertRaisesRegex(OSError, 'disk full'):
                setup_linux.get_archive(tool, None, self.install, False)
        fetch.assert_called_once()

    def test_existing_offline_and_local_repair_paths_never_fetch(self):
        tool = setup_linux.PROTON
        cache = self.install / 'downloads' / tool.url.rsplit('/', 1)[-1]
        with patch('urllib.request.urlopen', side_effect=AssertionError('unexpected download')):
            with self.assertRaisesRegex(setup_linux.SetupError, 'archive missing'):
                setup_linux.get_archive(tool, None, self.install, True)
            with self.assertRaisesRegex(setup_linux.SetupError, 'repair requires'):
                setup_linux.get_archive(setup_linux.UMU, None, self.install, False, local_repair=True)
            cache.parent.mkdir()
            cache.write_bytes(b'wrong')
            for supplied in (cache, None):
                with self.assertRaisesRegex(setup_linux.SetupError, 'archive SHA256'):
                    setup_linux.get_archive(tool, supplied, self.install, False)
            self.assertEqual(cache.read_bytes(), b'wrong')

    def test_download_checks_all_chunks_before_publishing_and_can_retry(self):
        archive = b'x' * (1024 * 1024) + b'final bytes'
        url = 'https://example.invalid/tool.tar'
        tool = setup_linux.ToolSpec('test', '1', url, hashlib.sha256(archive).hexdigest(), 'tool', ())
        dest = self.install / 'downloads/tool.tar'
        with patch('urllib.request.urlopen', return_value=io.BytesIO(archive[:-1] + b'!')):
            with self.assertRaisesRegex(setup_linux.SetupError, 'SHA256'):
                setup_linux.get_archive(tool, None, self.install, False)
        self.assertEqual(list(dest.parent.iterdir()), [])
        with patch('urllib.request.urlopen', return_value=io.BytesIO(archive)):
            self.assertEqual(setup_linux.get_archive(tool, None, self.install, False), dest)
        self.assertEqual(dest.read_bytes(), archive)
        self.assertEqual(setup_linux.get_archive(tool, None, self.install, True), dest)


class ArchiveSafetyTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="dark archive test ")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.archive = self.root / "fixture.tar.gz"
        self.staging = self.root / "staging"
        self.attempt = 0

    def extract(self, entries):
        write_archive(self.archive, "tool", entries)
        self.attempt += 1
        self.staging = self.root / f"staging-{self.attempt}"
        return setup_linux.extract_archive(self.archive, self.staging, "tool")

    @unittest.skipUnless(os.name == "posix", "Linux symlink extraction")
    def test_relative_symlinks_and_executable_mode_are_preserved(self):
        result = self.extract([
            ("bin", "dir", None), ("lib", "dir", None),
            ("lib/library.so.1", "file", b"library"),
            ("lib/library.so", "symlink", "library.so.1"),
            ("bin/library.so", "symlink", "../lib/library.so"),
            ("bin/run", "executable", "#!/bin/sh\nexit 0\n"),
        ])
        self.assertEqual(result, self.staging / "tool")
        self.assertTrue((result / "bin/library.so").is_symlink())
        self.assertEqual((result / "bin/library.so").read_bytes(), b"library")
        self.assertEqual((result / "bin/run").stat().st_mode & 0o111, 0o111)

    def test_traversal_and_absolute_member_names_are_rejected(self):
        for name in ("../escaped", "dir/../../escaped"):
            with self.subTest(name=name), self.assertRaises((RuntimeError, ValueError)):
                self.extract([(name, "file", b"unsafe")])
        with tarfile.open(self.archive, "w:gz") as archive:
            member = tarfile.TarInfo(str(self.root / "escaped"))
            member.size = 6
            archive.addfile(member, io.BytesIO(b"unsafe"))
        with self.assertRaises((RuntimeError, ValueError)):
            setup_linux.extract_archive(self.archive, self.staging, "tool")
        self.assertFalse((self.root / "escaped").exists())

    def test_absolute_and_escaping_link_targets_are_rejected(self):
        for target in ("/tmp/outside", "../outside", "dir/../../outside"):
            with self.subTest(target=target), self.assertRaises((RuntimeError, ValueError)):
                self.extract([("link", "symlink", target)])

    def test_hardlinks_and_special_files_are_rejected(self):
        for kind in ("hardlink", "fifo", "device"):
            with self.subTest(kind=kind), self.assertRaises((RuntimeError, ValueError)):
                self.extract([("run", "file", b"safe"), ("unsafe", kind, "tool/run")])

    def test_symlink_ancestors_are_rejected_regardless_of_archive_order(self):
        entries = [("directory", "dir", None), ("alias", "symlink", "directory"),
                   ("alias/payload", "file", b"must not follow the link")]
        for order in (entries, list(reversed(entries))):
            with self.subTest(order=order), self.assertRaises((RuntimeError, ValueError)):
                self.extract(order)

    def test_regular_file_ancestors_are_rejected(self):
        with self.assertRaises((RuntimeError, ValueError)):
            self.extract([("file", "file", b"regular"), ("file/payload", "file", b"invalid")])

    def test_symlink_expansion_before_parent_components_cannot_escape(self):
        with self.assertRaises((RuntimeError, ValueError)):
            self.extract([("alias", "symlink", "."),
                          ("escape", "symlink", "alias/../outside")])

    def test_symlink_cycles_are_rejected(self):
        with self.assertRaises((RuntimeError, ValueError)):
            self.extract([("first", "symlink", "second"), ("second", "symlink", "first")])

    def test_duplicate_member_paths_are_rejected(self):
        with self.assertRaises((RuntimeError, ValueError)):
            self.extract([("run", "file", b"first"), ("./run", "file", b"second")])

    @unittest.skipUnless(os.name == "posix", "Linux symlink extraction")
    def test_existing_staging_symlink_cannot_redirect_extraction(self):
        outside = self.root / "outside"
        outside.mkdir()
        marker = outside / "preserved"
        marker.write_bytes(b"outside data")
        self.staging.symlink_to(outside, target_is_directory=True)
        write_archive(self.archive, "tool", [("run", "file", b"must stay inside staging")])
        with self.assertRaises((RuntimeError, ValueError, FileExistsError)):
            setup_linux.extract_archive(self.archive, self.staging, "tool")
        self.assertEqual(marker.read_bytes(), b"outside data")
        self.assertFalse((outside / "tool").exists())

    @unittest.skipUnless(os.name == "posix", "Linux symlink extraction")
    def test_python310_filter_fallback_preserves_links_and_rejects_escapes(self):
        with patch.dict(tarfile.__dict__):
            tarfile.__dict__.pop("data_filter", None)
            result = self.extract([("run", "executable", b"runner"), ("alias", "symlink", "run")])
            self.assertEqual((result / "alias").read_bytes(), b"runner")
            with self.assertRaises((RuntimeError, ValueError)):
                self.extract([("alias", "symlink", "."), ("escape", "symlink", "alias/../outside")])


@unittest.skipUnless(os.name == "posix", "Linux installation")
class LinuxSetupTests(SetupFixture):
    def test_direct_setup_defaults_avoid_windows_drives(self):
        with patch.object(Path, 'home', return_value=self.root), patch.object(setup_linux, 'setup') as setup:
            for source, expected in (
                ('/mnt/c/Downloads/Release', self.root / '.local/share/darkrecomp'),
                ('/mnt/K/Releases', self.root / '.local/share/darkrecomp'),
                ('/mnt/card/Release', Path('/mnt/card/Release-linux')),
                (self.source, self.source.with_name(self.source.name + '-linux')),
            ):
                with self.subTest(source=source):
                    self.assertEqual(setup_linux.main(['--source', str(source)]), 0)
                    self.assertEqual(setup.call_args.args[2], expected)
            self.assertEqual(setup_linux.main(['--source', '/mnt/c/Release',
                                               '--install-dir', str(self.install), '--check']), 0)
            self.assertEqual(setup.call_args.args[2], self.install)
        with self.assertRaisesRegex(setup_linux.SetupError, 'Linux filesystem'):
            setup_linux.validate_install(Path('/mnt/c/Release-linux'), self.source, self.game)

    def test_packaged_revision_check_runs_before_copy_and_download(self):
        path = self.source / "RELEASE.json"
        actual = setup_linux.hash_file(self.game / "default.xex")
        expected = "a" * 64
        path.write_text(json.dumps({"game_xex_sha256": [expected]}), encoding="utf-8")
        with self.assertRaisesRegex(setup_linux.SetupError, "does not support") as error:
            self.setup(umu_archive=None, proton_archive=None, skip_download=False)
        self.assertIn(actual, str(error.exception))
        self.assertIn(expected, str(error.exception))
        self.assertFalse(self.install.exists())
        path.write_text(json.dumps({"game_xex_sha256": [expected, actual]}), encoding="utf-8")
        self.setup()
        self.assertTrue((self.install / "LINUX_SETUP.json").is_file())
        path.write_text('{"version":"v0.1.10"}', encoding="utf-8")
        self.setup(check=True)

    def test_bad_release_revision_list_preserves_existing_install(self):
        self.setup()
        before = self.snapshot(self.install)
        path = self.source / "RELEASE.json"
        for value in (None, "a" * 64, [], [4], ["abc"], ["f" * 65]):
            path.write_text(json.dumps({"game_xex_sha256": value}), encoding="utf-8")
            with self.subTest(value=value), self.assertRaisesRegex(setup_linux.SetupError, "revision list"):
                self.setup()
        self.assertEqual(before, self.snapshot(self.install))

    def write_packaging_fixture_manifest(self, *, revision=True):
        entries = {
            path.relative_to(self.source).as_posix(): hashlib.sha256(path.read_bytes()).hexdigest()
            for path in (self.source / "Launch.sh", *self.binary.iterdir(), self.source / "tools/wsl_graphics.py")
        }
        manifest = {"version": "v0.1.10", "commit": "fixture", "sha256": entries}
        if revision:
            manifest["game_xex_sha256"] = [hashlib.sha256((self.game / "default.xex").read_bytes()).hexdigest()]
        (self.source / "RELEASE.json").write_text(json.dumps(manifest), encoding="utf-8")
        return manifest

    def test_packaged_file_hashes_allow_casefolded_names_and_optional_content(self):
        manifest = self.write_packaging_fixture_manifest()
        crt = self.binary / "msvcp140.dll"
        crt = crt.rename(crt.with_name("MSVCP140.DLL"))
        packaged = manifest["sha256"]
        packaged["build_native/Release/msvcp140.dll"] = packaged["build_native/Release/msvcp140.dll"].upper()
        (self.source / "README.md").write_bytes(b"verified instructions")
        packaged["README.md"] = hashlib.sha256(b"verified instructions").hexdigest()
        packaged["CONTROLS.md"] = "a" * 64  # Optional documentation may be absent.
        packaged["Launch.cmd"] = "b" * 64   # The Linux backend does not consume it.
        (self.binary / "custom.dll").write_bytes(b"locally supplied optional DLL")
        (self.source / "RELEASE.json").write_text(json.dumps(manifest), encoding="utf-8")

        with patch.object(setup_linux, "hash_file", wraps=setup_linux.hash_file) as hasher:
            result = self.setup()
        for path in (crt, self.binary / "DarkRecomp.exe", self.game / "default.xex"):
            self.assertEqual(sum(call.args == (path,) for call in hasher.call_args_list), 1)
        self.assertEqual(result["files"]["game/README.md"], packaged["README.md"])
        self.assertEqual((self.install / "game/build_native/Release/custom.dll").read_bytes(),
                         b"locally supplied optional DLL")
        self.assertTrue((self.install / "game/build_native/Release/MSVCP140.DLL").is_file())
        self.setup(check=True)

    def test_older_file_manifest_allows_explicit_crt_fallback(self):
        self.write_packaging_fixture_manifest(revision=False)
        (self.binary / "msvcp140.dll").unlink()
        # Supply a different redist under the same source root. This path is
        # independently selected, even though the ZIP listed the missing DLL.
        crt = self.source / "local CRT"
        crt.mkdir()
        (crt / "MSVCP140.DLL").write_bytes(b"caller selected redist")
        self.setup(crt_dir=crt)
        copied = self.install / "game/build_native/Release/MSVCP140.DLL"
        self.assertEqual(copied.read_bytes(), b"caller selected redist")
        self.setup(crt_dir=crt, check=True)

    def test_legacy_source_without_file_hashes_is_supported(self):
        manifest = self.source / "RELEASE.json"
        self.setup()
        before = self.snapshot(self.install)
        manifest.write_text('{"version":"v0.1.8"}', encoding="utf-8")
        self.setup(check=True)
        self.assertEqual(self.snapshot(self.install), before)

    def test_release_hash_mismatch_fails_before_fresh_installation(self):
        manifest = self.write_packaging_fixture_manifest()
        instructions = self.source / "README.md"
        instructions.write_bytes(b"packaged instructions")
        manifest["sha256"]["README.md"] = hashlib.sha256(instructions.read_bytes()).hexdigest()
        (self.source / "RELEASE.json").write_text(json.dumps(manifest), encoding="utf-8")
        for path in (self.binary / "DarkRecomp.exe", instructions):
            with self.subTest(path=path.name):
                original = path.read_bytes()
                path.write_bytes(b"nonempty bytes from a different release")
                try:
                    with self.assertRaisesRegex(setup_linux.SetupError, f"SHA256 mismatch: .*{path.name}"):
                        self.setup()
                    self.assertFalse(self.install.exists())
                finally:
                    path.write_bytes(original)

    def test_release_manifest_rejects_missing_or_ambiguous_required_hashes(self):
        manifest = self.write_packaging_fixture_manifest()
        expected = manifest["sha256"]
        executable = "build_native/Release/DarkRecomp.exe"
        for entries in (None, {key: value for key, value in expected.items() if key != executable},
                        {**expected, executable.upper(): expected[executable]}):
            with self.subTest(entries=entries):
                document = dict(manifest, sha256=entries)
                (self.source / "RELEASE.json").write_text(json.dumps(document), encoding="utf-8")
                with self.assertRaisesRegex(setup_linux.SetupError, "(?i)file hash manifest"):
                    self.setup()
                self.assertFalse(self.install.exists())

    def test_missing_declared_optional_dll_cannot_install_a_partial_release(self):
        optional = self.binary / "msvcp140_1.dll"
        optional.write_bytes(b"packaged optional runtime")
        self.write_packaging_fixture_manifest()
        optional.unlink()
        with self.assertRaisesRegex(setup_linux.SetupError, r"Missing DLL listed in RELEASE\.json: .*msvcp140_1"):
            self.setup()
        self.assertFalse(self.install.exists())

    def test_release_hash_mismatch_preserves_installed_generation(self):
        self.write_packaging_fixture_manifest()
        self.setup()
        checkpoint = self.install / "game/saves/00000001_DEFAULT/Checkpoint"
        checkpoint.parent.mkdir(parents=True)
        checkpoint.write_bytes(b"existing checkpoint")
        before = self.snapshot(self.install)
        executable = self.binary / "DarkRecomp.exe"
        executable.write_bytes(b"next generation")
        self.write_packaging_fixture_manifest()
        companion = self.binary / "avcodec-darkxma-62.dll"
        contents = companion.read_bytes()
        companion.write_bytes(b"companion from a different generation")
        for check in (False, True):
            with self.subTest(check=check):
                with self.assertRaisesRegex(setup_linux.SetupError, r"SHA256 mismatch: .*avcodec"):
                    self.setup(check=check)
                self.assertEqual(self.snapshot(self.install), before)
        companion.write_bytes(contents)
        self.setup()
        installed = self.install / "game/build_native/Release/DarkRecomp.exe"
        self.assertEqual(installed.read_bytes(), b"next generation")
        self.assertEqual(checkpoint.read_bytes(), b"existing checkpoint")

    def test_nested_game_case_collisions_are_rejected_before_copying(self):
        for first_directory, second_directory in ((False, False), (False, True), (True, True)):
            with self.subTest(first_directory=first_directory, second_directory=second_directory):
                with tempfile.TemporaryDirectory(dir=self.game / "Content") as directory:
                    paths = (Path(directory) / "Asset", Path(directory) / "aSSET")
                    for path, is_directory in zip(paths, (first_directory, second_directory)):
                        if is_directory:
                            path.mkdir()
                        else:
                            path.write_bytes(b"fixture")
                    with self.assertRaisesRegex(setup_linux.SetupError, "Ambiguous Windows filename casing"):
                        self.setup()
                    self.assertFalse(self.install.exists())

    def test_case_only_game_update_preserves_spelling_and_accepts_new_files(self):
        source = self.game / "Content/Level"
        source.mkdir()
        (source / "Segment.bin").write_bytes(b"identical fixture")
        (source / "Empty").mkdir()
        self.setup()
        installed = self.install / "game/Darkness/Content/Level"
        (installed / "Unmanaged.bin").write_bytes(b"existing extra data")
        (installed / "unmanaged.bin").write_bytes(b"another existing extra")
        before = self.snapshot(installed)
        (source / "Segment.bin").rename(source / "SEGMENT.BIN")
        (source / "Empty").rename(source / "EMPTY")
        source = source.rename(source.with_name("LEVEL"))
        result = self.setup()
        self.assertEqual(self.snapshot(installed), before)
        self.assertFalse(installed.with_name("LEVEL").exists())
        self.assertIn("game/Darkness/Content/Level/Segment.bin", result["files"])
        self.assertNotIn("game/Darkness/Content/LEVEL/SEGMENT.BIN", result["files"])
        (source / "Added.bin").write_bytes(b"new fixture")
        self.setup()
        self.assertEqual((installed / "Added.bin").read_bytes(), b"new fixture")
        self.assertTrue((installed / "Empty").is_dir())
        self.setup(check=True)

    def test_case_only_game_update_cannot_replace_existing_bytes(self):
        self.setup()
        before = self.snapshot(self.install)
        source = self.game / "Content/data.bin"
        source = source.rename(source.with_name("DATA.BIN"))
        source.write_bytes(b"different fixture")
        with self.assertRaisesRegex(setup_linux.SetupError, "Original game bytes differ"):
            self.setup()
        self.assertEqual(self.snapshot(self.install), before)

    def test_case_ambiguous_installed_game_file_preserves_both_copies(self):
        self.setup()
        directory = self.install / "game/Darkness/Content"
        (directory / "DATA.BIN").write_bytes(b"existing ambiguous bytes")
        before = self.snapshot(self.install)
        with self.assertRaisesRegex(setup_linux.SetupError, "Ambiguous Windows filename casing"):
            self.setup()
        self.assertEqual(self.snapshot(self.install), before)

    def test_tagged_sha_only_manifest_uses_the_packaged_crt_spelling(self):
        # Tagged v0.1.8 and v0.1.10 include a sha256 table and preserve
        # filenames from the redist directory. Neither has an XEX allowlist.
        crt = self.binary / "msvcp140.dll"
        crt = crt.rename(crt.with_name("MSVCP140.DLL"))
        notice = self.source / "ThirdParty/README.txt"
        notice.parent.mkdir()
        notice.write_bytes(b"synthetic packaged notice")
        manifest = self.write_packaging_fixture_manifest(revision=False)
        manifest.update(version="v0.1.8", source="https://example.invalid/tree/fixture")
        manifest["sha256"]["ThirdParty/README.txt"] = hashlib.sha256(notice.read_bytes()).hexdigest()
        self.assertIn("build_native/Release/MSVCP140.DLL", manifest["sha256"])
        (self.source / "RELEASE.json").write_text(json.dumps(manifest), encoding="utf-8")

        self.setup()
        result = self.setup(check=True)
        self.assertIn("game/build_native/Release/MSVCP140.DLL", result["files"])
        self.assertEqual((self.install / "game/ThirdParty/README.txt").read_bytes(), notice.read_bytes())

        before = self.snapshot(self.install)
        crt.write_bytes(b"wrong redistributable bytes")
        with self.assertRaisesRegex(setup_linux.SetupError, r"SHA256 mismatch: .*MSVCP140\.DLL"):
            self.setup()
        self.assertEqual(self.snapshot(self.install), before)


    def block_game_content(self, after=0):
        scandir = os.scandir
        blocked = self.game / "Content"
        visits = 0

        def deny_content(path):
            nonlocal visits
            if Path(path) == blocked:
                visits += 1
                if visits > after:
                    raise PermissionError(13, "Permission denied", os.fspath(path))
            return scandir(path)

        return patch.object(setup_linux.os, "scandir", side_effect=deny_content)

    def test_local_archives_install_without_modifying_source_or_game(self):
        before_source = self.snapshot(self.source)
        before_game = self.snapshot(self.game)
        result = self.setup()
        self.assertIsInstance(result, dict)
        self.assertEqual(self.snapshot(self.source), before_source)
        self.assertEqual(self.snapshot(self.game), before_game)
        runners = list(self.install.rglob("umu-run"))
        self.assertEqual(len(runners), 1)
        self.assertEqual(runners[0].read_text(), FAKE_UMU)
        self.assertEqual(runners[0].stat().st_mode & 0o111, 0o111)
        self.assertTrue(any(path.is_file() for path in self.install.rglob("DarkRecompPreview.exe")))
        binaries = next(path.parent for path in self.install.rglob("DarkRecompPreview.exe"))
        menu_sources = "CubeWnd.pc.xcr.source.sha256"
        self.assertEqual((binaries / menu_sources).read_bytes(), (self.binary / menu_sources).read_bytes())

    def test_missing_release_file_fails_before_installation(self):
        (self.binary / "avcodec-darkxma-62.dll").unlink()
        with self.assertRaisesRegex((RuntimeError, ValueError), "avcodec-darkxma-62.dll"):
            self.setup()
        self.assertFalse(self.install.exists())

    def test_release_resources_are_managed_and_unrelated_tools_are_excluded(self):
        resources = {name: ("release " + name).encode() for name in setup_linux.OPTIONAL_RELEASE_FILES}
        resources.update({"ThirdParty/README.txt": b"third-party notices",
                          "ThirdParty/audio/COPYING.LGPLv2.1": b"audio license",
                          "ThirdParty/audio/source.tar.gz": b"source archive"})
        for name, contents in resources.items():
            path = self.source / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(contents)
        (self.source / "tools/private-build-tool.py").write_bytes(b"do not install")
        (self.source / "private-development-notes.txt").write_bytes(b"do not install")
        before_source = self.snapshot(self.source)
        installed = self.setup()
        for name, contents in resources.items():
            self.assertEqual((self.install / "game" / name).read_bytes(), contents)
            self.assertEqual(installed["files"]["game/" + name], hashlib.sha256(contents).hexdigest())
        self.assertFalse((self.install / "game/tools/private-build-tool.py").exists())
        self.assertFalse((self.install / "game/private-development-notes.txt").exists())
        self.assertEqual(self.snapshot(self.source), before_source)
        before_install = self.snapshot(self.install)
        self.assertEqual(self.setup(umu_archive=None, proton_archive=None), installed)
        self.assertEqual(self.snapshot(self.install), before_install)

    def test_release_resource_updates_preserve_modified_and_unmanaged_files(self):
        source = self.source / "README.md"
        source.write_bytes(b"original instructions")
        self.setup()
        destination = self.install / "game/README.md"
        source.write_bytes(b"updated instructions")
        self.setup(umu_archive=None, proton_archive=None)
        self.assertEqual(destination.read_bytes(), b"updated instructions")
        destination.write_bytes(b"personal changes")
        source.write_bytes(b"newer instructions")
        before = self.snapshot(self.install)
        with self.assertRaisesRegex(setup_linux.SetupError, "modified|preserving"):
            self.setup(umu_archive=None, proton_archive=None)
        self.assertEqual(self.snapshot(self.install), before)

        source.write_bytes(b"personal changes")
        (self.source / "COPYING").write_bytes(b"release license")
        (self.install / "game/COPYING").write_bytes(b"unmanaged license")
        before = self.snapshot(self.install)
        with self.assertRaisesRegex(setup_linux.SetupError, "unmanaged|preserving"):
            self.setup(umu_archive=None, proton_archive=None)
        self.assertEqual(self.snapshot(self.install), before)

    def test_linked_release_resources_are_rejected_before_installation(self):
        outside = self.root / "outside release"
        outside.mkdir()
        (outside / "license.txt").write_bytes(b"outside license")
        third_party = self.source / "ThirdParty"
        for path, target in ((self.source / "COPYING", outside / "license.txt"),
                             (self.source / "tools/add_steam_shortcut.py", outside / "license.txt"),
                             (third_party, outside),
                             (third_party / "audio", outside),
                             (third_party / "license.txt", outside / "license.txt")):
            with self.subTest(path=path):
                path.parent.mkdir(parents=True, exist_ok=True)
                path.symlink_to(target, target_is_directory=target.is_dir())
                try:
                    with self.assertRaisesRegex(setup_linux.SetupError, "links"):
                        self.setup()
                    self.assertFalse(self.install.exists())
                finally:
                    path.unlink()
        tools = self.source / "tools"
        original_tools = self.source / "original tools"
        tools.rename(original_tools)
        tools.symlink_to(outside, target_is_directory=True)
        try:
            with self.assertRaisesRegex(setup_linux.SetupError, "links"):
                self.setup()
            self.assertFalse(self.install.exists())
        finally:
            tools.unlink()
            original_tools.rename(tools)

    def test_unreadable_release_resources_are_rejected_before_installation(self):
        third_party = self.source / "ThirdParty/audio"
        third_party.mkdir(parents=True)
        (third_party / "COPYING").write_bytes(b"audio license")
        scandir = os.scandir

        def deny_audio(path):
            if Path(path) == third_party:
                raise PermissionError(13, "Permission denied", os.fspath(path))
            return scandir(path)

        with patch.object(setup_linux.os, "scandir", side_effect=deny_audio):
            with self.assertRaisesRegex(setup_linux.SetupError, "Cannot read release resources"):
                self.setup()
        self.assertFalse(self.install.exists())

    def test_missing_game_root_fails_before_installation(self):
        for name in ("default.xex", "Content", "System"):
            with self.subTest(name=name):
                unavailable = self.game / name
                renamed = self.game / (name + ".hidden")
                unavailable.rename(renamed)
                try:
                    with self.assertRaises((RuntimeError, ValueError)):
                        self.setup()
                    self.assertFalse(self.install.exists())
                finally:
                    renamed.rename(unavailable)

    def test_unreadable_game_subdirectory_fails_before_installation(self):
        with self.block_game_content():
            with self.assertRaisesRegex(setup_linux.SetupError, "Content"):
                self.setup()
        self.assertFalse(self.install.exists())

    def test_unreadable_game_subdirectory_fails_read_only_check(self):
        self.setup()
        before = self.snapshot(self.install)
        with self.block_game_content():
            with self.assertRaisesRegex(setup_linux.SetupError, "Content"):
                self.setup(check=True, umu_archive=None, proton_archive=None)
        self.assertEqual(self.snapshot(self.install), before)

    def test_unreadable_game_subdirectory_during_directory_walk_fails(self):
        with self.block_game_content(after=1):
            with self.assertRaisesRegex(setup_linux.SetupError, "Content"):
                self.setup()
        self.assertFalse(self.install.exists())

    def test_missing_crt_is_rejected(self):
        (self.binary / "msvcp140.dll").unlink()
        with self.assertRaisesRegex((RuntimeError, ValueError), "msvcp140.dll"):
            self.setup()
        self.assertFalse(self.install.exists())

    def test_mixed_case_crt_files_are_accepted(self):
        for name in package_release.CRT_REQUIRED:
            (self.binary / name).unlink()
        self.setup(crt_dir=self.crt)
        binaries = next(path.parent for path in self.install.rglob("DarkRecompPreview.exe"))
        names = {path.name.casefold(): path for path in binaries.iterdir()}
        for name in package_release.CRT_REQUIRED:
            self.assertEqual(names[name].read_bytes(), ("CRT " + name).encode())

    def test_offline_missing_archives_cannot_install(self):
        with self.assertRaises((RuntimeError, ValueError, FileNotFoundError)):
            self.setup(umu_archive=None, proton_archive=None)
        self.assertFalse(any(self.install.rglob("umu-run")))

    def test_archive_hash_mismatch_cannot_publish_a_tool(self):
        self.umu_archive.write_bytes(self.umu_archive.read_bytes() + b"corrupt download")
        with self.assertRaisesRegex((RuntimeError, ValueError), "(?i)(hash|sha256|checksum)"):
            self.setup()
        self.assertFalse(any(self.install.rglob("umu-run")))

    def test_archive_missing_required_tool_file_is_rejected(self):
        incomplete = setup_linux.ToolSpec(self.umu.name, self.umu.version, self.umu.url,
                                          self.umu.sha256, self.umu.root,
                                          ("umu-run", "missing.py"))
        with patch.object(setup_linux, "UMU", incomplete):
            with self.assertRaisesRegex((RuntimeError, ValueError), "missing.py"):
                self.setup()
        self.assertFalse((self.install / self.umu.root).exists())

    def test_rerun_is_idempotent_and_preserves_prefix_saves_and_settings(self):
        first = self.setup()
        personal = {
            "ge-prefix/user.reg": b"existing Wine registry",
            "game/saves/private-save": b"existing save",
            "game/DarkRecomp.settings.ini": b"existing settings",
            "game/Darkness/Content/extra-asset": b"existing extra content",
        }
        for relative, contents in personal.items():
            path = self.install / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(contents)
        before = self.snapshot(self.install)
        second = self.setup(umu_archive=None, proton_archive=None)
        self.assertEqual(second, first)
        self.assertEqual(self.snapshot(self.install), before)

    def test_check_is_read_only_without_archives(self):
        installed = self.setup()
        before = self.snapshot(self.root)
        checked = self.setup(check=True, umu_archive=None, proton_archive=None)
        self.assertEqual(checked, installed)
        self.assertEqual(self.snapshot(self.root), before)

    def test_check_of_missing_install_does_not_create_files(self):
        before = self.snapshot(self.root)
        with self.assertRaises((RuntimeError, ValueError)):
            self.setup(check=True, umu_archive=None, proton_archive=None)
        self.assertEqual(self.snapshot(self.root), before)

    def test_setup_preserves_unknown_update_marker_and_target(self):
        self.setup()
        marker = self.install / ".darkrecomp-update"
        marker.write_text("not the installer's marker")
        before = self.snapshot(self.root)
        with self.assertRaisesRegex(setup_linux.SetupError, "marker"):
            self.setup()
        self.assertEqual(self.snapshot(self.root), before)
        marker.unlink()
        target = self.root / "other file"
        target.write_bytes(setup_linux.UPDATE_MESSAGE)
        marker.symlink_to(target)
        before = self.snapshot(self.root)
        with self.assertRaisesRegex(setup_linux.SetupError, "symlink"):
            self.setup()
        self.assertEqual(self.snapshot(self.root), before)

    def test_managed_build_can_update_while_local_edits_are_preserved(self):
        self.setup()
        original = self.binary / "DarkRecompPreview.exe"
        destination = self.install / "game/build_native/Release/DarkRecompPreview.exe"
        original.write_bytes(b"new build")
        self.setup(umu_archive=None, proton_archive=None)
        self.assertEqual(destination.read_bytes(), b"new build")
        destination.write_bytes(b"local edit")
        original.write_bytes(b"another build")
        before = self.snapshot(self.install)
        with self.assertRaisesRegex((RuntimeError, ValueError), "(?i)(modified|preserv)"):
            self.setup(umu_archive=None, proton_archive=None)
        self.assertEqual(self.snapshot(self.install), before)

    def test_existing_original_game_bytes_are_never_replaced(self):
        self.setup()
        original = self.game / "Content/data.bin"
        original.write_bytes(b"different private content")
        before = self.snapshot(self.install)
        with self.assertRaisesRegex((RuntimeError, ValueError), "(?i)(game|asset)"):
            self.setup(umu_archive=None, proton_archive=None)
        self.assertEqual(self.snapshot(self.install), before)

    def test_empty_original_game_directories_are_preserved(self):
        (self.game / "System/data.bin").unlink()
        (self.game / "Content/empty content").mkdir()
        self.setup()
        self.assertTrue((self.install / "game/Darkness/System").is_dir())
        self.assertTrue((self.install / "game/Darkness/Content/empty content").is_dir())

    def test_check_rejects_a_missing_installed_game_root_without_repairing_it(self):
        (self.game / "System/data.bin").unlink()
        self.setup()
        system = self.install / "game/Darkness/System"
        system.rename(self.install / "game/Darkness/hidden System")
        before = self.snapshot(self.install)
        with self.assertRaises((RuntimeError, ValueError)):
            self.setup(check=True, umu_archive=None, proton_archive=None)
        self.assertEqual(self.snapshot(self.install), before)

    def test_matching_existing_tool_trees_are_adopted_without_changing_them(self):
        self.seed_existing_tools()
        cache = self.install / self.proton.root / "__pycache__/existing.pyc"
        cache.parent.mkdir()
        cache.write_bytes(b"existing Python cache")
        before = {spec.name: self.snapshot(self.install / spec.root) for spec in (self.umu, self.proton)}
        result = self.setup()
        for spec in (self.umu, self.proton):
            self.assertEqual(result["tools"][spec.name]["archive_sha256"], spec.sha256)
            self.assertEqual(self.snapshot(self.install / spec.root), before[spec.name])
        self.assertEqual(cache.read_bytes(), b"existing Python cache")

    def test_missing_managed_runner_and_launch_script_repair_from_local_inputs(self):
        self.setup()
        runner = self.install / self.umu.root / "umu-run"
        launch = self.install / "game/Launch.sh"
        original_runner = runner.read_bytes()
        original_launch = launch.read_bytes()
        prefix = self.install / "ge-prefix/private witness"
        prefix.write_bytes(b"prefix")
        save = self.install / "game/saves/00000001_DEFAULT/Checkpoint"
        save.parent.mkdir(parents=True)
        save.write_bytes(b"checkpoint")
        sidecar = runner.with_name("user-owned extra")
        sidecar.write_bytes(b"custom sidecar")
        runner.unlink()
        launch.unlink()
        before = self.snapshot(self.install)

        with self.assertRaisesRegex(setup_linux.SetupError, "differs from the source"):
            self.setup(check=True, umu_archive=None, proton_archive=None)
        release_launch = self.source / "Launch.sh"
        release_launch.write_bytes(b"unverified replacement")
        with self.assertRaisesRegex(setup_linux.SetupError, "recorded source or a checksum-verified release"):
            self.setup(proton_archive=None)
        release_launch.write_bytes(original_launch)
        with self.assertRaisesRegex(setup_linux.SetupError, "runner repair requires its pinned archive"):
            self.setup(umu_archive=None, proton_archive=None, skip_download=False)
        bad = self.root / "unverified UMU archive"
        bad.write_bytes(b"unverified")
        with self.assertRaisesRegex(setup_linux.SetupError, "SHA256"):
            self.setup(umu_archive=bad, proton_archive=None)
        self.assertEqual(self.snapshot(self.install), before)

        self.setup(proton_archive=None)
        self.assertEqual(runner.read_bytes(), original_runner)
        self.assertTrue(os.access(runner, os.X_OK))
        self.assertEqual(launch.read_bytes(), original_launch)
        self.assertTrue(os.access(launch, os.X_OK))
        self.assertEqual(save.read_bytes(), b"checkpoint")
        self.assertEqual(prefix.read_bytes(), b"prefix")
        self.assertEqual(sidecar.read_bytes(), b"custom sidecar")
        self.assertEqual(os.readlink(runner.with_name("umu_run.py")), "umu-run")
        self.setup(check=True, umu_archive=None, proton_archive=None)

    def test_runner_repair_refuses_modified_archive_members_and_keeps_custom_launcher(self):
        self.setup()
        runner = self.install / self.umu.root / "umu-run"
        runner.unlink()
        alias = runner.with_name("umu_run.py")
        alias.unlink()
        alias.symlink_to("custom missing target")
        before = self.snapshot(self.install)
        with self.assertRaisesRegex(setup_linux.SetupError, "link differs"):
            self.setup(proton_archive=None)
        self.assertEqual(self.snapshot(self.install), before)

        alias.unlink()
        alias.symlink_to("umu-run")
        launcher = self.install / "play-linux.sh"
        launcher.write_bytes(b"#!/bin/sh\n# user's selected runner\n")
        before = self.snapshot(self.install)
        with self.assertRaisesRegex(setup_linux.SetupError, "launcher was modified or is unmanaged"):
            self.setup(proton_archive=None)
        self.assertEqual(self.snapshot(self.install), before)


    def test_setup_preserves_custom_launcher_even_with_healthy_tools(self):
        self.setup()
        launcher = self.install / "play-linux.sh"
        launcher.write_bytes(b"#!/bin/sh\n# custom local launch settings\n")
        before = self.snapshot(self.install)
        with self.assertRaisesRegex(setup_linux.SetupError, "launcher was modified or is unmanaged"):
            self.setup(umu_archive=None, proton_archive=None)
        self.assertEqual(self.snapshot(self.install), before)

    def test_setup_refuses_a_nonregular_generated_launcher_without_changes(self):
        self.setup()
        launcher = self.install / "play-linux.sh"
        launcher.unlink()
        launcher.mkdir()
        before = self.snapshot(self.install)
        for check in (True, False):
            with self.subTest(check=check):
                with self.assertRaisesRegex(setup_linux.SetupError, "launcher is not an ordinary file"):
                    self.setup(check=check)
                self.assertEqual(self.snapshot(self.install), before)

    def test_modified_existing_tool_tree_is_preserved_and_refused(self):
        self.seed_existing_tools()
        runner = self.install / self.umu.root / "umu-run"
        contents = runner.read_bytes()
        runner.write_bytes(b"!" + contents[1:])
        before = self.snapshot(self.install)
        with self.assertRaisesRegex((RuntimeError, ValueError), "(?i)(differ|modified|preserv)"):
            self.setup()
        self.assertEqual(self.snapshot(self.install), before)

    def test_install_root_and_ancestor_aliases_are_rejected_before_resolving(self):
        outside = self.root / "alias target"
        outside.mkdir(mode=0o700)
        (outside / "existing data").write_bytes(b"preserve alias target")
        alias = self.root / "install alias"
        alias.symlink_to(outside, target_is_directory=True)
        for candidate in (alias, alias / "new install"):
            with self.subTest(candidate=candidate):
                before = self.snapshot(self.root)
                with self.assertRaisesRegex((RuntimeError, ValueError), "(?i)(link|alias)"):
                    self.setup(install=candidate)
                self.assertEqual(self.snapshot(self.root), before)

    def test_existing_install_root_is_private_before_copy_and_check(self):
        self.install.mkdir(mode=0o755)
        self.install.chmod(0o755)
        self.setup()
        self.assertEqual(self.install.stat().st_mode & 0o777, 0o700)
        self.assertTrue((self.install / "game/Darkness/Content/data.bin").is_file())

        self.install.chmod(0o755)
        before = self.snapshot(self.install)
        with self.assertRaisesRegex(setup_linux.SetupError, "private"):
            self.setup(check=True, umu_archive=None, proton_archive=None)
        self.assertEqual(self.install.stat().st_mode & 0o777, 0o755)
        self.assertEqual(self.snapshot(self.install), before)

        self.setup(umu_archive=None, proton_archive=None)
        self.assertEqual(self.install.stat().st_mode & 0o777, 0o700)

    def test_private_runtime_permissions_are_checked_without_repair_then_repaired_on_setup(self):
        self.setup(wsl=True)
        sentinels = {}
        for name in ("wsl-pv", "evidence"):
            directory = self.install / name
            sentinel = directory / "existing data"
            sentinel.write_bytes(("preserve " + name).encode())
            sentinels[sentinel] = sentinel.read_bytes()
            directory.chmod(0o755)
        before = self.snapshot(self.install)
        with self.assertRaisesRegex((RuntimeError, ValueError), "(?i)(private|permission)"):
            self.setup(wsl=True, check=True, umu_archive=None, proton_archive=None)
        self.assertEqual(self.snapshot(self.install), before)
        self.setup(wsl=True, umu_archive=None, proton_archive=None)
        for name in ("wsl-pv", "evidence"):
            self.assertEqual((self.install / name).stat().st_mode & 0o777, 0o700)
        for sentinel, contents in sentinels.items():
            self.assertEqual(sentinel.read_bytes(), contents)

    def test_read_only_check_does_not_repair_launcher_or_hook_permissions(self):
        self.setup(wsl=True)
        for relative in ("play-linux.sh", "game/Launch.sh", "wsl_graphics.py"):
            with self.subTest(relative=relative):
                path = self.install / relative
                path.chmod(0o644)
                before = self.snapshot(self.install)
                with self.assertRaisesRegex((RuntimeError, ValueError), "(?i)(executable|permission)"):
                    self.setup(wsl=True, check=True, umu_archive=None, proton_archive=None)
                self.assertEqual(self.snapshot(self.install), before)
                self.assertEqual(path.stat().st_mode & 0o777, 0o644)
                self.setup(wsl=True, umu_archive=None, proton_archive=None)
                self.assertEqual(path.stat().st_mode & 0o777, 0o755)

    def test_writable_runtime_or_evidence_directory_is_refused_without_changing_it(self):
        self.setup(wsl=True)
        for name in ("wsl-pv", "evidence"):
            with self.subTest(name=name):
                directory = self.install / name
                directory.chmod(0o777)
                before = self.snapshot(self.install)
                with self.assertRaisesRegex((RuntimeError, ValueError), "(?i)(writable|belong)"):
                    self.setup(wsl=True, umu_archive=None, proton_archive=None)
                self.assertEqual(self.snapshot(self.install), before)
                directory.chmod(0o700)


@unittest.skipUnless(os.name == "posix" and shutil.which("bash"), "Linux/Bash launcher")
class InstalledLauncherTests(SetupFixture):
    def launch(self, *arguments, **environment):
        capture = self.root / "captured command.json"
        capture.unlink(missing_ok=True)
        env = os.environ.copy()
        for name in ("WINEPREFIX", "GAMEID", "PROTONPATH", "PRESSURE_VESSEL_BWRAP",
                     "RECOMPLAUNCHER_DATA", "UMU_FOLDERS_PATH", "DARKRECOMP_RUNTIME_DATA",
                     "DARKRECOMP_RUNTIME_CACHE",
                     "DARKRECOMP_REAL_BWRAP", "DARKRECOMP_RUNTIME_PARENT", "DARKRECOMP_SETUP_LOG_DIR",
                     "PRESSURE_VESSEL_VARIABLE_DIR", "PRESSURE_VESSEL_GC_RUNTIMES",
                     "GALLIUM_DRIVER", "LD_LIBRARY_PATH", "PROTON_USE_WINED3D", "XDG_DATA_HOME"):
            env.pop(name, None)
        env.update(HOME=str(self.root / "fake home"), SETUP_TEST_CAPTURE=str(capture))
        env.update(environment)
        result = subprocess.run([shutil.which("bash"), str(self.install / "play-linux.sh"), *arguments],
                                cwd=self.root, env=env, capture_output=True, text=True, timeout=15)
        recorded = json.loads(capture.read_text()) if capture.exists() else None
        return result, recorded

    def test_native_wrapper_preserves_arguments_and_uses_pinned_tools(self):
        self.setup(wsl=False)
        arguments = ["--label", 'spaces & "quotes" $()', "", "line\nbreak", "--fps", "61"]
        result, captured = self.launch(*arguments)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(captured["cwd"], str(self.install / "game"))
        self.assertEqual(captured["argv"], [
            str(self.install / "game/build_native/Release/DarkRecomp.exe"), *arguments])
        self.assertEqual(captured["environment"]["WINEPREFIX"], str(self.install / "ge-prefix"))
        self.assertEqual(captured["environment"]["UMU_FOLDERS_PATH"], str(self.install / "linux-data"))
        self.assertEqual(captured["environment"]["PROTONPATH"], str(self.install / self.proton.root))
        self.assertEqual(captured["environment"]["GAMEID"], "umu-default")
        self.assertNotIn("PRESSURE_VESSEL_BWRAP", captured["environment"])

    def test_missing_pinned_runner_cannot_fall_back_to_path(self):
        self.setup()
        runner = self.install / self.umu.root / "umu-run"
        fakebin = self.root / "user runner directory"
        fakebin.mkdir()
        capture = self.root / "custom UMU invoked"
        custom = fakebin / "umu-run"
        custom.write_text('#!/bin/sh\n: > "$RUNTIME49_CAPTURE"\n', encoding="utf-8")
        custom.chmod(0o755)
        environment = dict(PATH=str(fakebin) + os.pathsep + os.environ["PATH"],
                           RUNTIME49_CAPTURE=str(capture))
        runner.unlink()
        for arguments in ((), ("check",)):
            with self.subTest(arguments=arguments):
                result, recorded = self.launch(*arguments, **environment)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("Pinned UMU runner unavailable", result.stderr)
                self.assertIsNone(recorded)
                self.assertFalse(capture.exists())

        # An explicitly installed custom runner is still honored in place.
        runner.symlink_to(custom)
        result, recorded = self.launch(**environment)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(capture.exists())
        capture.unlink()
        runner.unlink()

        # Legacy installations without a managed UMU record keep their
        # explicitly configured PATH runner.
        manifest_path = self.install / setup_linux.MANIFEST
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        manifest.pop("tools")
        manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
        result, recorded = self.launch("check", **environment)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(capture.exists())
        result, recorded = self.launch(**environment)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(capture.exists())

    def test_missing_release_launcher_refuses_play_and_check(self):
        self.setup()
        launch = self.install / "game/Launch.sh"
        launch.unlink()
        for arguments in ((), ("check",)):
            with self.subTest(arguments=arguments):
                result, recorded = self.launch(*arguments)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("Rerun setup to restore game/Launch.sh", result.stderr)
                self.assertIsNone(recorded)


    def test_installed_guard_precedes_a_legacy_payload_under_reduced_path(self):
        if not any(os.access(path, os.X_OK) for path in ("/usr/bin/python3", "/bin/python3")):
            self.skipTest("the reduced PATH fixture requires a system Python")
        # Older packaged Launch.sh files rely on PATH for UMU and know
        # nothing about the installation receipt.
        (self.source / "Launch.sh").write_text(
            '#!/bin/sh\n'
            'case "$1" in help) exit 0 ;; esac\n'
            ': > "$LEGACY_LAUNCH_CAPTURE"\n'
            'case "$1" in check) exit 0 ;; esac\n'
            'exec umu-run "$@"\n',
            encoding="utf-8",
        )
        self.setup()
        runner = self.install / self.umu.root / "umu-run"
        runner.unlink()
        path_dir = self.root / "restricted command path"
        path_dir.mkdir()
        for name in ("bash", "dirname"):
            (path_dir / name).symlink_to(shutil.which(name))
        release_call = self.root / "legacy release called"
        umu_call = self.root / "external UMU called"
        external = path_dir / "umu-run"
        external.write_text('#!/bin/sh\n: > "$LEGACY_UMU_CAPTURE"\n', encoding="utf-8")
        external.chmod(0o755)
        env = {"PATH": str(path_dir), "LEGACY_LAUNCH_CAPTURE": str(release_call),
               "LEGACY_UMU_CAPTURE": str(umu_call)}

        self.assertEqual(self.launch("help", **env)[0].returncode, 0)
        for args in ((), ("check",)):
            result, _ = self.launch(*args, **env)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("Pinned UMU runner unavailable", result.stderr)
            self.assertFalse(release_call.exists())
            self.assertFalse(umu_call.exists())

        manifest_path = self.install / setup_linux.MANIFEST
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        manifest.pop("tools")
        legacy = json.dumps(manifest)
        mixed = '{"tools":{"umu":{}},"tools":{},' + legacy[1:]
        manifest_path.write_text(mixed, encoding="utf-8")
        result, _ = self.launch(**env)
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(release_call.exists())
        self.assertFalse(umu_call.exists())

        manifest_path.write_text(legacy, encoding="utf-8")
        # An unusable local entry must not shadow the external runner.
        runner.touch()
        runner.chmod(0o755)
        self.assertEqual(self.launch("check", **env)[0].returncode, 0)
        self.assertTrue(release_call.exists())
        self.assertFalse(umu_call.exists())
        self.assertEqual(self.launch(**env)[0].returncode, 0)
        self.assertTrue(umu_call.exists())

    def test_installed_shortcut_refuses_linked_game_or_tool_directory(self):
        self.setup()
        for name in ("game", self.umu.root):
            with self.subTest(name=name):
                original = self.install / name
                relocated = original.rename(self.root / f"relocated {name}")
                original.symlink_to(relocated, target_is_directory=True)
                try:
                    for args in ((), ("check",)):
                        result, captured = self.launch(*args)
                        self.assertNotEqual(result.returncode, 0)
                        self.assertIsNone(captured)
                finally:
                    original.unlink()
                    relocated.rename(original)

    def test_interrupted_update_holds_play_until_reinstalled(self):
        self.setup()
        old_manifest = (self.install / setup_linux.MANIFEST).read_bytes()
        save = self.install / "game/saves/00000001_DEFAULT/Checkpoint"
        save.parent.mkdir(parents=True)
        save.write_bytes(b"private progress")
        first, second = "DarkRecomp.exe", "DarkRecompPreview.exe"
        destination = self.install / "game/build_native/Release"
        for name in (first, second):
            (self.binary / name).write_bytes(b"updated " + name.encode())
        original_replace = Path.replace

        def interrupt_after_first(temporary, path):
            result = original_replace(temporary, path)
            if path == destination / first:
                raise InterruptedError("injected interruption")
            return result

        with patch.object(Path, "replace", interrupt_after_first):
            with self.assertRaisesRegex(InterruptedError, "injected interruption"):
                self.setup()
        self.assertEqual((self.install / setup_linux.MANIFEST).read_bytes(), old_manifest)
        self.assertEqual((destination / first).read_bytes(), (self.binary / first).read_bytes())
        self.assertNotEqual((destination / second).read_bytes(), (self.binary / second).read_bytes())
        before = self.snapshot(self.install)
        result, capture = self.launch()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("incomplete", result.stderr)
        self.assertIsNone(capture)
        with self.assertRaisesRegex(setup_linux.SetupError, "incomplete"):
            self.setup(check=True)
        self.assertEqual(self.snapshot(self.install), before)
        self.setup()
        self.setup(check=True)
        self.assertFalse((self.install / ".darkrecomp-update").exists())
        self.assertEqual((destination / second).read_bytes(), (self.binary / second).read_bytes())
        self.assertEqual(save.read_bytes(), b"private progress")
        self.assertEqual(self.launch()[0].returncode, 0)

    @unittest.skipUnless(shutil.which("flock"), "util-linux flock unavailable")
    def test_setup_and_play_respect_install_lock(self):
        import fcntl
        self.setup()
        fd = os.open(self.install, os.O_RDONLY | os.O_DIRECTORY)
        try:
            fcntl.flock(fd, fcntl.LOCK_EX)
            result, capture = self.launch()
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("setup is running", result.stderr)
            self.assertIsNone(capture)
            with self.assertRaisesRegex(setup_linux.SetupError, "busy"):
                self.setup(check=True)
            fcntl.flock(fd, fcntl.LOCK_SH)
            with self.assertRaisesRegex(setup_linux.SetupError, "busy"):
                self.setup()
            self.setup(check=True)
            self.assertEqual(self.launch()[0].returncode, 0)
        finally:
            os.close(fd)

    def test_installed_play_can_reopen_a_first_external_game_profile(self):
        self.setup()
        result, capture = self.launch('--game-dir', str(self.game))
        self.assertEqual(result.returncode, 0, result.stderr)
        args = ['--user-data-dir', r'C:\DarkRecompData']
        self.assertEqual(capture['argv'][1:3], args)
        prefix = self.install / 'ge-prefix/drive_c/DarkRecompData'
        (prefix / 'saves/00000001_DEFAULT').mkdir(parents=True)
        result, capture = self.launch()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(capture['argv'][1:], args)
        result, capture = self.launch('--user-data-dir', r'C:\different')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(capture['argv'][1:], ['--user-data-dir', r'C:\different'])
        # When both profiles exist, preserve the installed copy's original default.
        (self.install / 'game/DarkRecomp.settings.ini').write_text('existing')
        result, capture = self.launch()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(capture['argv'][1:], [])

    def test_remembered_prefix_uses_the_mapped_c_drive(self):
        self.setup()
        installed = self.install / 'game'
        (installed / 'DarkRecomp.settings.ini').write_text('bundled profile')
        prefix = self.install / 'ge-prefix'
        inactive = prefix / 'drive_c/DarkRecompData'
        inactive.mkdir(parents=True)
        mapped = self.root / 'mapped c drive'
        profile = mapped / 'DarkRecompData'
        profile.mkdir(parents=True)
        (prefix / 'dosdevices').mkdir()
        (prefix / 'dosdevices/c:').symlink_to(mapped, target_is_directory=True)

        selection = profile / 'DarkRecomp.dump-path'
        selection.write_text('Z:' + str(self.game), encoding='utf-8')
        with self.subTest(selection='mapped drive'):
            result, capture = self.launch()
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(capture['argv'][1:], ['--user-data-dir', r'C:\DarkRecompData'])

        local_selection = installed / 'build_native/Release/DarkRecomp.dump-path'
        local_selection.write_text('../../Darkness', encoding='utf-8')
        with self.subTest(selection='valid local and prefix choices'):
            result, capture = self.launch()
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(capture['argv'][1:], [])
        local_selection.write_text('../../missing', encoding='utf-8')
        with self.subTest(selection='stale local with valid prefix'):
            result, capture = self.launch()
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(capture['argv'][1:], ['--user-data-dir', r'C:\DarkRecompData'])
        local_selection.unlink()

        selection.rename(inactive / selection.name)
        with self.subTest(selection='inactive drive_c'):
            result, capture = self.launch()
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(capture['argv'][1:], [])

        mapping = prefix / 'dosdevices/c:'
        mapping.unlink()
        mapping.symlink_to(mapped / 'missing drive', target_is_directory=True)
        with self.subTest(selection='dangling C mapping'):
            result, capture = self.launch()
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(capture['argv'][1:], [])

        mapping.unlink()
        mapping.symlink_to('../drive_c', target_is_directory=True)
        with self.subTest(selection='standard C mapping'):
            result, capture = self.launch()
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(capture['argv'][1:], ['--user-data-dir', r'C:\DarkRecompData'])

    def test_invalid_automatic_prefix_selection_preserves_installed_profile(self):
        self.setup()
        installed = self.install / 'game'
        settings = installed / 'DarkRecomp.settings.ini'
        settings.write_text('bundled settings')
        profile = self.install / 'ge-prefix/drive_c/DarkRecompData'
        checkpoint = profile / 'saves/00000001_DEFAULT/Checkpoint'
        checkpoint.parent.mkdir(parents=True)
        checkpoint.write_bytes(b'prefix checkpoint')
        selection = profile / 'DarkRecomp.dump-path'
        valid = ('Z:' + str(self.game)).encode()
        for label, content in (
            ('empty saved line', b'\n'),
            ('embedded NUL', valid + b'\0ignored'),
            ('oversized selection', valid + b'\n' + b'x' * 131072),
            ('drive-relative selection', b'Z:private game dump'),
            ('missing dump', ('Z:' + str(self.root / 'missing game')).encode()),
        ):
            with self.subTest(selection=label):
                selection.write_bytes(content)
                result, capture = self.launch()
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(capture['argv'][1:], [])

        selection.unlink()
        external_marker = self.root / 'other selection'
        external_marker.write_bytes(valid)
        selection.symlink_to(external_marker)
        with self.subTest(selection='linked marker'):
            result, capture = self.launch()
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(capture['argv'][1:], [])

        selection.unlink()
        relocated = profile.with_name('linked profile target')
        profile.rename(relocated)
        profile.symlink_to(relocated, target_is_directory=True)
        (relocated / selection.name).write_bytes(valid)
        with self.subTest(selection='linked profile root'):
            result, capture = self.launch()
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(capture['argv'][1:], [])

        profile.unlink()
        relocated.rename(profile)
        selection.write_bytes(b'Z:missing')
        settings.unlink()
        result, capture = self.launch()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(capture['argv'][1:], ['--user-data-dir', r'C:\DarkRecompData'])
        self.assertEqual(checkpoint.read_bytes(), b'prefix checkpoint')

    def test_external_game_reuses_an_existing_installed_profile(self):
        self.setup()
        result, capture = self.launch()
        self.assertEqual((result.returncode, capture['argv'][1:]), (0, []))
        installed = self.install / 'game'
        save = installed / 'saves/00000001_DEFAULT/Checkpoint'
        save.parent.mkdir(parents=True)
        save.write_bytes(b'earlier play')
        prefix = self.install / 'ge-prefix'
        profile = prefix / 'drive_c/DarkRecompData'
        for option in ('--game-dir', '--rom', '--game'):
            with self.subTest(option=option):
                selected = self.game / 'default.xex' if option == '--rom' else self.game
                result, capture = self.launch(option, str(selected))
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(capture['argv'][1:], [
                    '--installed-profile', option, 'Z:' + str(selected).replace('/', '\\')])
        self.assertFalse(profile.exists())
        profile.mkdir(parents=True)
        (prefix / 'dosdevices').mkdir()
        (prefix / 'dosdevices/c:').symlink_to('../drive_c', target_is_directory=True)
        result, capture = self.launch('--game-dir', str(self.game))
        self.assertEqual(capture['argv'][1], '--installed-profile')
        self.assertEqual(save.read_bytes(), b'earlier play')
        self.assertEqual(list(profile.iterdir()), [])

    def test_explicit_replay_keeps_the_portable_profile_from_the_native_picker(self):
        self.setup()
        installed = self.install / 'game'
        installed_save = installed / 'saves/00000001_DEFAULT/Checkpoint'
        installed_save.parent.mkdir(parents=True)
        installed_save.write_bytes(b'earlier bundled play')

        result, capture = self.launch('--setup')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(capture['argv'][1:], ['--setup'])

        # Model the selection and checkpoint produced by the native picker.
        selection = installed / 'build_native/Release/DarkRecomp.dump-path'
        selection.write_text(os.path.relpath(self.game, selection.parent), encoding='utf-8')
        save = installed / 'user-data/saves/00000001_DEFAULT/Checkpoint'
        save.parent.mkdir(parents=True)
        save.write_bytes(b'picker checkpoint')
        result, capture = self.launch()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(capture['argv'][1:], [])

        for option in ('--game-dir', '--rom', '--game'):
            with self.subTest(option=option):
                selected = self.game if option == '--game-dir' else self.game / 'default.xex'
                result, capture = self.launch(option, str(selected))
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(capture['argv'][1:], [
                    option, 'Z:' + str(selected).replace('/', '\\')])

        # Drive-absolute and relative Windows spellings can name the same dump.
        devices = self.install / 'ge-prefix/dosdevices'
        devices.mkdir()
        (devices / 'd:').symlink_to(self.game.parent, target_is_directory=True)
        persisted = os.path.relpath(self.game, selection.parent).replace('/', '\\')
        for value in (persisted + '\r\n', 'd:\\' + self.game.name):
            with self.subTest(spelling=value):
                selection.write_bytes(value.encode('utf-8'))
                result, capture = self.launch('--game-dir', str(self.game))
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(capture['argv'][1], '--game-dir')
        # The same path suffix under a different drive can name a different dump.
        other_mount = self.root / 'other mount'
        other = other_mount / self.game.name
        shutil.copytree(self.game, other)
        (devices / 'e:').symlink_to(other_mount, target_is_directory=True)
        result, capture = self.launch('--game-dir', 'E:/' + self.game.name)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(capture['argv'][1:], [
            '--installed-profile', '--game-dir', 'E:/' + self.game.name])

        managed = self.root / 'managed profile'
        result, capture = self.launch('--game-dir', str(self.game), RECOMPLAUNCHER_DATA=str(managed))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(capture['argv'][1:3], [
            '--user-data-dir', 'Z:' + str(managed).replace('/', '\\')])
        result, capture = self.launch('--game-dir', str(self.game), '--user-data-dir', r'C:\mine',
                                      RECOMPLAUNCHER_DATA=str(managed))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(capture['argv'][1], '--game-dir')
        self.assertEqual(capture['argv'][-2:], ['--user-data-dir', r'C:\mine'])

        prefix = self.install / 'ge-prefix/drive_c/DarkRecompData'
        prefix.mkdir(parents=True)
        (prefix / 'DarkRecomp.settings.ini').write_text('existing prefix')
        result, capture = self.launch('--game-dir', str(self.game))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(capture['argv'][1:3], ['--user-data-dir', r'C:\DarkRecompData'])
        self.assertEqual(save.read_bytes(), b'picker checkpoint')
        self.assertEqual(installed_save.read_bytes(), b'earlier bundled play')

    def test_local_remembered_selection_keeps_precedence_over_the_prefix(self):
        self.setup()
        installed = self.install / 'game'
        local = installed / 'build_native/Release/DarkRecomp.dump-path'
        local_game = self.root / 'Média local'
        shutil.copytree(self.game, local_game)
        alias = self.root / 'Sélection locale'
        alias.symlink_to(local_game, target_is_directory=True)
        prefix = self.install / 'ge-prefix/drive_c/DarkRecompData'
        prefix.mkdir(parents=True)
        remembered_prefix = prefix / 'DarkRecomp.dump-path'
        remembered_prefix.write_text('Z:' + str(self.game), encoding='utf-8')
        (installed / 'DarkRecomp.settings.ini').write_text('installed profile')
        (installed / 'Darkness/default.xex').unlink()

        relative_alias = os.path.relpath(alias, local.parent).encode()
        for payload in (relative_alias + b'\r\n\0unused',
                        ('Z:' + str(local_game.with_name('Média LOCAL'))).encode()):
            with self.subTest(payload=payload):
                local.write_bytes(payload)
                result, capture = self.launch()
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(capture['argv'][1:], [])
                remembered_prefix.unlink()
                result, capture = self.launch('check')
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIsNone(capture)
                remembered_prefix.write_text('Z:' + str(self.game), encoding='utf-8')

    def test_native_lexical_selection_does_not_confuse_two_dumps(self):
        self.setup()
        installed = self.install / 'game'
        (installed / 'DarkRecomp.settings.ini').write_text('bundled profile')
        portable = installed / 'user-data/DarkRecomp.settings.ini'
        portable.parent.mkdir()
        portable.write_text('portable profile')
        local = installed / 'build_native/Release/DarkRecomp.dump-path'
        d_mount = self.root / 'Média D'
        e_mount = self.root / 'Média E'
        d_game = d_mount / 'Même jeu'
        e_game = e_mount / d_game.name
        shutil.copytree(self.game, d_game)
        shutil.copytree(self.game, e_game)
        target = d_mount / 'Sous dossier'
        target.mkdir()
        (e_mount / 'lien').symlink_to(target, target_is_directory=True)
        (e_mount / 'Choix lié').symlink_to(d_game, target_is_directory=True)
        devices = self.install / 'ge-prefix/dosdevices'
        devices.mkdir(parents=True)
        for letter, mount in (('d', d_mount), ('e', e_mount)):
            (devices / f'{letter}:').symlink_to(mount, target_is_directory=True)
        local.write_text('D:/' + d_game.name, encoding='utf-8')

        for path, expected in (('E:/lien/../' + d_game.name, ['--installed-profile']),
                               ('E:/Choix lié', [])):
            with self.subTest(path=path):
                result, capture = self.launch('--game-dir', path)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(capture['argv'][1:], expected + ['--game-dir', path])
        result, capture = self.launch('check', '--game-dir', 'E:/Choix lié')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIsNone(capture)
        shutil.copytree(self.game, d_mount / 'Uniquement sur D')
        result, capture = self.launch('check', '--game-dir', 'E:/lien/../Uniquement sur D')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('Missing game file or folder', result.stderr)
        self.assertIsNone(capture)

    def test_remembered_portable_profile_with_an_empty_mapped_c_drive(self):
        self.setup()
        installed = self.install / 'game'
        portable = installed / 'user-data/DarkRecomp.settings.ini'
        portable.parent.mkdir()
        portable.write_bytes(b'portable profile')
        local = installed / 'build_native/Release/DarkRecomp.dump-path'
        local.write_text('Z:' + str(self.game), encoding='utf-8')
        devices = self.install / 'ge-prefix/dosdevices'
        devices.mkdir(parents=True)
        mapped = self.root / 'Profil C redirigé'
        active = mapped / 'DarkRecompData'
        active.mkdir(parents=True)
        (devices / 'c:').symlink_to(mapped, target_is_directory=True)
        # An inactive drive_c profile must not affect active mapped C:.
        inactive = devices.parent / 'drive_c/DarkRecompData'
        inactive.mkdir(parents=True)
        (inactive / 'DarkRecomp.settings.ini').write_bytes(b'inactive profile')
        command = ['--game-dir', 'Z:' + str(self.game).replace('/', '\\')]
        result, capture = self.launch('--game-dir', str(self.game))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(capture['argv'][1:], command)
        occupied = active.rename(mapped / 'darkrecompdata')
        (occupied / 'DarkRecomp.settings.ini').write_bytes(b'active profile')
        result, capture = self.launch('--game-dir', str(self.game))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(capture['argv'][1:], ['--user-data-dir', r'C:\DarkRecompData'] + command)
        self.assertEqual(portable.read_bytes(), b'portable profile')

    def test_fresh_install_refuses_a_read_only_settings_only_source(self):
        if os.geteuid() == 0:
            self.skipTest('requires an unprivileged runner for mode 0555')
        self.setup()
        parent = self.root / 'Média en lecture seule'
        dump = parent / 'Jeu externe'
        shutil.copytree(self.game, dump)
        settings = parent / 'DarkRecomp.settings.ini'
        settings.write_bytes(b'keep legacy settings')
        selected = dump / 'default.xex'
        parent.chmod(0o555)
        try:
            if os.access(parent, os.W_OK):
                self.skipTest('fixture filesystem does not enforce mode 0555')
            for mode in ((), ('check',)):
                with self.subTest(mode=mode):
                    result, capture = self.launch(*mode, '--rom', str(selected))
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn('legacy settings in a read-only directory', result.stderr)
                    self.assertIsNone(capture)
            result, capture = self.launch('--rom', str(selected), '--user-data-dir', r'C:\mine')
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(capture['argv'][-2:], ['--user-data-dir', r'C:\mine'])
            managed = self.root / 'Profil géré'
            result, capture = self.launch('--rom', str(selected), RECOMPLAUNCHER_DATA=str(managed))
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(capture['argv'][1:3], ['--user-data-dir', 'Z:' + str(managed).replace('/', '\\')])
            portable = self.install / 'game/user-data/DarkRecomp.settings.ini'
            portable.parent.mkdir()
            portable.write_bytes(b'portable settings')
            result, capture = self.launch('--rom', str(selected))
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(capture['argv'][1:], ['--rom', 'Z:' + str(selected).replace('/', '\\')])
            self.assertEqual(portable.read_bytes(), b'portable settings')
            portable.unlink()
            portable.parent.rmdir()
        finally:
            parent.chmod(0o700)
        checkpoint = parent / 'saves/00000001_DEFAULT/Checkpoint'
        checkpoint.parent.mkdir(parents=True)
        checkpoint.write_bytes(b'legacy checkpoint')
        parent.chmod(0o555)
        try:
            result, capture = self.launch('--rom', str(selected))
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(capture['argv'][1:], ['--rom', 'Z:' + str(selected).replace('/', '\\')])
        finally:
            parent.chmod(0o700)
        self.assertEqual(settings.read_bytes(), b'keep legacy settings')
        self.assertEqual(checkpoint.read_bytes(), b'legacy checkpoint')


    def test_existing_profile_choices_precede_the_installed_fallback(self):
        self.setup()
        installed = self.install / 'game'
        (installed / 'DarkRecomp.settings.ini').write_text('keep installed')
        prefix = self.install / 'ge-prefix'
        private = prefix / 'drive_c/DarkRecompData'
        external = ['--game-dir', str(self.game)]
        fallback = ['--user-data-dir', r'C:\DarkRecompData']
        def selected(*args, **env):
            result, capture = self.launch(*external, *args, **env)
            self.assertEqual(result.returncode, 0, result.stderr)
            return capture['argv'][1:]
        self.assertEqual(selected('--user-data-dir', r'C:\mine')[-2:], ['--user-data-dir', r'C:\mine'])
        managed = self.root / 'my data'
        self.assertEqual(selected(RECOMPLAUNCHER_DATA=str(managed))[:2],
                         ['--user-data-dir', 'Z:' + str(managed).replace('/', '\\')])
        self.assertEqual(selected(WINEPREFIX=str(self.root / 'custom prefix'))[:2], fallback)
        self.assertEqual(selected('--setup')[:2], fallback)
        self.assertEqual(selected('--prepare')[:2], fallback)
        prefix.mkdir(exist_ok=True)
        (prefix / 'drive_c').write_text('not a drive')
        self.assertEqual(selected()[:2], fallback)
        (prefix / 'drive_c').unlink()
        private.mkdir(parents=True)
        for marker in ('DarkRecomp.dump-path', '.hidden', 'DarkRecomp.settings.ini'):
            with self.subTest(marker=marker):
                item = private / marker
                item.write_text('keep prefix')
                self.assertEqual(selected()[:2], fallback)
                self.assertEqual(item.read_text(), 'keep prefix')
                item.unlink()
        (prefix / 'dosdevices').mkdir()
        (prefix / 'dosdevices/c:').symlink_to(self.root / 'different drive')
        self.assertEqual(selected()[:2], fallback)
        (prefix / 'dosdevices/c:').unlink()
        (self.game.parent / 'DarkRecomp.settings.ini').write_text('legacy')
        self.assertEqual(selected(), ['--game-dir', 'Z:' + str(self.game).replace('/', '\\')])
        self.assertEqual((installed / 'DarkRecomp.settings.ini').read_text(), 'keep installed')

    def test_installed_shortcut_reuses_the_managed_parent_after_a_move(self):
        managed = self.root / 'my data & saves'
        managed.mkdir(mode=0o700)
        self.install = managed / 'linux-install'
        with patch.dict(os.environ, RECOMPLAUNCHER_DATA=str(managed)):
            self.assertEqual(self.setup()['managed_profile'], '..')
        self.setup(check=True)
        target = self.root / 'portable copy'
        managed.rename(target)
        self.install = target / 'linux-install'
        result, captured = self.launch()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(captured['argv'][1:], ['--user-data-dir', 'Z:' + str(target).replace('/', '\\')])
        result, captured = self.launch('--build-dir', 'my profile')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(captured['argv'][1:], [
            '--build-dir', 'Z:' + str(self.root / 'my profile').replace('/', '\\')])

    def test_external_managed_profile_is_quoted_and_overridable(self):
        managed = self.root / "player's $(false) & saves"
        managed.mkdir(mode=0o700)
        with patch.dict(os.environ, RECOMPLAUNCHER_DATA=str(managed)):
            self.setup()
        self.setup(check=True)
        result, captured = self.launch()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(captured['argv'][1:], ['--user-data-dir', 'Z:' + str(managed).replace('/', '\\')])
        other = self.root / 'next profile'
        result, captured = self.launch(RECOMPLAUNCHER_DATA=str(other))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(captured['argv'][1:], ['--user-data-dir', 'Z:' + str(other).replace('/', '\\')])

    def test_runtime_directory_links_are_checked_on_each_play(self):
        self.setup()
        other = self.root / "other runtime"
        other.mkdir()
        for name in ("ge-prefix", "linux-data", "linux-cache", "linux-data/umu"):
            with self.subTest(name=name):
                linked = self.install / name
                linked.parent.mkdir(parents=True, exist_ok=True)
                if linked.is_dir():
                    linked.rmdir()
                linked.symlink_to(other, target_is_directory=True)
                result, captured = self.launch()
                self.assertNotEqual(result.returncode, 0)
                self.assertIsNone(captured)
                self.assertEqual(list(other.iterdir()), [])
                linked.unlink()
        # Normal Wine prefixes have their own drive links inside dosdevices.
        drives = self.install / "ge-prefix/dosdevices"
        drives.mkdir(parents=True)
        (drives / "z:").symlink_to(other, target_is_directory=True)
        result, captured = self.launch()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIsNotNone(captured)

    def test_mute_respects_user_overrides_and_propagates_runner_exit_status(self):
        self.setup(wsl=False)
        custom_prefix = str(self.root / "custom prefix")
        custom_tool = str(self.root / "custom Proton")
        result, captured = self.launch("mute", "--fps", "30", WINEPREFIX=custom_prefix,
                                      GAMEID="umu-custom", PROTONPATH=custom_tool, SETUP_TEST_EXIT="37")
        self.assertEqual(result.returncode, 37, result.stdout + result.stderr)
        self.assertEqual(captured["argv"][1:], ["--mute", "--fps", "30"])
        self.assertEqual(captured["environment"]["WINEPREFIX"], custom_prefix)
        self.assertEqual(captured["environment"]["PROTONPATH"], custom_tool)
        self.assertEqual(captured["environment"]["GAMEID"], "umu-custom")

    def test_wsl_wrapper_sets_hook_and_defaults_before_user_overrides(self):
        self.setup(wsl=True)
        result, captured = self.launch("play", "--width", "800", "--height", "600", "--fps", "45")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(captured["argv"][1:], ["--width", "640", "--height", "360", "--fps", "30",
                                               "--width", "800", "--height", "600", "--fps", "45"])
        env = captured["environment"]
        self.assertEqual(env["PRESSURE_VESSEL_BWRAP"], str(self.install / "wsl_graphics.py"))
        self.assertEqual(env["DARKRECOMP_RUNTIME_PARENT"], str(self.install / "wsl-pv"))
        self.assertEqual(env["PRESSURE_VESSEL_VARIABLE_DIR"], str(self.install / "wsl-pv"))
        self.assertEqual(env["PRESSURE_VESSEL_GC_RUNTIMES"], "0")
        self.assertEqual(env["GALLIUM_DRIVER"], "d3d12")
        self.assertEqual(env["PROTON_USE_WINED3D"], "1")
        self.assertTrue(env["LD_LIBRARY_PATH"].startswith("/usr/lib/wsl/lib:"))
        self.assertTrue(env["DARKRECOMP_REAL_BWRAP"].endswith("/umu/steamrt4/pressure-vessel/libexec/steam-runtime-tools-0/srt-bwrap"))

    def test_wrapper_help_and_check_do_not_run_umu_or_change_install(self):
        for wsl in (False, True):
            with self.subTest(wsl=wsl):
                self.setup(wsl=wsl)
                for argument in ("check", "help"):
                    with self.subTest(argument=argument):
                        before = self.snapshot(self.install)
                        result, captured = self.launch(argument)
                        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                        self.assertIsNone(captured)
                        self.assertEqual(self.snapshot(self.install), before)


MEDIA_EXECUTION_DESCRIPTION = (
    "XEX header: title ID 11223344, media ID A1B2C3D4, version 10000002, base version 10000001"
)


def media_execution_header(size=64):
    import struct

    header = bytearray(size)
    header[:4] = b"XEX2"
    position = size - 24
    struct.pack_into(">I", header, 8, size)
    struct.pack_into(">I", header, 20, 1)
    struct.pack_into(">II", header, 24, 0x40006, position)
    struct.pack_into(">IIII", header, position, 0xA1B2C3D4, 0x10000002, 0x10000001, 0x11223344)
    return header


@unittest.skipUnless(sys.platform == "linux", "Linux revision preflight")
class MediaRevisionPreflightTests(SetupFixture):
    def reject_revision(self, header):
        (self.game / "default.xex").write_bytes(header)
        supported = "a" * 64
        (self.source / "RELEASE.json").write_text(
            json.dumps({"game_xex_sha256": [supported]}), encoding="utf-8")
        with (
            patch.object(setup_linux, "get_archive", side_effect=AssertionError("Unexpected fetch")) as fetch,
            patch.object(setup_linux, "sync_install", side_effect=AssertionError("Unexpected install")) as commit,
            self.assertRaisesRegex(setup_linux.SetupError, "does not support") as rejected,
        ):
            self.setup(umu_archive=None, proton_archive=None, skip_download=False)
        fetch.assert_not_called()
        commit.assert_not_called()
        self.assertFalse(self.install.exists())
        diagnostic = str(rejected.exception)
        self.assertIn(hashlib.sha256(header).hexdigest(), diagnostic)
        self.assertIn(supported, diagnostic)
        return diagnostic

    def test_unsupported_hash_reports_execution_header_before_fetch_or_install(self):
        diagnostic = self.reject_revision(media_execution_header())
        self.assertIn(MEDIA_EXECUTION_DESCRIPTION, diagnostic)

    def test_malformed_execution_headers_do_not_report_identifiers(self):
        header = media_execution_header()
        overlap = bytearray(header)
        overlap[28:32] = (28).to_bytes(4, "big")
        duplicate = bytearray(header)
        duplicate[20:24] = (2).to_bytes(4, "big")
        duplicate[32:40] = duplicate[24:32]
        for label, raw in (("truncated", header[:-1]), ("overlap", overlap), ("duplicate", duplicate)):
            with self.subTest(header=label):
                self.assertNotIn("XEX header:", self.reject_revision(raw))


class MediaRevisionHeaderBoundaryTests(unittest.TestCase):
    def test_unchanged_header_at_inclusive_one_mib_reports_all_identifiers(self):
        header = media_execution_header(1024 * 1024)
        payload = header + b"synthetic bytes after the declared header"
        with tempfile.TemporaryDirectory(prefix="media revision header ") as temp:
            xex = Path(temp) / "default.xex"
            xex.write_bytes(payload)
            with self.assertRaisesRegex(setup_linux.SetupError, "does not support") as rejected:
                setup_linux.check_game_revision({"game_xex_sha256": ["a" * 64]}, xex)
            self.assertEqual(xex.read_bytes(), payload)
        self.assertIn(hashlib.sha256(payload).hexdigest(), str(rejected.exception))
        self.assertIn(MEDIA_EXECUTION_DESCRIPTION, str(rejected.exception))


if __name__ == "__main__":
    unittest.main()
