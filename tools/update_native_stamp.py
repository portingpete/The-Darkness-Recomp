"""Invalidate native objects when source contents change, regardless of timestamps."""
from pathlib import Path
import argparse
import hashlib
import json
import os
import tempfile

EXTENSIONS = {'.c', '.cpp', '.h', '.hpp', '.inl', '.hlsl', '.mm', '.m', '.metal', '.cmake', '.in'}
ASSET_GROUPS = ('shaders', 'menu_text', 'video_menu', 'icon', 'info')
ASSET_INPUTS = {
    'shaders': ('tools/compile_vertex_template.py', 'tools/compile_world_template.py',
                'tools/compile_world_fragment.py'),
    'menu_text': ('tools/compile_native_menu_text.py', 'assets/localization/native_menu_ru.json',
                  'assets/localization/subtitle_menu.json'),
    'video_menu': ('tools/compile_video_menu.py', 'tools/compile_native_menu_text.py',
                   'assets/localization/native_menu_ru.json', 'Darkness/Content/Gui/CubeWnd.xcr',
                   'Darkness/Content/Xdf/GameContext_Create.XDF'),
    'icon': ('tools/make_macos_icon.py', 'assets/windows/darkrecomp.ico'),
    'info': ('app/macos/Info.plist.in',),
}


def asset_inputs(root: Path, groups=ASSET_GROUPS, required=False) -> dict[str, Path]:
    names = {'tools/update_native_stamp.py', 'tools/verify_native_assets.py'}
    for group in groups:
        names.update(ASSET_INPUTS[group])
    if 'shaders' in groups:
        for directory in ('Darkness/System/Gl', 'Darkness/System/Xenon'):
            folder = root / directory
            if required and not folder.is_dir():
                raise FileNotFoundError(f'Missing original shader directory: {folder}')
            names.update(path.relative_to(root).as_posix() for path in folder.rglob('*') if path.is_file())
    if required:
        for name in names:
            if not (root / name).is_file():
                raise FileNotFoundError(f'Missing native asset input: {root / name}')
    return {name: root / name for name in sorted(names) if (root / name).is_file()}


def file_hash(path: Path) -> str:
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def verified_assets(root: Path, manifest_path: Path) -> dict:
    manifest = json.loads(manifest_path.read_text())
    if manifest.get('groups') != list(ASSET_GROUPS):
        raise ValueError('Native asset manifest does not cover every required group')
    expected = {name: file_hash(path) for name, path in asset_inputs(root, required=True).items()}
    if manifest.get('inputs') != expected:
        raise ValueError('Native asset generator/input content differs from the verified manifest')
    for name, expected_hash in manifest['outputs'].items():
        relative = Path(name)
        if relative.is_absolute() or '..' in relative.parts:
            raise ValueError('Native asset manifest contains an invalid output path')
        if file_hash(manifest_path.parent / relative) != expected_hash:
            raise ValueError(f'Generated native output changed: {name}')
    return manifest


def snapshot(root: Path, assets_manifest: Path | None = None) -> dict:
    root = root.resolve()
    tool = Path(__file__).resolve()
    sources = {'CMakeLists.txt': root / 'CMakeLists.txt',
               '@stamp-tool': tool,
               '@stamp-module': tool.parent.parent / 'cmake/NativeCompilationStamp.cmake'}
    pgo_tool = root / 'tools/profile_macos.py'
    if pgo_tool.is_file():
        sources['tools/profile_macos.py'] = pgo_tool
    for directory in ('app', 'renderer', 'runtime/native', 'platform', 'cmake', 'tests'):
        for path in (root / directory).rglob('*'):
            if path.is_file() and path.suffix.lower() in EXTENSIONS:
                sources[path.relative_to(root).as_posix()] = path
    for directory in ('runtime/movement', 'runtime/dualsense', 'runtime/xdf', 'runtime/recomp_launcher', 'renderer/rust_resource_wait'):
        crate = root / directory
        for path in (*crate.joinpath('src').rglob('*.rs'), crate / 'Cargo.toml', crate / 'Cargo.lock'):
            if path.is_file():
                sources[path.relative_to(root).as_posix()] = path
    if (root / 'runtime/dualsense/Cargo.toml').is_file():
        sources['@dualsense-build-tool'] = tool.parent / 'build_dualsense.py'
    if (root / 'runtime/dualsense/Cargo.toml').is_file() or (root / 'runtime/xdf/Cargo.toml').is_file():
        sources['@rust-static-build-tool'] = tool.parent / 'build_rust_static.py'
    sources.update(asset_inputs(root))
    hashes = {name: file_hash(path) for name, path in sorted(sources.items())}
    contents = {'inputs': hashes}
    if assets_manifest is not None:
        contents['generated_assets'] = verified_assets(root, assets_manifest)
    fingerprint = hashlib.sha256(json.dumps(contents, sort_keys=True).encode()).hexdigest()
    return {'fingerprint': fingerprint, **contents}


def update(root: Path, output: Path, assets_manifest: Path | None = None) -> bool:
    state = snapshot(root, assets_manifest)
    fingerprint = state['fingerprint']
    header = ('#pragma once\n'
              f'#define DARK_NATIVE_INPUT_FINGERPRINT "{fingerprint}"\n'
              '#if defined(_MSC_VER)\n'
              f'#pragma detect_mismatch("DarkNativeInputs", "{fingerprint}")\n'
              '#endif\n').encode()
    manifest = (json.dumps(state, indent=2) + '\n').encode()
    output.parent.mkdir(parents=True, exist_ok=True)

    def publish(path: Path, contents: bytes) -> bool:
        if path.is_file() and path.read_bytes() == contents:
            return False
        # Atomic replacement leaves readers with either complete revision.
        with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as temporary:
            temporary.write(contents)
            temporary_path = Path(temporary.name)
        try:
            os.replace(temporary_path, path)
        finally:
            temporary_path.unlink(missing_ok=True)
        return True

    changed = publish(output, header)
    publish(output.with_suffix('.json'), manifest)
    print(f'Native inputs {fingerprint}: {len(state["inputs"])} files, '
          f'{"recompile required" if changed else "unchanged"}.')
    return changed


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--assets-manifest', type=Path)
    args = parser.parse_args()
    update(args.root, args.output, args.assets_manifest)
