"""Exercise release contents and Windows/Linux launcher setup checks."""
import hashlib
import importlib.util
import json
import io
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import tarfile
import unittest
import zipfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
spec = importlib.util.spec_from_file_location('package_release', ROOT / 'tools/package_release.py')
release = importlib.util.module_from_spec(spec)
spec.loader.exec_module(release)
codec_spec = importlib.util.spec_from_file_location('build_xma_codec', ROOT / 'tools/build_xma_codec.py')
codec = importlib.util.module_from_spec(codec_spec)
codec_spec.loader.exec_module(codec)
steam_spec = importlib.util.spec_from_file_location('add_steam_shortcut', ROOT / 'tools/add_steam_shortcut.py')
steam = importlib.util.module_from_spec(steam_spec)
steam_spec.loader.exec_module(steam)


class RecompLauncherTests(unittest.TestCase):
    def setUp(self):
        self.profile = json.loads((ROOT / 'recomplauncher.json').read_text(encoding='utf-8'))

    def test_start_uses_packaged_game_and_private_profile(self):
        p = self.profile
        self.assertEqual((p['format'], p['repo']), (1, 'portingpete/The-Darkness-Recomp'))
        self.assertEqual(len(p['inputs']), 1)
        game, = p['inputs']
        self.assertEqual(game['id'], 'game')
        self.assertEqual(game['formats'], [{'type': 'folder'}])
        self.assertEqual(game['check'], {'file': 'default.xex', 'ids': ['545407EE']})
        exe = 'build_native/Release/DarkRecomp.exe'
        self.assertIn('DarkRecomp.exe', release.BINARIES)
        self.assertEqual(p['start']['program'], [exe, f'usr/share/darkrecomp/release/{exe}'])
        # RecompLauncher translates {input:game} and RECOMPLAUNCHER_DATA for
        # Proton, but a literal {data} argument can remain a POSIX path and
        # override the correct Windows environment value.
        self.assertEqual(p['start']['args'], ['--game-dir', '{input:game}'])
        self.assertEqual(p['saves'], ['{data}/saves', '{data}/DarkRecomp.settings.ini'])
        self.assertEqual(p['config'][0]['file'][0]['path'], p['saves'][1])
        self.assertEqual(p['config'][0]['format'], 'ini')
        self.assertEqual(p['prepare']['program'], p['start']['program'])
        self.assertEqual(p['prepare']['args'], ['--prepare', *p['start']['args']])
        self.assertFalse(any(name.startswith('recompdata/') for name in release.DOCUMENTS))

    def test_setup_receipt_is_independent_of_achievement_files(self):
        step = self.profile['prepare']
        title, = self.profile['inputs'][0]['check']['ids']
        self.assertEqual(step['done'], ['{data}/.' + str(int(title, 16)) + '.1'])
        self.assertFalse(step.get('keeps_copy'))
        self.assertIn('{input:game}', self.profile['start']['args'])

    def test_launcher_controls_match_windows_keys_and_defaults(self):
        native = (ROOT / 'app/windows/display_settings.cpp').read_text(encoding='utf-8')
        settings = self.profile['settings']
        self.assertEqual(len({s['id'] for s in settings}), len(settings))
        defaults = {}
        flags = {}
        for field in settings:
            options = field['choices']
            if field.get('in') == 'args':
                flags[field['id']] = [choice['args'] for choice in options]
                continue
            self.assertIn(field['defaults'], [choice['set'] for choice in options])
            for choice in options:
                self.assertEqual(choice['set'].keys(), field['defaults'].keys())
            for location, value in field['defaults'].items():
                section, key = location.split('/')
                self.assertEqual(section, 'Display')
                self.assertIn(f'L"{key}"', native)
                self.assertNotIn(key, defaults)
                defaults[key] = int(value)
        self.assertEqual(defaults, dict(Fullscreen=1, FrameRateLimit=60, RenderHeight=720,
                                         VerticalSync=0, DrawDistance=1500, Bloom=1, ShowFps=0,
                                         ReduceLightFlicker=0, SubtitleScalePercent=100))
        # Include the in-game menu heights and preserve the launcher-only presets.
        resolution, = (field for field in settings if field['id'] == 'resolution')
        heights = (360, 432, 480, 540, 600, 720, 900, 1080, 1440, 2160)
        self.assertEqual([(c['label'], c['set']['Display/RenderHeight']) for c in resolution['choices']],
                         [(f'{height}p', str(height)) for height in heights])
        self.assertEqual(flags['model_detail'], [[], ['--model-lod-distance', '2'],
                                                 ['--model-lod-distance', '4']])
        self.assertIn(['--gpu', 'high-performance'], flags['gpu'])
        self.assertIn(['--gpu', 'system'], flags['gpu'])
        self.assertEqual(flags['frame_queue'], [['--frame-queue', 'buffered'], ['--frame-queue', 'paced']])
        self.assertEqual(flags['cpu_wait'], [['--app-poll', 'yield'], ['--app-poll', 'notify']])
        self.assertEqual(flags['shader_workers'], [['--shader-workers', str(n)] for n in (3, 2, 1, 0)])
        # Every selection overrides an inherited single-backend DARK_CONTROLLER.
        self.assertEqual(flags['controller'], [['--controller', mode]
                                               for mode in ('auto', 'xinput', 'dualsense')])
        self.assertEqual(flags['mouse_smoothing'], [['--mouse-smoothing', 'off'], ['--mouse-smoothing', 'on']])
        self.assertEqual(flags['combat_assists'], [[], ['--invincible'], ['--infinite-ammo'],
                                                   ['--invincible', '--infinite-ammo']])
        self.assertEqual(flags['texture_storage'], [['--texture-storage', 'rgba'],
                                                    ['--texture-storage', 'original-bc']])


class ReleaseTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix='dark release & test! ')
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        (self.root / 'config').mkdir()
        shutil.copyfile(ROOT / 'config/game_revisions.toml', self.root / 'config/game_revisions.toml')
        self.crt = self.root / 'crt'
        self.crt.mkdir()
        for name in release.CRT_REQUIRED:
            (self.crt / name).write_bytes(b'runtime')
        self.bin = self.root / 'build_native/Release'
        self.bin.mkdir(parents=True)
        for name in release.BINARIES:
            (self.bin / name).write_bytes(b'build output')
        for name in (*release.DOCUMENTS, *release.DIAGNOSTIC_LAUNCHERS):
            (self.root / name).parent.mkdir(parents=True, exist_ok=True)
            (self.root / name).write_bytes((ROOT / name).read_bytes())
        deps = self.root / 'build_native/deps'
        audio = deps / 'ffmpeg-darkxma'
        audio.mkdir(parents=True)
        for name in ('COPYING.LGPLv2.1', 'COPYING.winpthreads', 'LICENSE.md', 'PROVENANCE.json'):
            (audio / name).write_bytes(b'notice')
        for name in ('ffmpeg-darkxma-upstream.tar.gz', 'ffmpeg-darkxma.patch'):
            (deps / name).write_bytes(b'codec source')
        (self.root / 'tools').mkdir()
        (self.root / 'tools/build_xma_codec.py').write_bytes(b'build script')
        (self.root / 'tools/update_release.ps1').write_bytes((ROOT / 'tools/update_release.ps1').read_bytes())
        (self.root / 'tools/update_commits.ps1').write_bytes((ROOT / 'tools/update_commits.ps1').read_bytes())
        (self.root / 'tools/add_steam_shortcut.py').write_bytes((ROOT / 'tools/add_steam_shortcut.py').read_bytes())
        (self.root / 'tools/analyze_frame_drops.py').write_bytes((ROOT / 'tools/analyze_frame_drops.py').read_bytes())
        for name in release.LINUX_SETUP_TOOLS:
            (self.root / 'tools' / name).write_bytes((ROOT / 'tools' / name).read_bytes())
        (self.root / 'third_party/smaa').mkdir(parents=True)
        (self.root / 'third_party/smaa/LICENSE.txt').write_bytes(
            (ROOT / 'third_party/smaa/LICENSE.txt').read_bytes())
        for component in ('dualsense', 'xdf'):
            path = Path('runtime') / component / 'THIRD_PARTY_NOTICES.md'
            (self.root / path).parent.mkdir(parents=True, exist_ok=True)
            (self.root / path).write_bytes((ROOT / path).read_bytes())

    def menu_inputs(self):
        self.menu = b'private menu' * 32
        self.cache = b'private startup data' * 32
        strings = b"gui\\cubewnd.xcr\0"
        archive = b'\x01\x01\0\0' + len(strings).to_bytes(4, 'little') + strings + self.cache
        for relative, data in [('Gui/CubeWnd.xcr', self.menu), ('Xdf/GameContext_Create.XDF', archive)]:
            source = self.root / 'Darkness/Content' / relative
            source.parent.mkdir(parents=True)
            source.write_bytes(data)
        self.metadata = (hashlib.sha256(self.menu).hexdigest() + '\n' +
                         hashlib.sha256(archive).hexdigest() + '\n').encode('ascii')
        (self.bin / 'CubeWnd.pc.xcr.source.sha256').write_bytes(self.metadata)
        (self.bin / 'GameContext_Create.pc.xdf').write_bytes(archive)
        for name in ('CubeWnd.pc.xcr', 'CubeWnd.pc.ru.xcr'):
            (self.bin / name).write_bytes(self.menu + name.encode('ascii'))

    def game_files(self):
        game = self.root / 'Darkness'
        game.mkdir(exist_ok=True)
        for name in ('default.xex',):
            (game / name).write_bytes(b'private game data')
        for name in ('Content', 'System'):
            (game / name).mkdir(exist_ok=True)

    def launch(self, argument='check'):
        # cmd.exe consumes a shell command, not CRT-escaped argv quoting.
        return subprocess.run(f'cmd /d /c Launch.cmd {argument}', cwd=self.root,
                              input='\n', capture_output=True, text=True, timeout=15,
                              creationflags=subprocess.CREATE_NO_WINDOW)

    def test_empty_xdf_notice_stops_packaging_before_archive_creation(self):
        self.menu_inputs()
        (self.root / 'runtime/xdf/THIRD_PARTY_NOTICES.md').write_bytes(b' ')
        with self.assertRaisesRegex(RuntimeError, 'Empty third-party notice for xdf'):
            release.package(self.root, self.crt, self.root / 'out', 'v0.1.1', 'abc123')
        self.assertFalse(list((self.root / 'out').glob('*.zip')))

    def test_packaging_rejects_stale_menu_inputs(self):
        self.menu_inputs()
        (self.root / 'Darkness/Content/Gui/CubeWnd.xcr').write_bytes(b'different menu')
        with self.assertRaisesRegex(RuntimeError, 'menu source'):
            release.package(self.root, self.crt, self.root / 'out', 'v0.1.1', 'abc123')
        self.assertFalse(list((self.root / 'out').glob('*.zip')))

    def test_commit_updater_imports_packager_from_checkout_root(self):
        self.menu_inputs()
        # The updater starts a fresh interpreter without tests/ or tools/ on sys.path.
        command = ('from pathlib import Path; import sys; from tools.package_release import package; '
                   'root = Path(sys.argv[1]); '
                   'print(package(root, root / "crt", root / "out", "v0.1.11", "abc123"))')
        result = subprocess.run([sys.executable, '-E', '-s', '-B', '-c', command, str(self.root)],
                                cwd=ROOT, capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(Path(result.stdout.strip()).is_file())

    def test_release_uses_patches_for_both_menus_and_startup_cache(self):
        self.menu_inputs()
        path = release.package(self.root, self.crt, self.root / 'out', 'v0.1.1', 'abc123')
        with zipfile.ZipFile(path) as bundle:
            prefix = 'build_native/Release/'
            for name in ('CubeWnd.pc.xcr', 'CubeWnd.pc.ru.xcr', 'GameContext_Create.pc.xdf'):
                patch = bundle.read(prefix + name)
                self.assertNotIn(self.menu, patch)
                self.assertNotIn(self.cache, patch)
                self.assertTrue(patch.startswith(b'DRMENU01'))
                self.assertNotEqual(patch, (self.bin / name).read_bytes())
            self.assertEqual(bundle.read(prefix + 'CubeWnd.pc.xcr.source.sha256'),
                             b'DRMENU01\n' + self.metadata)

    def test_package_excludes_game_saves_logs_and_unlisted_binaries(self):
        self.menu_inputs()
        self.game_files()
        (self.root / 'saves').mkdir()
        (self.root / 'saves/private-save').write_bytes(b'private')
        (self.root / 'DarkRecomp.settings.ini').write_bytes(b'private')
        (self.bin / 'private.log').write_bytes(b'private')
        (self.bin / 'Unrelated.dll').write_bytes(b'excluded')
        path = release.package(self.root, self.crt, self.root / 'out', 'v0.1.1', 'abc123')
        with zipfile.ZipFile(path) as bundle:
            names = bundle.namelist()
            self.assertEqual([n for n in names if n.startswith('Darkness/')], ['Darkness/PUT_GAME_FILES_HERE.txt'])
            self.assertFalse(any('private' in n or n.endswith('.ini') or n.startswith('saves/') for n in names))
            self.assertNotIn('build_native/Release/Unrelated.dll', names)
            self.assertIn('build_native/Release/vcruntime140_1.dll', names)
            self.assertIn('build_native/Release/DarkRecompSettings.exe', names)
            self.assertIn('build_native/Release/CubeWnd.pc.ru.xcr', names)
            for name in ('assets/localization/README.md', 'assets/localization/native_menu_ru.json'):
                self.assertEqual(bundle.read(name), (ROOT / name).read_bytes())
            self.assertEqual(bundle.read('LaunchWithSettings.cmd'), (ROOT / 'LaunchWithSettings.cmd').read_bytes())
            self.assertEqual(bundle.read('LaunchWithUpdates.cmd'), (ROOT / 'LaunchWithUpdates.cmd').read_bytes())
            for name in ('LaunchFrameDrops.cmd', 'tools/analyze_frame_drops.py'):
                self.assertEqual(bundle.read(name), (ROOT / name).read_bytes())
            self.assertEqual(bundle.read('tools/update_release.ps1'), (ROOT / 'tools/update_release.ps1').read_bytes())
            self.assertEqual(bundle.read('tools/update_commits.ps1'), (ROOT / 'tools/update_commits.ps1').read_bytes())
            for name in release.DIAGNOSTIC_LAUNCHERS:
                self.assertNotIn(name, names)
            self.assertIn('Launch.sh', names)
            self.assertIn('SetupLinux.cmd', names)
            self.assertIn('PlayLinux.cmd', names)
            self.assertIn('STEAM_DECK.md', names)
            for name in release.LINUX_SETUP_TOOLS:
                self.assertEqual(bundle.read(f'tools/{name}'), (ROOT / 'tools' / name).read_bytes())
            shell = bundle.getinfo('Launch.sh')
            self.assertEqual(shell.create_system, 3)
            self.assertEqual(shell.external_attr >> 16, 0o100755)
            self.assertNotIn(b'\r\n', bundle.read('Launch.sh'))
            self.assertEqual(bundle.read('tools/add_steam_shortcut.py'), (ROOT / 'tools/add_steam_shortcut.py').read_bytes())
            self.assertIn('START_HERE.txt', names)
            self.assertEqual(bundle.read('recomplauncher.json'), (ROOT / 'recomplauncher.json').read_bytes())
            self.assertNotIn('recompdata/', names)
            manifest = json.loads(bundle.read('RELEASE.json'))
            notices = bundle.read('ThirdParty/README.txt')
            self.assertIn((ROOT / 'third_party/smaa/LICENSE.txt').read_bytes(), notices)
            for component in ('dualsense', 'xdf'):
                notice = ROOT / 'runtime' / component / 'THIRD_PARTY_NOTICES.md'
                self.assertIn(notice.read_bytes(), notices)
            self.assertIn(b'miniz_oxide 0.9.1', notices)
            self.assertIn(b'adler2 2.0.1', notices)
            self.assertEqual(manifest['commit'], 'abc123')
            from game_revisions import load_catalog
            _, approved = load_catalog(ROOT / 'config/game_revisions.toml')
            self.assertEqual(manifest['game_xex_sha256'], [item['xex_sha256'] for item in approved])
            for name, expected in manifest['sha256'].items():
                self.assertEqual(hashlib.sha256(bundle.read(name)).hexdigest(), expected)
        self.assertIn(hashlib.sha256(path.read_bytes()).hexdigest(), path.with_suffix('.zip.sha256').read_text())
        if os.name == 'nt':
            # Exercise the real PowerShell reader against the Python packager,
            # including generated notices and Launch.sh's Unix file mode.
            stage = self.root / 'update-stage'
            stage.mkdir()
            def ps_quote(value):
                return "'" + str(value).replace("'", "''") + "'"
            command = (
                "$ErrorActionPreference = 'Stop'; "
                f". {ps_quote(ROOT / 'tools/update_release.ps1')} -LibraryOnly; "
                f"Expand-VerifiedRelease {ps_quote(path)} "
                f"{ps_quote(path.with_suffix('.zip.sha256'))} "
                f"{ps_quote(stage)} 'v0.1.1' | Out-Null"
            )
            result = subprocess.run(['powershell.exe', '-NoProfile', '-ExecutionPolicy',
                                     'Bypass', '-Command', command], capture_output=True,
                                    text=True, timeout=30,
                                    creationflags=subprocess.CREATE_NO_WINDOW)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual((stage / 'LaunchWithUpdates.cmd').read_bytes(),
                             (ROOT / 'LaunchWithUpdates.cmd').read_bytes())
            for name in ('LaunchFrameDrops.cmd', 'tools/analyze_frame_drops.py'):
                self.assertEqual((stage / name).read_bytes(), (ROOT / name).read_bytes())
            self.assertFalse((stage / 'Darkness').exists())

    def test_incomplete_package_is_rejected(self):
        (self.bin / 'avcodec-darkxma-62.dll').unlink()
        with self.assertRaisesRegex(RuntimeError, 'avcodec-darkxma-62.dll'):
            release.package(self.root, self.crt, self.root / 'out', 'v0.1.1', 'abc123')
        self.assertFalse((self.root / 'out').exists())

    def test_diagnostics_are_a_separate_launcher_only_package(self):
        path = release.package_diagnostics(self.root, self.root / 'out', 'v0.1.1', 'abc123')
        self.assertEqual(path.name, 'The-Darkness-Recomp-v0.1.1-windows-x64-debug-launchers.zip')
        with zipfile.ZipFile(path) as bundle:
            self.assertEqual(set(bundle.namelist()),
                             {*release.DIAGNOSTIC_LAUNCHERS, 'DIAGNOSTICS_README.txt', 'DIAGNOSTICS.json'})
            for name in release.DIAGNOSTIC_LAUNCHERS:
                self.assertEqual(bundle.read(name), (ROOT / name).read_bytes())
            instructions = bundle.read('DIAGNOSTICS_README.txt').decode('utf-8')
            self.assertIn('The-Darkness-Recomp-v0.1.1-windows-x64.zip', instructions)
            self.assertIn('beside Launch.cmd', instructions)
            self.assertIn('Press F8 during gameplay', instructions)
            manifest = json.loads(bundle.read('DIAGNOSTICS.json'))
            self.assertEqual(manifest['version'], 'v0.1.1')
            self.assertEqual(manifest['commit'], 'abc123')
            for name, expected in manifest['sha256'].items():
                self.assertEqual(hashlib.sha256(bundle.read(name)).hexdigest(), expected)
        digest = hashlib.sha256(path.read_bytes()).hexdigest()
        self.assertEqual(path.with_suffix('.zip.sha256').read_text().strip(), f'{digest}  {path.name}')

    def test_missing_diagnostic_launcher_is_rejected(self):
        for name in release.DIAGNOSTIC_LAUNCHERS:
            with self.subTest(name=name):
                path = self.root / name
                original = path.read_bytes()
                path.unlink()
                try:
                    with self.assertRaisesRegex(RuntimeError, name.replace('.', r'\.')):
                        release.package_diagnostics(self.root, self.root / 'out', 'v0.1.1', 'abc123')
                    self.assertFalse((self.root / 'out').exists())
                finally:
                    path.write_bytes(original)

    def test_existing_diagnostics_are_preserved(self):
        path = release.package_diagnostics(self.root, self.root / 'out', 'v0.1.1', 'abc123')
        original = path.read_bytes()
        with self.assertRaises(FileExistsError):
            release.package_diagnostics(self.root, self.root / 'out', 'v0.1.1', 'abc123')
        self.assertEqual(path.read_bytes(), original)

    def test_mixed_case_crt_round_trips_through_appimage(self):
        self.menu_inputs()
        spec = importlib.util.spec_from_file_location('package_appimage', ROOT / 'tools/package_appimage.py')
        appimage = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(appimage)
        for name in release.CRT_REQUIRED:
            (self.crt / name).unlink()
            (self.crt / name.upper()).write_bytes(name.encode())
        (self.crt / 'MsVcp140_1.Dll').write_bytes(b'optional')
        (self.crt / 'Unrelated.dll').write_bytes(b'exclude')
        path = release.package(self.root, self.crt, self.root / 'out', 'v0.1.1', 'abc123')
        with zipfile.ZipFile(path) as bundle:
            appimage.validate_release(bundle)
            prefix = 'build_native/Release/'
            for name in release.CRT_REQUIRED:
                self.assertEqual(bundle.read(prefix + name), name.encode())
            self.assertEqual(bundle.read(prefix + 'msvcp140_1.dll'), b'optional')
            self.assertNotIn(prefix + 'Unrelated.dll', bundle.namelist())

    def test_duplicate_crt_spelling_is_ambiguous(self):
        if (self.crt / 'MSVCP140.DLL').exists():
            self.skipTest('Case-insensitive filesystem')
        (self.crt / 'MSVCP140.DLL').write_bytes(b'other')
        with self.assertRaisesRegex(RuntimeError, 'Ambiguous Visual C'):
            release.collect_files(self.root, self.crt)

    def test_missing_crt_is_rejected(self):
        (self.crt / 'msvcp140.dll').unlink()
        with self.assertRaisesRegex(RuntimeError, 'msvcp140.dll'):
            release.collect_files(self.root, self.crt)

    def test_incomplete_linux_setup_package_is_rejected(self):
        paths = [self.root / name for name in ('Launch.sh', 'SetupLinux.cmd', 'PlayLinux.cmd', 'STEAM_DECK.md')]
        paths += [self.root / 'tools' / name for name in release.LINUX_SETUP_TOOLS]
        for path in paths:
            with self.subTest(path=path.name):
                original = path.read_bytes()
                path.unlink()
                try:
                    with self.assertRaisesRegex(RuntimeError, path.name.replace('.', r'\.')):
                        release.package(self.root, self.crt, self.root / 'out', 'v0.1.1', 'abc123')
                    self.assertFalse((self.root / 'out').exists())
                finally:
                    path.write_bytes(original)

    def test_incomplete_settings_launcher_package_is_rejected(self):
        for path in (self.bin / 'DarkRecompSettings.exe', self.root / 'LaunchWithSettings.cmd'):
            with self.subTest(path=path.name):
                original = path.read_bytes()
                path.unlink()
                try:
                    with self.assertRaisesRegex(RuntimeError, path.name.replace('.', r'\.')):
                        release.package(self.root, self.crt, self.root / 'out', 'v0.1.1', 'abc123')
                    self.assertFalse((self.root / 'out').exists())
                finally:
                    path.write_bytes(original)

    def test_existing_release_is_preserved(self):
        self.menu_inputs()
        path = release.package(self.root, self.crt, self.root / 'out', 'v0.1.1', 'abc123')
        original = path.read_bytes()
        with self.assertRaises(FileExistsError):
            release.package(self.root, self.crt, self.root / 'out', 'v0.1.1', 'abc123')
        self.assertEqual(path.read_bytes(), original)

    @unittest.skipUnless(os.name == 'nt', 'Windows launcher')
    def test_launcher_lists_missing_files(self):
        result = self.launch()
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        for name in ('default.xex', 'Content', 'System', 'START_HERE.txt'):
            self.assertIn(name, result.stdout)

    @unittest.skipUnless(os.name == 'nt', 'Windows launcher')
    def test_launcher_rejects_nested_game_folder(self):
        (self.root / 'Darkness/Darkness/Content').mkdir(parents=True)
        result = self.launch()
        self.assertEqual(result.returncode, 1)
        self.assertIn('without another folder', result.stdout)

    @unittest.skipUnless(os.name == 'nt', 'Windows launcher')
    def test_launcher_accepts_complete_folder_with_spaces_and_symbols(self):
        self.game_files()
        result = self.launch()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('Setup looks ready', result.stdout)

    @unittest.skipUnless(os.name == 'nt', 'Windows launcher')
    def test_incomplete_extraction_points_to_download(self):
        (self.bin / 'DarkRecomp.exe').unlink()
        result = self.launch()
        self.assertEqual(result.returncode, 1)
        self.assertIn('Extract the ENTIRE Windows release ZIP', result.stdout)
        self.assertNotIn('Build it first', result.stdout)

    @unittest.skipUnless(os.name == 'nt', 'Windows launcher')
    def test_missing_settings_launcher_points_to_complete_release(self):
        (self.bin / 'DarkRecompSettings.exe').unlink()
        result = subprocess.run('cmd /d /c LaunchWithSettings.cmd', cwd=self.root,
                                input='\n', capture_output=True, text=True, timeout=15,
                                creationflags=subprocess.CREATE_NO_WINDOW)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn('Extract the ENTIRE Windows release ZIP', result.stdout)
        self.assertIn('LaunchWithSettings.cmd', result.stdout)
        self.assertFalse((self.root / 'build_native/run').exists())

    @unittest.skipUnless(os.name == 'nt', 'Windows launcher')
    def test_stall_launcher_keeps_normal_play_arguments_and_scopes_environment(self):
        # Capture the wrapper's delegation without running the game. The outer
        # script also checks that opting in does not persist in its caller.
        (self.root / 'Launch.cmd').write_text(
            '@echo off\n>launcher-env.txt echo %DARKRECOMP_STALL_PROFILE%\n'
            '>launcher-args.txt echo %*\nexit /b 37\n', encoding='utf-8')
        (self.root / 'test-launch.cmd').write_text(
            '@echo off\nset "DARKRECOMP_STALL_PROFILE=0"\n'
            'call LaunchStallProfiler.cmd --game-dir "dump & files!" --fps 120\n'
            'set "LAUNCH_RESULT=%ERRORLEVEL%"\n'
            '>outer-env.txt echo %DARKRECOMP_STALL_PROFILE%\n'
            'exit /b %LAUNCH_RESULT%\n', encoding='utf-8')
        result = subprocess.run('cmd /d /c test-launch.cmd', cwd=self.root,
                                capture_output=True, text=True, timeout=15,
                                creationflags=subprocess.CREATE_NO_WINDOW)
        self.assertEqual(result.returncode, 37, result.stdout + result.stderr)
        self.assertEqual((self.root / 'launcher-env.txt').read_text().strip(), '1')
        self.assertEqual((self.root / 'outer-env.txt').read_text().strip(), '0')
        self.assertEqual((self.root / 'launcher-args.txt').read_text().strip(),
                         'play --game-dir "dump & files!" --fps 120')

    @unittest.skipUnless(os.name == 'nt', 'Windows launcher')
    def test_help_does_not_require_game_files(self):
        result = self.launch('help')
        self.assertEqual(result.returncode, 0)
        self.assertIn('Usage:', result.stdout)

    @unittest.skipUnless(os.name == 'nt', 'Windows launcher')
    def test_launcher_checks_external_game_directory(self):
        self.game_files()
        external = self.root / 'external dump & files!'
        (self.root / 'Darkness').rename(external)
        result = self.launch('check --game-dir "external dump & files!"')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('Setup looks ready', result.stdout)
        for argument in ('--game "external dump & files!"',
                         '--game "external dump & files!\\default.xex"',
                         '--rom "external dump & files!\\default.xex"'):
            checked = self.launch('check ' + argument)
            self.assertEqual(checked.returncode, 0, checked.stdout + checked.stderr)
        self.assertNotEqual(self.launch('check --rom "external dump & files!"').returncode, 0)
        self.assertNotEqual(self.launch('check --game').returncode, 0)
        (external / 'default.xex').unlink()
        result = self.launch('check --game-dir "external dump & files!"')
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn('external dump & files!\\default.xex', result.stdout)


@unittest.skipUnless(os.name == 'posix' and shutil.which('bash'), 'Linux/Bash launcher')
class LinuxLauncherTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix='dark Linux release & test! ')
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.launcher = self.root / 'Launch.sh'
        self.launcher.write_bytes((ROOT / 'Launch.sh').read_bytes())
        self.bin = self.root / 'build_native/Release'
        self.bin.mkdir(parents=True)
        for name in release.BINARIES + release.CRT_REQUIRED:
            (self.bin / name).write_bytes(b'fixture')
        self.game = self.root / 'Darkness'
        (self.game / 'Content').mkdir(parents=True)
        (self.game / 'System').mkdir()
        (self.game / 'default.xex').write_bytes(b'private fixture')
        self.command_dir = self.root / 'fake commands'
        self.command_dir.mkdir()
        # Restrict PATH to fixtures so even a machine with real UMU installed
        # cannot launch it. stat checks the size of remembered dump selections.
        for command in ('dirname', 'cat', 'stat'):
            (self.command_dir / command).symlink_to(shutil.which(command))
        self.runner = self.command_dir / 'umu-run'
        self.runner.write_text(
            '#!/bin/bash\n'
            'printf "%s\\0" "$PWD" "$WINEPREFIX" "$GAMEID" "$PROTONPATH" "$@" > "$UMU_TEST_CAPTURE"\n'
            'printf "%s\\0" "$XDG_DATA_HOME" "$XDG_CACHE_HOME" "$UMU_FOLDERS_PATH" > "$UMU_TEST_CAPTURE.runtime"\n'
            'exit "${UMU_TEST_EXIT:-0}"\n', encoding='utf-8')
        self.runner.chmod(0o755)
        self.capture = self.root / 'captured argv'
        self.bash = shutil.which('bash')
        self.env = os.environ.copy()
        for name in ('WINEPREFIX', 'GAMEID', 'PROTONPATH', 'XDG_DATA_HOME', 'RECOMPLAUNCHER_DATA',
                     'DARKRECOMP_RUNTIME_DATA', 'DARKRECOMP_RUNTIME_CACHE', 'UMU_FOLDERS_PATH'):
            self.env.pop(name, None)
        self.env.update(PATH=str(self.command_dir), HOME=str(self.root / 'fake home'),
                        UMU_TEST_CAPTURE=str(self.capture))

    def launch(self, *arguments, **environment):
        return subprocess.run([self.bash, str(self.launcher), *arguments],
                              cwd=self.command_dir, env=self.env | environment,
                              capture_output=True, text=True, timeout=15)

    def captured(self):
        return self.capture.read_bytes().decode('utf-8').split('\0')[:-1]

    def test_default_launch_uses_release_root_and_preserves_arguments(self):
        arguments = ['--fps', '60', '--label', 'spaces & "quotes" $()', '', 'line\nbreak']
        result = self.launch(*arguments)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.captured(), [str(self.root),
            str(self.root / 'proton'),
            'umu-default', 'UMU-Proton', str(self.bin / 'DarkRecomp.exe'), *arguments])

    def test_mute_respects_prefix_tool_and_game_overrides(self):
        override = str(self.root / 'other prefix with spaces')
        result = self.launch('mute', '--fps', '30', WINEPREFIX=override,
                             GAMEID='umu-custom', PROTONPATH='/tools/custom Proton')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.captured()[1:], [override, 'umu-custom', '/tools/custom Proton',
            str(self.bin / 'DarkRecomp.exe'), '--mute', '--fps', '30'])

    def test_portable_prefix_and_runner_exit_status(self):
        data = str(self.root / 'Linux user data')
        result = self.launch('play', XDG_DATA_HOME=data, UMU_TEST_EXIT='37')
        self.assertEqual(result.returncode, 37)
        self.assertEqual(self.captured()[1], str(self.root / 'proton'))

    def test_external_dump_is_checked_and_forwarded_as_one_wine_path(self):
        external = self.root / 'external dump'
        self.game.rename(external)
        result = self.launch('--rom', str(external / 'default.xex'))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.captured()[5:7], ['--user-data-dir', r'C:\DarkRecompData'])
        self.assertEqual(self.captured()[-2:], ['--rom', 'Z:' + str(external / 'default.xex').replace('/', '\\')])

    def test_launcher_data_path_is_translated_once_and_cli_takes_precedence(self):
        data = str(self.root / 'Games & profiles/é')
        result = self.launch('--game', str(self.game / 'default.xex'), RECOMPLAUNCHER_DATA=data)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.captured()[5:8], ['--user-data-dir', 'Z:' + data.replace('/', '\\'), '--game'])
        base = data + '/linux-install'
        self.assertEqual(self.captured()[1], base + '/proton')
        runtime = self.capture.with_suffix('.runtime')
        self.assertEqual(runtime.read_bytes().decode().split('\0'), [
            base + '/linux-data', base + '/linux-cache', base + '/linux-data', ''])
        result = self.launch(RECOMPLAUNCHER_DATA=data, WINEPREFIX='/custom wine',
                             DARKRECOMP_RUNTIME_DATA='/already installed',
                             DARKRECOMP_RUNTIME_CACHE='/old cache', UMU_FOLDERS_PATH='/shared runtime')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.captured()[1], '/custom wine')
        self.assertEqual(runtime.read_bytes().decode().split('\0'), [
            '/already installed', '/old cache', '/shared runtime', ''])
        result = self.launch('--build-dir', r'D:\Profile', RECOMPLAUNCHER_DATA='invalid')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.captured()[5:], ['--build-dir', r'D:\Profile'])
        self.assertNotEqual(self.launch(RECOMPLAUNCHER_DATA='invalid').returncode, 0)

    def test_remembered_external_dump_without_a_local_copy(self):
        external = self.root / 'original game'
        self.game.rename(external)
        profile = self.root / 'managed profile'
        profile.mkdir()
        selection = profile / 'DarkRecomp.dump-path'
        for value in ('../original game', 'Z:' + str(external), '..\\original game\r\n'):
            with self.subTest(value=value):
                selection.write_bytes(value.encode('utf-8'))
                result = self.launch('check', RECOMPLAUNCHER_DATA=str(profile))
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertFalse(self.capture.exists())
        result = self.launch('--windowed', RECOMPLAUNCHER_DATA=str(profile))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.captured()[5:], [
            '--user-data-dir', 'Z:' + str(profile).replace('/', '\\'), '--windowed'])
        self.capture.unlink()
        selection.write_text('missing', encoding='utf-8')
        self.assertNotEqual(self.launch('check', '--user-data-dir', str(profile)).returncode, 0)
        # A stale but still existing directory must not mask a valid local game.
        external.rename(self.game)
        external.mkdir()
        selection.write_text('../original game', encoding='utf-8')
        self.assertEqual(self.launch('check', '--user-data-dir', str(profile)).returncode, 0)
        external.rmdir()
        self.game.rename(external)
        result = self.launch('--game-dir', str(external), '--', '--rom', str(external / 'default.xex'))
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(self.capture.exists())

    def test_managed_runtime_root_cannot_be_redirected_by_a_link(self):
        data = self.root / 'managed data'
        other = self.root / 'other profile'
        data.mkdir()
        other.mkdir()
        (data / 'linux-install').symlink_to(other, target_is_directory=True)
        alias = self.root / 'alias'
        alias.symlink_to(other, target_is_directory=True)
        for path in (data, alias / 'child', data / '..' / 'other profile'):
            with self.subTest(path=path):
                result = self.launch(RECOMPLAUNCHER_DATA=str(path))
                self.assertNotEqual(result.returncode, 0)
                self.assertFalse(self.capture.exists())
                self.assertEqual(list(other.iterdir()), [])
        (data / 'linux-install').unlink()
        for name in ('proton', 'linux-data', 'linux-cache', 'linux-data/umu'):
            with self.subTest(name=name):
                linked = data / 'linux-install' / name
                linked.parent.mkdir(parents=True, exist_ok=True)
                linked.symlink_to(other, target_is_directory=True)
                self.assertNotEqual(self.launch(RECOMPLAUNCHER_DATA=str(data)).returncode, 0)
                self.assertFalse(self.capture.exists())
                self.assertEqual(list(other.iterdir()), [])
                linked.unlink()

    def test_unpacked_release_keeps_prefix_for_external_games(self):
        (self.root / 'DarkRecomp.settings.ini').write_text('installed')
        external = self.root / 'other' / 'disk'
        (external / 'Content').mkdir(parents=True)
        (external / 'System').mkdir()
        (external / 'default.xex').write_bytes(b'fixture')
        result = self.launch('--game-dir', str(external))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.captured()[5:7], ['--user-data-dir', r'C:\DarkRecompData'])
        result = self.launch('--installed-profile', '--game-dir', str(external))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.captured()[5:7], ['--installed-profile', '--game-dir'])

    def test_setup_picker_and_relaunch_in_prefix(self):
        external = self.root / 'original game'
        self.game.rename(external)
        self.assertEqual(self.launch('--setup').returncode, 0)
        self.assertEqual(self.captured()[5:], ['--setup'])
        profile = self.root / 'proton/drive_c/DarkRecompData'
        profile.mkdir(parents=True)
        (profile / 'DarkRecomp.dump-path').write_text('Z:' + str(external), encoding='utf-8')
        self.assertEqual(self.launch('check').returncode, 0)
        self.assertEqual(self.launch().returncode, 0)
        self.assertEqual(self.captured()[5:], ['--user-data-dir', r'C:\DarkRecompData'])

    def test_local_pack_flags_preserve_wine_paths_and_convert_linux_paths(self):
        result = self.launch('--audio-pack', 'sounds & music', '--video-pack', r'C:\TV files',
                             '--texture-pack', '/tmp/texture pack', '--app-poll', 'notify')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.captured()[5:], [
            '--audio-pack', 'Z:' + str(self.command_dir / 'sounds & music').replace('/', '\\'),
            '--video-pack', r'C:\TV files', '--texture-pack', r'Z:\tmp\texture pack',
            '--app-poll', 'notify'])
        self.assertNotEqual(self.launch('--audio-pack', '--video-pack').returncode, 0)

    def test_check_does_not_run_umu_or_create_a_prefix(self):
        before = sorted(str(path.relative_to(self.root)) for path in self.root.rglob('*'))
        result = self.launch('check')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('Setup looks ready', result.stdout)
        self.assertFalse(self.capture.exists())

        self.assertEqual(before, sorted(str(path.relative_to(self.root)) for path in self.root.rglob('*')))

    def test_missing_game_and_dll_prevent_launch(self):
        (self.game / 'default.xex').unlink()
        (self.bin / 'avcodec-darkxma-62.dll').unlink()
        result = self.launch()
        self.assertEqual(result.returncode, 1)
        self.assertIn('default.xex', result.stderr)
        self.assertIn('avcodec-darkxma-62.dll', result.stderr)
        self.assertIn('entire Windows release ZIP', result.stderr)
        self.assertFalse(self.capture.exists())

    def test_release_dll_names_accept_windows_casing(self):
        for name, destination in (
                ('msvcp140.dll', 'MSVCP140.dll'),
                ('vcruntime140.dll', 'VCRUNTIME140.DLL'),
                ('vcruntime140_1.dll', 'VCRUNTIME140_1.dll'),
                ('avcodec-darkxma-62.dll', 'AvCodec-DarkXma-62.DlL')):
            (self.bin / name).rename(self.bin / destination)
        result = self.launch('check')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('Setup looks ready', result.stdout)
        self.assertFalse(self.capture.exists())

        launcher = self.bin / 'DARKRECOMP.EXE'
        (self.bin / 'DarkRecomp.exe').rename(launcher)
        result = self.launch()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.captured()[4], str(launcher))

    def test_linux_shortcut_rejects_ambiguous_or_linked_executable(self):
        canonical = self.bin / 'DarkRecomp.exe'
        alternate = self.bin / 'DARKRECOMP.EXE'
        if alternate.exists():
            self.skipTest('fixture needs case-sensitive scratch storage')
        alternate.write_bytes(b'second synthetic executable')
        result = self.launch()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('Multiple files match DarkRecomp.exe', result.stderr)
        self.assertFalse(self.capture.exists())

        alternate.unlink()
        canonical.rename(alternate)
        self.assertEqual(self.launch().returncode, 0)
        self.assertEqual(self.captured()[4], str(alternate))
        self.capture.unlink()
        target = self.root / 'outside executable'
        alternate.rename(target)
        alternate.symlink_to(target)
        result = self.launch()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('Expected a regular DarkRecomp.exe', result.stderr)
        self.assertFalse(self.capture.exists())

    def test_missing_umu_guides_supported_install_and_steam_alternative(self):
        self.runner.unlink()
        result = self.launch()
        self.assertEqual(result.returncode, 1)
        self.assertIn('umu-run was not found', result.stderr)
        self.assertIn('Open-Wine-Components/umu-launcher', result.stderr)
        self.assertIn('Steam', result.stderr)

    def test_help_does_not_require_setup_or_umu(self):
        self.runner.unlink()
        (self.game / 'default.xex').unlink()
        result = self.launch('--help')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('Usage:', result.stdout)
        self.assertFalse(self.capture.exists())


class SteamShortcutTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix='dark steam & test! ')
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        launcher = self.root / 'build_native/Release/DarkRecomp.exe'
        launcher.parent.mkdir(parents=True)
        launcher.write_bytes(b'launcher')
        self.entry = steam.shortcut_entry(self.root)
        self.userdata = self.root / 'Steam/userdata'
        self.shortcuts = self.userdata / '123/config/shortcuts.vdf'
        self.shortcuts.parent.mkdir(parents=True)

    def read_shortcuts(self):
        data = self.shortcuts.read_bytes()
        parsed, end = steam.parse_dict(data)
        self.assertEqual(end, len(data))
        return parsed

    def test_shortcut_quotes_game_executable_and_needs_no_launch_options(self):
        self.assertEqual(self.entry['Exe'], f'"{self.root / "build_native/Release/DarkRecomp.exe"}"')
        self.assertEqual(self.entry['StartDir'], f'"{self.root}"')
        self.assertEqual(self.entry['LaunchOptions'], '')

    def test_preview_launcher_alone_does_not_create_game_shortcut(self):
        executable = self.root / 'build_native/Release/DarkRecomp.exe'
        executable.rename(executable.with_name('DarkRecompPreview.exe'))
        with self.assertRaisesRegex(FileNotFoundError, 'Game executable not found'):
            steam.shortcut_entry(self.root)

    def test_existing_preview_shortcut_is_preserved_for_manual_retargeting(self):
        existing = dict(self.entry)
        existing['Exe'] = f'"{self.root / "build_native/Release/DarkRecompPreview.exe"}"'
        existing['LaunchOptions'] = '--sound'
        existing['appid'] = 123
        self.shortcuts.write_bytes(steam.serialize_dict({'shortcuts': {'0': existing}}) + b'\x08')
        original = self.shortcuts.read_bytes()
        self.assertFalse(steam.add_to(self.shortcuts, self.entry))
        self.assertEqual(self.shortcuts.read_bytes(), original)
        self.assertFalse(self.shortcuts.with_name('shortcuts.vdf.bak').exists())

    def test_linux_discovers_native_and_flatpak_steam_locations(self):
        candidates = steam.steam_userdata_roots(platform='linux', home=self.root)
        self.assertIn(self.root / '.local/share/Steam/userdata', candidates)
        self.assertIn(self.root / '.steam/root/userdata', candidates)
        self.assertIn(self.root / '.var/app/com.valvesoftware.Steam/.local/share/Steam/userdata', candidates)

    def test_discovery_accepts_first_shortcut_and_deduplicates_users(self):
        (self.userdata / 'anonymous/config').mkdir(parents=True)
        self.assertEqual(steam.find_shortcuts([self.userdata, self.userdata]), [self.shortcuts])
        self.assertTrue(steam.add_to(self.shortcuts, self.entry))
        self.assertEqual(self.read_shortcuts()['shortcuts']['0'], self.entry)

    def test_sparse_entries_and_other_root_fields_survive(self):
        # Independent binary VDF fixture: existing indices 0 and 2.
        original = (b'\x00shortcuts\x00\x000\x00\x01AppName\x00Other game\x00\x08'
                    b'\x002\x00\x01AppName\x00Second game\x00\x08\x08'
                    b'\x01extra\x00keep me\x00\x08')
        self.shortcuts.write_bytes(original)
        self.assertTrue(steam.add_to(self.shortcuts, self.entry))
        parsed = self.read_shortcuts()
        self.assertEqual(parsed['shortcuts']['0']['AppName'], 'Other game')
        self.assertEqual(parsed['shortcuts']['2']['AppName'], 'Second game')
        self.assertEqual(parsed['shortcuts']['3'], self.entry)
        self.assertEqual(parsed['extra'], 'keep me')
        backup = self.shortcuts.with_name('shortcuts.vdf.bak')
        self.assertEqual(backup.read_bytes(), original)
        current = self.shortcuts.read_bytes()
        self.assertFalse(steam.add_to(self.shortcuts, self.entry))
        self.assertEqual(self.shortcuts.read_bytes(), current)
        self.assertEqual(backup.read_bytes(), original)

    def test_existing_backup_is_preserved(self):
        self.shortcuts.write_bytes(b'\x00shortcuts\x00\x08\x08')
        backup = self.shortcuts.with_name('shortcuts.vdf.bak')
        backup.write_bytes(b'previous backup')
        self.assertTrue(steam.add_to(self.shortcuts, self.entry))
        self.assertEqual(backup.read_bytes(), b'previous backup')

    def test_dry_run_does_not_create_or_change_steam_files(self):
        self.assertFalse(steam.add_to(self.shortcuts, self.entry, dry_run=True))
        self.assertFalse(self.shortcuts.exists())
        original = b'\x00shortcuts\x00\x08\x08'
        self.shortcuts.write_bytes(original)
        self.assertFalse(steam.add_to(self.shortcuts, self.entry, dry_run=True))
        self.assertEqual(self.shortcuts.read_bytes(), original)
        self.assertFalse(self.shortcuts.with_name('shortcuts.vdf.bak').exists())

    def test_unknown_or_truncated_vdf_is_preserved(self):
        for original in (b'\x00shortcuts\x00\x03unknown\x00abcd\x08\x08',
                         b'\x00shortcuts\x00\x000\x00\x02appid\x00\x01',
                         b'\x00shortcuts\x00\x08\x08trailing'):
            with self.subTest(original=original):
                self.shortcuts.write_bytes(original)
                with self.assertRaises(ValueError):
                    steam.add_to(self.shortcuts, self.entry)
                self.assertEqual(self.shortcuts.read_bytes(), original)
                self.assertFalse(self.shortcuts.with_name('shortcuts.vdf.bak').exists())

    def test_multiple_users_require_explicit_selection(self):
        second = self.userdata / '456/config/shortcuts.vdf'
        second.parent.mkdir(parents=True)
        with self.assertRaises(SystemExit) as raised:
            steam.main(['--root', str(self.root), '--steam-userdata', str(self.userdata)])
        self.assertEqual(raised.exception.code, 2)
        self.assertFalse(self.shortcuts.exists())
        self.assertFalse(second.exists())
        self.assertEqual(steam.main([str(self.shortcuts), '--root', str(self.root)]), 0)
        self.assertTrue(self.shortcuts.exists())
        self.assertFalse(second.exists())


class CodecSourceTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        root = Path(self.temporary.name)
        self.source = root / 'FFmpeg-fixture'
        self.source.mkdir()
        self.archive = root / 'source.tar.gz'
        with tarfile.open(self.archive, 'w:gz') as tar:
            for name, contents in {'decoder.c': b'original', 'version.c': b'version'}.items():
                entry = tarfile.TarInfo(f'{self.source.name}/{name}')
                entry.size = len(contents)
                tar.addfile(entry, io.BytesIO(contents))
                (self.source / name).write_bytes(contents)
        (self.source / 'decoder.c').write_bytes(b'patched')

    def verify(self):
        codec.verify_source_tree(self.source, self.archive, {'decoder.c': b'patched'})

    def test_exact_source_with_shipped_patch_is_accepted(self):
        self.verify()

    def test_edit_outside_patch_is_rejected(self):
        (self.source / 'version.c').write_bytes(b'local change')
        with self.assertRaisesRegex(RuntimeError, 'version.c'):
            self.verify()

    def test_unshipped_source_file_is_rejected(self):
        (self.source / 'config.h').write_bytes(b'local configuration')
        with self.assertRaisesRegex(RuntimeError, 'config.h'):
            self.verify()


if __name__ == '__main__':
    unittest.main()
