"""Regenerate native assets in isolation and verify or publish exact bytes."""
from pathlib import Path
import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
import zlib

from update_native_stamp import ASSET_GROUPS, asset_inputs, file_hash


def generate(root: Path, stage: Path, deployment: str, groups=ASSET_GROUPS) -> None:
    tools, game = root / 'tools', root / 'Darkness'
    shaders, assets = stage / 'native_shaders', stage / 'native_assets'
    def run(name, *arguments):
        result = subprocess.run([sys.executable, str(tools / name), *map(str, arguments)],
                                capture_output=True, text=True)
        if result.returncode:
            raise RuntimeError(f'{name} failed:\n{result.stdout}{result.stderr}')
    if 'shaders' in groups:
        for script in ('compile_vertex_template.py', 'compile_world_template.py', 'compile_world_fragment.py'):
            extra = ('--metal-native-ops', '--metal-precise-masks') if script == 'compile_world_fragment.py' else ()
            run(script, '--game-dir', game, '--output-dir', shaders, *extra)
    if 'menu_text' in groups:
        run('compile_native_menu_text.py', '--catalog', root / 'assets/localization/native_menu_ru.json',
            '--subtitle-catalog', root / 'assets/localization/subtitle_menu.json',
            '--output', assets / 'native_menu_text.generated.h')
    if 'video_menu' in groups:
        run('compile_video_menu.py', '--no-power-ring', '--source', game / 'Content/Gui/CubeWnd.xcr',
            '--output', assets / 'CubeWnd.pc.xcr', '--russian-output', assets / 'CubeWnd.pc.ru.xcr',
            '--russian-catalog', root / 'assets/localization/native_menu_ru.json',
            '--archive-source', game / 'Content/Xdf/GameContext_Create.XDF',
            '--archive-output', assets / 'GameContext_Create.pc.xdf')
    if 'icon' in groups:
        run('make_macos_icon.py', root / 'assets/windows/darkrecomp.ico', assets / 'darkrecomp.icns')
    if 'info' in groups:
        text = (root / 'app/macos/Info.plist.in').read_text()
        for key, value in {'MACOSX_BUNDLE_EXECUTABLE_NAME': 'DarkRecomp',
                           'CMAKE_OSX_DEPLOYMENT_TARGET': deployment}.items():
            text = text.replace('${' + key + '}', value)
        if re.search(r'\$\{[^}]+\}', text):
            raise ValueError('Unrecognized Info.plist template variable')
        path = stage / 'DarkRecomp.app/Contents/Info.plist'
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding='utf-8', newline='\n')


def publish(path: Path, data: bytes) -> bool:
    if path.is_file() and path.read_bytes() == data:
        return False
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as temporary:
        temporary.write(data)
        name = Path(temporary.name)
    try:
        name.chmod(0o644)
        os.replace(name, path)
    finally:
        name.unlink(missing_ok=True)
    return True


def synchronize(root: Path, build: Path, deployment='14.0', verify=False, groups=ASSET_GROUPS) -> dict:
    root, build = root.resolve(), build.resolve()
    before = {name: file_hash(path) for name, path in asset_inputs(root, groups, required=True).items()}
    with tempfile.TemporaryDirectory(prefix='dark-native-assets-') as temporary:
        stage = Path(temporary)
        generate(root, stage, deployment, groups)
        generated = {path.relative_to(stage).as_posix(): path for path in stage.rglob('*') if path.is_file()}
        outputs = {name: file_hash(path) for name, path in sorted(generated.items())}
        after = {name: file_hash(path) for name, path in asset_inputs(root, groups, required=True).items()}
        if before != after:
            raise ValueError('Native asset inputs changed during generation')
        manifest = {'format': 1, 'groups': list(groups), 'inputs': before, 'outputs': outputs,
                    'options': {'deployment': deployment, 'metal_native_ops': True,
                                'metal_precise_masks': True, 'python': list(sys.version_info[:3]),
                                'zlib': zlib.ZLIB_RUNTIME_VERSION}}
        for name, source in generated.items():
            destination = build / name
            if verify:
                if not destination.is_file() or destination.read_bytes() != source.read_bytes():
                    raise ValueError(f'Generated native output is stale: {name}')
            else:
                publish(destination, source.read_bytes())
        path = build / 'native_assets.manifest.json'
        data = (json.dumps(manifest, sort_keys=True, indent=2) + '\n').encode()
        if verify:
            if not path.is_file() or json.loads(path.read_text()) != manifest:
                raise ValueError('Native asset manifest differs from fresh generation')
        else:
            publish(path, data)
    return manifest


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root', type=Path, required=True)
    parser.add_argument('--build', type=Path, required=True)
    parser.add_argument('--deployment', default='14.0')
    parser.add_argument('--verify', action='store_true')
    args = parser.parse_args()
    result = synchronize(args.root, args.build, args.deployment, args.verify)
    print(f'Native assets: {len(result["inputs"])} content-verified inputs; {len(result["outputs"])} outputs.')
