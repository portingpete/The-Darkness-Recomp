"""Build a Windows Rust library with content-based root-crate invalidation."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main(crate_name=None):
    parser = argparse.ArgumentParser()
    parser.add_argument('--root', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--cargo', required=True)
    if crate_name is None:
        parser.add_argument('--crate', choices=('dualsense', 'xdf'), required=True)
    args = parser.parse_args()
    name = crate_name or args.crate
    root = args.root.resolve()
    crate = root / 'runtime' / name
    output = args.output.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    inputs = [crate / 'Cargo.toml', crate / 'Cargo.lock', Path(__file__).resolve(),
              *sorted((crate / 'src').rglob('*.rs'))]
    if name == 'dualsense':
        inputs.append(root / 'tools' / 'build_dualsense.py')
    hashes = {str(path.relative_to(root)): sha256(path) for path in inputs}
    digest = hashlib.sha256(json.dumps(hashes, sort_keys=True).encode()).hexdigest()

    # A restored mtime can fool Cargo. Key only the root invocation on the
    # content, so the dependency cache is still useful on the next build.
    target = 'x86_64-pc-windows-msvc'
    target_dir = output.parent / 'cargo'
    subprocess.run([args.cargo, 'rustc', '--manifest-path', str(crate / 'Cargo.toml'),
                    '--locked', '--lib', '--release', '--target', target,
                    '--target-dir', str(target_dir), '--', '--cfg',
                    f'dark_{name}_source="{digest}"'], check=True)
    library = target_dir / target / 'release' / f'dark_{name}.lib'
    if not output.is_file() or sha256(output) != sha256(library):
        with tempfile.NamedTemporaryFile(dir=output.parent, delete=False) as stream:
            temporary = Path(stream.name)
        try:
            shutil.copyfile(library, temporary)
            os.replace(temporary, output)
        finally:
            temporary.unlink(missing_ok=True)
    (output.parent / 'inputs.json').write_text(
        json.dumps({'fingerprint': digest, 'inputs': hashes}, indent=2) + '\n')


if __name__ == '__main__':
    main()
