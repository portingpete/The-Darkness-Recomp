"""Build and test a Windows release, with diagnostic launchers in a separate ZIP."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import zipfile

ROOT = Path(__file__).resolve().parents[1]
BINARIES = (
    'DarkRecomp.exe', 'DarkRecompPreview.exe', 'DarkRecompSettings.exe',
    'avcodec-darkxma-62.dll', 'avutil-darkxma-60.dll', 'libwinpthread-1.dll',
    'CubeWnd.pc.xcr', 'CubeWnd.pc.ru.xcr', 'CubeWnd.pc.xcr.source.sha256', 'GameContext_Create.pc.xdf',
)
DOCUMENTS = ('Launch.cmd', 'LaunchFrameDrops.cmd', 'LaunchWithSettings.cmd', 'LaunchWithUpdates.cmd', 'Launch.sh', 'SetupLinux.cmd', 'PlayLinux.cmd', 'START_HERE.txt', 'README.md', 'CONTROLS.md', 'RENDERING.md', 'STEAM_DECK.md', 'COPYING',
             'assets/localization/README.md', 'assets/localization/native_menu_ru.json', 'recomplauncher.json')
DIAGNOSTIC_LAUNCHERS = ('LaunchStallProfiler.cmd', 'LaunchShadowCapture.cmd')
LINUX_SETUP_TOOLS = ('setup_linux.ps1', 'setup_linux.py', 'wsl_graphics.py')
CRT_REQUIRED = ('msvcp140.dll', 'vcruntime140.dll', 'vcruntime140_1.dll')
CRT_OPTIONAL = ('concrt140.dll', 'msvcp140_1.dll', 'msvcp140_2.dll', 'msvcp140_atomic_wait.dll',
                'msvcp140_codecvt_ids.dll', 'vccorlib140.dll', 'vcruntime140_threads.dll')


def runtime_files(crt: Path) -> dict[str, Path]:
    # Windows accepts any filename case. Emit the exact same member names
    # that the AppImage validator and case-sensitive filesystems expect.
    result = {}
    for path in crt.iterdir():
        name = path.name.lower()
        if name not in CRT_REQUIRED + CRT_OPTIONAL or not path.is_file():
            continue
        if name in result:
            raise RuntimeError(f'Ambiguous Visual C++ runtime: {result[name]} and {path}')
        result[name] = path
    return result


def find_crt(root: Path) -> Path:
    # Use the toolchain that built these executables, not an unrelated VS install.
    cache = (root / 'build_native/CMakeCache.txt').read_text(encoding='utf-8')
    match = re.search(r'^CMAKE_GENERATOR_INSTANCE:INTERNAL=(.+)$', cache, re.MULTILINE)
    if not match:
        raise RuntimeError('Cannot locate Visual Studio from CMakeCache.txt; pass --crt-dir.')
    redist = Path(match[1].strip()) / 'VC/Redist/MSVC'
    candidates = list(redist.glob('*/x64/Microsoft.VC*.CRT'))
    candidates.sort(key=lambda path: tuple(int(part) for part in path.parents[1].name.split('.')))
    for path in reversed(candidates):
        if path.is_dir() and runtime_files(path).keys() >= set(CRT_REQUIRED):
            return path
    raise RuntimeError('Visual C++ x64 redistributable files not found; pass --crt-dir.')


def collect_files(root: Path, crt: Path) -> dict[str, Path]:
    files = {name: root / name for name in DOCUMENTS}
    files['tools/update_release.ps1'] = root / 'tools/update_release.ps1'
    files['tools/update_commits.ps1'] = root / 'tools/update_commits.ps1'
    files['tools/add_steam_shortcut.py'] = root / 'tools/add_steam_shortcut.py'
    files['tools/analyze_frame_drops.py'] = root / 'tools/analyze_frame_drops.py'
    for name in LINUX_SETUP_TOOLS:
        files[f'tools/{name}'] = root / 'tools' / name
    for name in BINARIES:
        files[f'build_native/Release/{name}'] = root / 'build_native/Release' / name
    runtime = runtime_files(crt)
    for name in CRT_REQUIRED:
        if name not in runtime:
            raise RuntimeError(f'Missing Visual C++ runtime: {crt / name}')
    for name, path in runtime.items():
        files[f'build_native/Release/{name}'] = path
    deps = root / 'build_native/deps'
    for name in ('COPYING.LGPLv2.1', 'COPYING.winpthreads', 'LICENSE.md', 'PROVENANCE.json'):
        files[f'ThirdParty/audio/{name}'] = deps / 'ffmpeg-darkxma' / name
    files['ThirdParty/audio/ffmpeg-darkxma-upstream.tar.gz'] = deps / 'ffmpeg-darkxma-upstream.tar.gz'
    files['ThirdParty/audio/ffmpeg-darkxma.patch'] = deps / 'ffmpeg-darkxma.patch'
    files['ThirdParty/audio/build_xma_codec.py'] = root / 'tools/build_xma_codec.py'
    for name, path in files.items():
        if not path.is_file() or path.stat().st_size == 0:
            raise RuntimeError(f'Missing or empty release file: {name} ({path})')
    return files


def package(root: Path, crt: Path, output: Path, version: str, revision: str) -> Path:
    # Keep the Linux setup preflight tied to the packaged Windows revision.
    # Source builds require Python 3.11. The installer can still run on 3.10.
    if __package__:  # update_commits.ps1 imports tools.package_release from the checkout root.
        from .game_revisions import load_catalog
        from .menu_patch import release_patches
    else:
        from game_revisions import load_catalog
        from menu_patch import release_patches

    if not re.fullmatch(r'v\d+\.\d+\.\d+(?:-[A-Za-z0-9.-]+)?', version):
        raise ValueError('Use a release version such as v0.1.1.')
    files = collect_files(root, crt)
    # The local build's complete overrides include private data. Retain the
    # updater's file names but only hash and distribute the patch payloads.
    patches = release_patches(root, files)
    for name in patches:
        del files[name]
    _, revisions = load_catalog(root / 'config/game_revisions.toml')
    output.mkdir(parents=True, exist_ok=True)
    archive = output / f'The-Darkness-Recomp-{version}-windows-x64.zip'
    checksum = archive.with_suffix('.zip.sha256')
    if archive.exists() or checksum.exists():
        raise FileExistsError(f'Refusing to overwrite an existing release: {archive}')
    notices = (
        'Audio: FFmpeg (LGPL-2.1-or-later), with source, patch, build script,\r\n'
        'provenance and license notices in audio/. The build script is also\r\n'
        'available under tools/ at the source revision in RELEASE.json.\r\n'
        'libwinpthread-1.dll: license in audio/COPYING.winpthreads.\r\n'
        'Microsoft Visual C++ runtime DLLs: redistributed unmodified from\r\n'
        'the Visual Studio x64 CRT redistributable directory.\r\n'
        'The Darkness Recomp: GPLv3; see COPYING and the source in RELEASE.json.\r\n'
    ).encode('utf-8')
    # Keep the combined notice at the path understood by older updaters.
    # Preserve SMAA's attribution and full license alongside the executable.
    notices += (b'\r\nSMAA 1x: iryoku/smaa, pinned source and lookup tables in '
                b'third_party/smaa at the source revision in RELEASE.json.\r\n\r\n')
    notices += (root / 'third_party/smaa/LICENSE.txt').read_bytes()
    for component in ('dualsense', 'xdf'):
        notice = root / 'runtime' / component / 'THIRD_PARTY_NOTICES.md'
        content = notice.read_bytes()
        if not content.strip():
            raise RuntimeError(f'Empty third-party notice for {component}.')
        notices += b'\r\n\r\n' + content
    manifest = {
        'version': version, 'commit': revision,
        'game_xex_sha256': [item['xex_sha256'] for item in revisions],
        'source': f'https://github.com/portingpete/The-Darkness-Recomp/tree/{revision}',
        'sha256': {name: hashlib.sha256(path.read_bytes()).hexdigest()
                   for name, path in sorted(files.items())},
    }
    manifest['sha256']['ThirdParty/README.txt'] = hashlib.sha256(notices).hexdigest()
    manifest['sha256'].update({name: hashlib.sha256(data).hexdigest()
                               for name, data in sorted(patches.items())})
    with zipfile.ZipFile(archive, 'x', zipfile.ZIP_DEFLATED, compresslevel=9) as bundle:
        for name, data in sorted(patches.items()):
            bundle.writestr(name, data)
        for name, path in sorted(files.items()):
            if name == 'Launch.sh':
                # Windows cannot provide Unix executable permissions. Store
                # them explicitly so Linux unzip can run the launcher.
                entry = zipfile.ZipInfo.from_file(path, name)
                entry.create_system = 3
                entry.external_attr = 0o100755 << 16
                entry.compress_type = zipfile.ZIP_DEFLATED
                bundle.writestr(entry, path.read_bytes())
            else:
                bundle.write(path, name)
        bundle.writestr('Darkness/PUT_GAME_FILES_HERE.txt',
                        'Copy ALL files and folders from your own extracted Xbox 360 dump here.\r\n'
                        'See START_HERE.txt beside Launch.cmd for the required folder layout.\r\n')
        bundle.writestr('RELEASE.json', json.dumps(manifest, indent=2) + '\n')
        bundle.writestr('ThirdParty/README.txt', notices)
    with zipfile.ZipFile(archive) as bundle:
        if bundle.testzip() is not None:
            raise RuntimeError('Release ZIP verification failed.')
    checksum.write_text(f'{hashlib.sha256(archive.read_bytes()).hexdigest()}  {archive.name}\n', encoding='utf-8')
    return archive


def package_diagnostics(root: Path, output: Path, version: str, revision: str) -> Path:
    if not re.fullmatch(r'v\d+\.\d+\.\d+(?:-[A-Za-z0-9.-]+)?', version):
        raise ValueError('Use a release version such as v0.1.1.')
    files = {name: root / name for name in DIAGNOSTIC_LAUNCHERS}
    for name, path in files.items():
        if not path.is_file() or path.stat().st_size == 0:
            raise RuntimeError(f'Missing or empty diagnostic launcher: {name} ({path})')
    # RecompLauncher excludes debug archives from game selection. Adding the
    # OS and architecture alone would tie this ZIP with the playable build.
    archive = output / f'The-Darkness-Recomp-{version}-windows-x64-debug-launchers.zip'
    checksum = archive.with_suffix('.zip.sha256')
    if archive.exists() or checksum.exists():
        raise FileExistsError(f'Refusing to overwrite existing diagnostics: {archive}')
    instructions = (
        f'THE DARKNESS RECOMP {version} - OPTIONAL DIAGNOSTIC LAUNCHERS\r\n\r\n'
        f'Install The-Darkness-Recomp-{version}-windows-x64.zip first.\r\n'
        'Extract this ZIP into that same folder, beside Launch.cmd.\r\n'
        'These launchers use the installed game and your saved settings.\r\n'
        'No game files or runtime binaries are included in this ZIP.\r\n\r\n'
        'LaunchStallProfiler.cmd: reproduce a hitch, then close the game.\r\n'
        'The newest build_native/run/desktop-*/runtime.log contains\r\n'
        '[STALL] and [WAIT] timing reports. Profiling only affects this run.\r\n\r\n'
        'LaunchShadowCapture.cmd: play with shadow capture enabled.\r\n'
        'Press F8 during gameplay to capture a frame (up to two captures).\r\n'
        'Capture files are written under build_native/run.\r\n\r\n'
        'Use Launch.cmd for ordinary play. Share diagnostic logs when\r\n'
        'reporting issues; do not upload game files or private saves.\r\n'
    ).encode('utf-8')
    manifest = {
        'version': version, 'commit': revision,
        'source': f'https://github.com/portingpete/The-Darkness-Recomp/tree/{revision}',
        'sha256': {name: hashlib.sha256(path.read_bytes()).hexdigest()
                   for name, path in sorted(files.items())},
    }
    manifest['sha256']['DIAGNOSTICS_README.txt'] = hashlib.sha256(instructions).hexdigest()
    output.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(archive, 'x', zipfile.ZIP_DEFLATED, compresslevel=9) as bundle:
        for name, path in sorted(files.items()):
            bundle.write(path, name)
        bundle.writestr('DIAGNOSTICS_README.txt', instructions)
        bundle.writestr('DIAGNOSTICS.json', json.dumps(manifest, indent=2) + '\n')
    with zipfile.ZipFile(archive) as bundle:
        if bundle.testzip() is not None:
            raise RuntimeError('Diagnostic ZIP verification failed.')
    checksum.write_text(f'{hashlib.sha256(archive.read_bytes()).hexdigest()}  {archive.name}\n', encoding='utf-8')
    return archive


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--version', required=True)
    parser.add_argument('--output-dir', type=Path, default=ROOT / 'build_native/releases')
    parser.add_argument('--crt-dir', type=Path)
    args = parser.parse_args()
    if os.name != 'nt':
        parser.error('Windows is required to build this release.')
    if not re.fullmatch(r'v\d+\.\d+\.\d+(?:-[A-Za-z0-9.-]+)?', args.version):
        parser.error('Use a release version such as v0.1.1.')
    status = subprocess.check_output(['git', 'status', '--porcelain'], cwd=ROOT, text=True)
    if status.strip():
        raise RuntimeError('Commit your changes before packaging a release.')
    revision = subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=ROOT, text=True).strip()
    subprocess.run(['powershell', '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File',
                    str(ROOT / 'tools/build.ps1'), '-ReleasePackage'], cwd=ROOT, check=True)
    if subprocess.check_output(['git', 'status', '--porcelain'], cwd=ROOT, text=True).strip():
        raise RuntimeError('Source checkout changed during the build; refusing to package.')
    current = subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=ROOT, text=True).strip()
    if current != revision:
        raise RuntimeError('Source revision changed during the build; refusing to package.')
    print(package(ROOT, args.crt_dir or find_crt(ROOT), args.output_dir, args.version, revision))
    print(package_diagnostics(ROOT, args.output_dir, args.version, revision))


if __name__ == '__main__':
    main()
