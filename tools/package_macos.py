"""Rebuild and atomically package a native Apple Silicon development app."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import posixpath
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
from datetime import datetime, timezone
import zipfile
import update_native_stamp as native_stamp

ROOT = Path(__file__).resolve().parents[1]
APP_FILES = {
    'Contents/Info.plist', 'Contents/MacOS/DarkRecomp',
    'Contents/_CodeSignature/CodeResources',
    *('Contents/Resources/' + name for name in (
        'darkrecomp.icns', 'CubeWnd.pc.xcr', 'CubeWnd.pc.ru.xcr',
        'CubeWnd.pc.xcr.source.sha256', 'GameContext_Create.pc.xdf')),
}


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open('rb') as source:
        for block in iter(lambda: source.read(1024 * 1024), b''):
            digest.update(block)
    return digest.hexdigest()


def run(*args: str) -> str:
    result = subprocess.run(args, check=True, text=True, capture_output=True)
    return result.stdout + result.stderr


def cmake_cache(build: Path) -> dict[str, str]:
    return {line.split(':', 1)[0]: line.split('=', 1)[1]
            for line in (build / 'CMakeCache.txt').read_text().splitlines()
            if not line.startswith(('#', '//')) and ':' in line and '=' in line}


def validate_output_paths(root: Path, build: Path, output: Path) -> None:
    protected = (root / 'Darkness', build / 'DarkRecomp.app',
                 Path.home() / 'Library/Application Support/DarkRecomp')
    for path in (build, output):
        value = str(path.resolve()).casefold()
        for directory in protected:
            prefix = str(directory.resolve()).casefold()
            if value == prefix or value.startswith(prefix + '/'):
                raise ValueError(f'Build/package output cannot modify the app, game dump, or saves: {path}')


def macho_metadata(path: Path) -> dict:
    """Read actual Mach-O load commands; reject FAT/Intel and external linkage."""
    with path.open('rb') as source:
        header = source.read(32)
        if len(header) != 32:
            raise ValueError('Truncated Mach-O header')
        magic, cpu, subtype, kind, count, size, _, _ = struct.unpack('<8I', header)
        if magic != 0xFEEDFACF or cpu != 0x0100000C or subtype & 0xFFFFFF != 0 or kind != 2:
            raise ValueError('Expected a thin arm64 executable (not Intel, arm64e, or universal)')
        if not 0 < count <= 4096 or not 8 <= size <= 16 * 1024 * 1024:
            raise ValueError('Invalid Mach-O load-command table')
        commands = source.read(size)
    if len(commands) != size:
        raise ValueError('Truncated Mach-O load commands')
    offset, build, dylibs = 0, None, []
    for _ in range(count):
        if offset + 8 > size:
            raise ValueError('Truncated Mach-O load command')
        command, length = struct.unpack_from('<II', commands, offset)
        if length < 8 or offset + length > size:
            raise ValueError('Invalid Mach-O load-command size')
        if command == 0x32:  # LC_BUILD_VERSION
            if length < 24 or build is not None:
                raise ValueError('Invalid or duplicate build-version command')
            platform, minimum, sdk = struct.unpack_from('<III', commands, offset + 8)
            if platform != 1 or minimum < 14 << 16 or sdk < minimum:
                raise ValueError('Expected macOS deployment target 14.0 or newer and a matching SDK')
            version = lambda value: '.'.join(map(str, (value >> 16, value >> 8 & 255, value & 255)))
            build = {'minimum_macos': version(minimum), 'sdk': version(sdk)}
        elif command == 0x8000001C:  # LC_RPATH
            raise ValueError('Development RPATH is not allowed in the standalone app')
        elif command in {0xC, 0x80000018, 0x8000001F, 0x20, 0x80000023}:
            if length < 24:
                raise ValueError('Truncated dylib load command')
            name_offset = struct.unpack_from('<I', commands, offset + 8)[0]
            end = commands.find(b'\0', offset + name_offset, offset + length)
            if not 24 <= name_offset < length or end < 0:
                raise ValueError('Invalid dylib path')
            name = commands[offset + name_offset:end].decode('utf-8')
            if (name != posixpath.normpath(name) or
                    not name.startswith(('/System/Library/Frameworks/', '/usr/lib/'))):
                raise ValueError(f'Non-system dylib dependency: {name}')
            dylibs.append(name)
        offset += length
    if offset != size or build is None or not dylibs:
        raise ValueError('Missing or inconsistent Mach-O build/linkage metadata')
    return {'architecture': 'arm64', **build, 'dylibs': dylibs}


def bundle_files(app: Path) -> dict[str, Path]:
    if app.is_symlink() or not app.is_dir():
        raise ValueError('App bundle must be an ordinary directory')
    files = {}
    for path in app.rglob('*'):
        if path.is_symlink():
            raise ValueError(f'Symlinks are not allowed in this development bundle: {path}')
        relative = path.relative_to(app).as_posix()
        if path.is_file():
            if relative not in APP_FILES:
                raise ValueError(f'Unexpected bundle file (game data and saves are excluded): {relative}')
            files[relative] = path
        elif not path.is_dir():
            raise ValueError(f'Non-ordinary bundle entry: {relative}')
        elif not any(name.startswith(relative + '/') for name in APP_FILES):
            raise ValueError(f'Unexpected bundle directory: {relative}')
    if set(files) != APP_FILES:
        raise ValueError(f'Missing app files: {sorted(APP_FILES - files.keys())}')
    return files


def source_snapshot(root: Path, build: Path) -> dict:
    recorded = json.loads((build / 'native_inputs.json').read_text())
    assets = build / 'native_assets.manifest.json' if 'generated_assets' in recorded else None
    if recorded != native_stamp.snapshot(root, assets):
        raise ValueError('Native sources changed since the build; refusing a stale package')
    return recorded


def ppc_snapshot(root: Path, build: Path, cache: dict) -> dict:
    directory = Path(cache['DARK_GENERATED_DIR'])
    run(cache['Python3_EXECUTABLE'], str(root / 'tools/recompile.py'),
        '--output', str(directory), '--verify')
    path = directory / 'manifest.json'
    manifest = json.loads(path.read_text())
    if manifest.get('profile') != 'complete-translation' or manifest.get('semantic_diagnostics') != 0:
        raise ValueError('Only a complete verified PPC translation can be packaged')
    generator = build / 'generator/XenonRecomp/XenonRecomp'
    if not generator.is_file() or sha256(generator) != manifest['generator_sha256']:
        raise ValueError('Producing PPC generator binary differs from the AOT manifest')
    return {'manifest_sha256': sha256(path), 'generator_sha256': manifest['generator_sha256'],
            'inputs': manifest['inputs'], 'outputs': manifest['outputs'],
            'scope': 'The recompile.py source inventory, generated AOT files, and producing generator binary.',
            'limits': 'This does not establish complete generator toolchain or third-party header/library provenance.'}


def verify_app(app: Path) -> dict:
    files = bundle_files(app)
    executable = files['Contents/MacOS/DarkRecomp']
    if not executable.stat().st_mode & stat.S_IXUSR or not os.access(executable, os.X_OK):
        raise ValueError('App executable lacks execute permission for the packaging user')
    metadata = macho_metadata(executable)
    plist = plistlib.loads(files['Contents/Info.plist'].read_bytes())
    version = lambda value: tuple(map(int, value.split('.'))) + (0,) * (3 - len(value.split('.')))
    if (plist.get('CFBundleExecutable') != 'DarkRecomp' or
            version(plist.get('LSMinimumSystemVersion', '0')) != version(metadata['minimum_macos'])):
        raise ValueError('Info.plist executable/minimum macOS differs from the Mach-O binary')
    run('/usr/bin/codesign', '--verify', '--deep', '--strict', str(app))
    signature = run('/usr/bin/codesign', '-dv', '--verbose=4', str(app))
    if 'Signature=adhoc' not in signature.splitlines():
        raise ValueError('Expected a valid ad-hoc development signature')
    return {**metadata, 'signature': 'adhoc', 'executable_sha256': sha256(executable),
            'files': {name: sha256(path) for name, path in sorted(files.items())}}


def package(root: Path, build: Path, output: Path, jobs: int) -> Path:
    if sys.platform != 'darwin' or os.uname().machine != 'arm64':
        raise RuntimeError('Packaging requires native Apple Silicon macOS')
    validate_output_paths(root, build, output)
    if not (build / 'CMakeCache.txt').is_file():
        raise RuntimeError('Build the app first with tools/build_macos.sh')
    cmake = root / '.venv/bin/cmake'
    command = str(cmake) if cmake.is_file() else shutil.which('cmake')
    if not command:
        raise RuntimeError('CMake is required; .venv/bin/cmake is used when available')
    # This target signs after both the executable and copied resources finish.
    subprocess.run([command, '--build', str(build), '--target', 'SignMacBundle',
                    '--parallel', str(jobs)], check=True)
    cache = cmake_cache(build)
    run(cache['Python3_EXECUTABLE'], str(root / 'tools/verify_native_assets.py'),
        '--root', str(root), '--build', str(build),
        '--deployment', cache['CMAKE_OSX_DEPLOYMENT_TARGET'], '--verify')
    snapshot = source_snapshot(root, build)
    if 'generated_assets' not in snapshot:
        raise ValueError('Build lacks the generated native asset provenance; reconfigure and rebuild')
    ppc = ppc_snapshot(root, build, cache)
    original = build / 'DarkRecomp.app'
    info = verify_app(original)
    for name in APP_FILES:
        if name.startswith('Contents/Resources/'):
            if sha256(build / 'native_assets' / Path(name).name) != info['files'][name]:
                raise ValueError(f'Bundled resource differs from its current build output: {name}')
    revision = run('git', '-C', str(root), 'rev-parse', 'HEAD').strip()
    dirty = bool(run('git', '-C', str(root), 'status', '--porcelain', '--untracked-files=normal').strip())
    created = datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%SZ')
    release = output / f'DarkRecomp-macOS-arm64-development-{created}-{info["executable_sha256"][:12]}'
    output.mkdir(parents=True, exist_ok=True)
    if release.exists():
        raise FileExistsError(f'Refusing to overwrite an existing package: {release}')
    with tempfile.TemporaryDirectory(prefix='.macos-package-', dir=output) as temporary:
        work = Path(temporary)
        payload = work / 'payload'
        payload.mkdir()
        staged_app = payload / 'DarkRecomp.app'
        shutil.copytree(original, staged_app)
        if verify_app(staged_app) != info:
            raise ValueError('App changed while staging')
        shutil.copy2(root / 'COPYING', payload / 'COPYING')
        (payload / 'README.txt').write_text(
            'The Darkness Recomp — native Apple Silicon development build\n\n'
            f'Requires macOS {info["minimum_macos"]} or newer on Apple Silicon.\n'
            'Open DarkRecomp.app, then choose your own extracted Darkness folder.\n'
            'The original game dump and saves are not included.\n'
            'Settings/saves: ~/Library/Application Support/DarkRecomp/\n'
            'Fresh Mac settings use 1440p rendering and a 120 FPS cap. Existing settings and CLI overrides are preserved.\n'
            'Finder log: ~/Library/Logs/DarkRecomp/runtime.log\n'
            '\nApp defaults enable these requests where applicable:\n'
            '  DARK_METAL_NATIVE_ALPHA_ALWAYS=1\n'
            '  DARK_METAL_OPTIMIZE_TEXTURES=1\n'
            '  DARK_METAL_RETAIN_DEPTH_COLOR=1\n'
            '  DARK_MAC_BATCH_GUEST_READS=1\n'
            '  DARK_MAC_GUEST_READ_SPAN_CACHE=1\n'
            '  DARK_MAC_EXTRA_METADATA_LEASES=1\n'
            '  DARK_MAC_STORED_DRAW_INTO=1\n'
            '  DARK_MAC_FRAME_PRODUCER_QOS=1\n'
            '  DARK_METAL_LOGICAL_BLOOM_DIRTY=1\n'
            '  DARK_METAL_IN_ENCODER_STENCIL_CLEAR=1\n'
            '  DARK_METAL_IN_ENCODER_PARTIAL_STENCIL_CLEAR=1\n'
            '  DARK_MAC_CACHED_FULL_READ_WRAPPER=1\n'
            '  DARK_METAL_COMPACT_FRAGMENT_BANK=1\n'
            '  DARK_METAL_PRESENT_BLIT=1\n'
            'DARK_METAL_CONTRACT_OFF_HELPERS defaults to 1 on macOS 15+ and 0 on macOS 14.\n'
            'macOS 14 retains the original fragment helpers even if that request is explicitly 1.\n'
            'Explicit environment values are preserved. To disable a request, launch from Terminal, e.g.:\n'
            '  DARK_METAL_RETAIN_DEPTH_COLOR=0 ./DarkRecomp.app/Contents/MacOS/DarkRecomp\n'
            'DARK_MAC_GUEST_READ_SPAN_CACHE=0 disables only the tracked-span cache.\n'
            'DARK_MAC_EXTRA_METADATA_LEASES=0 disables the two additional metadata read leases.\n'
            'DARK_MAC_BATCH_GUEST_READS=0 disables the read leases and their cache together.\n'
            'DARK_MAC_FRAME_PRODUCER_QOS=0 disables the once-per-producer USER_INTERACTIVE request.\n'
            'Native BC textures, native reciprocal square root, query coalescing, and unused-depth\n'
            'omission remain opt-in. Native BC can change non-endpoint colors and alpha thresholds.\n\n'
            'The cached single-region read wrapper retains the generic path for ineligible reads.\n'
            'DARK_MAC_CACHED_FULL_READ_WRAPPER=0 explicitly disables it; see MACOS.md.\n\n'
            'The vertex constant arena remains experimental and off by default\n'
            '(DARK_METAL_VERTEX_CONSTANT_ARENA=0).\n\n'
            'Its uploaded-bank reuse option also defaults off and requires the arena\n'
            '(DARK_METAL_VERTEX_CONSTANT_ARENA_CACHE=0).\n\n'
            'The app declares Game Mode eligibility on supported macOS versions.\n'
            'Fullscreen is required; macOS decides activation. This is not a claim\n'
            'that Game Mode is active or that performance has increased.\n\n'
            'This development build is ad-hoc signed and is not notarized.\n'
            'See BUILD_MANIFEST.json for executable and source fingerprints.\n', encoding='utf-8')
        notices = payload / 'ThirdParty'
        notices.mkdir()
        codec = Path(cache.get('DARK_XMA_ROOT', str(build / 'deps/ffmpeg-darkxma')))
        licenses = {
            'audio-COPYING.LGPLv2.1': codec / 'COPYING.LGPLv2.1',
            'audio-LICENSE.md': codec / 'LICENSE.md',
            'audio-PROVENANCE.json': codec / 'PROVENANCE.json',
            'SIMDe-COPYING': root / 'refs/UnleashedRecomp/tools/XenonRecomp/thirdparty/simde/COPYING',
            'glslang-LICENSE.txt': Path(cache['glslang_SOURCE_DIR']) / 'LICENSE.txt',
            'SPIRV-Tools-LICENSE': Path(cache['spirv-tools_SOURCE_DIR']) / 'LICENSE',
            'SPIRV-Headers-LICENSE': Path(cache['SPIRV-Headers_SOURCE_DIR']) / 'LICENSE',
            'SPIRV-Cross-LICENSE': Path(cache['SPIRV-Cross_SOURCE_DIR']) / 'LICENSE',
        }
        for name, source in licenses.items():
            shutil.copy2(source, notices / name)
        manifest = {'kind': 'development', 'created_utc': created, 'commit': revision,
                    'build_type': cache.get('CMAKE_BUILD_TYPE', ''),
                    'working_tree_dirty': dirty, 'native_source_fingerprint': snapshot['fingerprint'],
                    'native_source_inputs': snapshot['inputs'], 'generated_native_assets': snapshot['generated_assets'],
                    'native_fingerprint_scope': 'Project native sources, asset generators/inputs, and generated native asset bytes; PPC is recorded separately.',
                    'app': info, 'ppc_aot': ppc,
                    'source': f'https://github.com/portingpete/The-Darkness-Recomp/tree/{revision}',
                    'shader_generator_sha256': {name: sha256(root / 'tools' / name) for name in (
                        'compile_vertex_template.py', 'compile_world_template.py', 'compile_world_fragment.py')},
                    'packager_sha256': sha256(Path(__file__)),
                    'sha256': {path.relative_to(payload).as_posix(): sha256(path)
                               for path in sorted(payload.rglob('*')) if path.is_file()}}
        (payload / 'BUILD_MANIFEST.json').write_text(json.dumps(manifest, indent=2, sort_keys=True) + '\n')
        publish = work / 'publish'
        publish.mkdir()
        archive = publish / 'DarkRecomp-macOS-arm64-development.zip'
        with zipfile.ZipFile(archive, 'x', zipfile.ZIP_DEFLATED, compresslevel=6) as bundle:
            for path in sorted(payload.rglob('*')):
                bundle.write(path, path.relative_to(payload).as_posix())
        with zipfile.ZipFile(archive) as bundle:
            if bundle.testzip() is not None:
                raise RuntimeError('ZIP integrity check failed')
        archive.with_suffix('.zip.sha256').write_text(f'{sha256(archive)}  {archive.name}\n')
        if (source_snapshot(root, build) != snapshot or verify_app(original) != info or
                ppc_snapshot(root, build, cache) != ppc):
            raise ValueError('Source or app changed during packaging')
        # Publish ZIP and checksum together by renaming their containing directory.
        os.rename(publish, release)
    return release / archive.name


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, default=ROOT / 'build_macos')
    parser.add_argument('--output-dir', type=Path)
    parser.add_argument('--jobs', type=int, default=4)
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error('--jobs must be positive')
    build = args.build_dir.resolve()
    print(package(ROOT, build, (args.output_dir or build / 'packages').resolve(), args.jobs))


if __name__ == '__main__':
    main()
