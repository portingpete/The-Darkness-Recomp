"""Exercise RecompLauncher preparation with an owned, read-only extracted dump.

All generated data stays under a new temporary folder. Nothing in this test
connects to a launcher session, starts the guest or supplies an achievement.
"""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def check(executable: Path, manifest: Path, dump: Path) -> None:
    step = json.loads(manifest.read_text(encoding='utf-8'))['prepare']
    if step['args'] != ['--prepare', '--game-dir', '{input:game}']:
        raise ValueError(f'Unexpected preparation arguments {step["args"]!r}')

    with tempfile.TemporaryDirectory(prefix='dark launcher setup & ') as folder:
        root = Path(folder)
        profile = root / 'recompdata • test'
        profile.mkdir()
        env = {key: value for key, value in os.environ.items()
               if not key.upper().startswith(('DARK_', 'RECOMPLAUNCHER', 'RL_'))}
        env.update(RECOMPLAUNCHER='1', USERPROFILE=folder, LOCALAPPDATA=folder, APPDATA=folder,
                   HOME=folder, TMP=folder, TEMP=folder)

        def run(game: Path, expected: int, fragment: bytes, *extra: str, managed=True) -> None:
            args = [str(game) if arg == '{input:game}' else arg for arg in step['args']]
            variables = env.copy()
            if managed:
                variables['RECOMPLAUNCHER_DATA'] = str(profile)
            result = subprocess.run([executable, *args, *extra], env=variables, cwd=root,
                                    capture_output=True, timeout=20)
            output = result.stdout + result.stderr
            if (result.returncode != expected or fragment not in output or
                    b'[UserData]' in output or b'[RecompLauncher] Achievement reporting active' in output):
                raise AssertionError(f'{args!r} returned {result.returncode} with {output[:500]!r}')
            if (b'wrong-input game ' in result.stdout) != (game == incomplete):
                raise AssertionError(f'Incorrect replacement prompt for {game!r}')

        incomplete = root / 'synthetic dump'
        incomplete.mkdir()
        run(incomplete, 1, b'Content and System')
        (incomplete / 'Content').mkdir()
        (incomplete / 'System').mkdir()
        (incomplete / 'default.xex').write_bytes(b'unsupported fixture' * 4)
        run(incomplete, 1, b'Received SHA256:')
        run(dump, 1, b'--user-data-dir or RECOMPLAUNCHER_DATA', managed=False)
        run(dump, 1, b'Omit --setup', '--setup')
        if any(profile.iterdir()):
            raise AssertionError('Rejected setup changed the profile')

        run(dump, 0, b'progress 1 Verified')
        progress = profile / 'achievements/545407EE.toml'
        receipt = profile / '.1414793198.1'
        if step.get('done') != ['{data}/' + receipt.name]:
            raise AssertionError('Setup completion must track the receipt')
        marker = b'# DarkRecomp achievement export\n'
        confirmed = b'DarkRecomp 545407EE setup 1\n'
        if (progress.read_bytes() != marker or receipt.read_bytes() != confirmed or
                set(profile.rglob('*')) != {progress.parent, progress, receipt}):
            raise AssertionError('Expected only a watcher file and a setup receipt')
        os.utime(receipt, (1600000000, 1600000000))
        original_time = receipt.stat().st_mtime_ns
        for data in (marker, marker + b'# existing progress\n', b'unrelated file\n'):
            progress.write_bytes(data)
            # Make even a rewrite with identical bytes detectable.
            os.utime(progress, (1600000000, 1600000000))
            stamp = progress.stat().st_mtime_ns
            run(dump, 0, b'progress 1 Verified')
            if progress.read_bytes() != data or progress.stat().st_mtime_ns != stamp:
                raise AssertionError('Repeated setup replaced the existing file')

        other = root / 'CLI selected'
        run(dump, 0, b'progress 1 Verified', '--user-data-dir', str(other))
        if (other / 'achievements/545407EE.toml').read_bytes() != marker:
            raise AssertionError('Explicit profile was ignored')
        if progress.read_bytes() != data or progress.stat().st_mtime_ns != stamp:
            raise AssertionError('Profile override still wrote into managed data')

        if receipt.stat().st_mtime_ns != original_time or (other / receipt.name).read_bytes() != confirmed:
            raise AssertionError('The receipt must stay in its own profile')
        receipt.rename(root / 'previous receipt')
        run(dump, 0, b'progress 1 Verified')
        if receipt.read_bytes() != confirmed or progress.read_bytes() != data or progress.stat().st_mtime_ns != stamp:
            raise AssertionError('Replacing a missing receipt changed the export')

        # Manually running setup again can recreate an absent export.
        kept = root / 'previous export.toml'
        progress.rename(kept)
        run(dump, 0, b'progress 1 Verified')
        if progress.read_bytes() != marker or kept.read_bytes() != data:
            raise AssertionError('Setup did not restore only the missing export')

        blocked = root / 'blocked'
        blocked.mkdir()
        (blocked / 'achievements').write_bytes(b'keep')
        run(dump, 1, b'ordinary path', '--user-data-dir', str(blocked))
        if (blocked / receipt.name).exists():
            raise AssertionError('Failed setup left a completion receipt')
        if (blocked / 'achievements').read_bytes() != b'keep':
            raise AssertionError('Unusable destination was changed')
    print('Verified headless setup, revision rejection, profile selection and progress preservation.')


if __name__ == '__main__':
    check(*(Path(arg).resolve(strict=True) for arg in sys.argv[1:]))
