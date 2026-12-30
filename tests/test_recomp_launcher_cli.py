"""Check the Windows command line emitted by the shipping RecompLauncher profile.

--help comes last, so the executable must consume the profile arguments first.
No dump, title execution, window creation or existing profile is needed.
"""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def check(executable: Path, profile: Path) -> None:
    data = json.loads(profile.read_text(encoding='utf-8'))
    flags = [setting['choices'] for setting in data['settings'] if setting.get('in') == 'args']
    if not flags or not all(flags):
        raise ValueError('Expected launcher argument choices')
    with tempfile.TemporaryDirectory(prefix='dark launcher & cli ') as folder:
        root = Path(folder)
        game = root / 'Juegos • The Darkness'
        game.mkdir()
        user = root / 'recompdata'
        user.mkdir()
        env = {key: value for key, value in os.environ.items()
               if not key.upper().startswith(('DARK_', 'RECOMPLAUNCHER', 'RL_'))}
        env.update(RECOMPLAUNCHER='1', RECOMPLAUNCHER_DATA=str(user),
                   USERPROFILE=folder, LOCALAPPDATA=folder, APPDATA=folder, HOME=folder,
                   TMP=folder, TEMP=folder)
        start = [str(game) if arg == '{input:game}' else arg for arg in data['start']['args']]
        if start != ['--game-dir', str(game)]:
            raise ValueError(f'Unexpected game option {start!r}')

        def run(args: list[str], expected: int) -> None:
            result = subprocess.run([executable, *args, '--help'], env=env, cwd=root,
                                    capture_output=True, timeout=15)
            output = result.stdout + result.stderr
            if result.returncode != expected or (not expected and b'Usage: DarkRecomp' not in output):
                raise AssertionError(f'{args!r} returned {result.returncode} with {output[:500]!r}')

        run(start, 0)
        prepare = [str(game) if arg == '{input:game}' else arg for arg in data['prepare']['args']]
        if prepare != ['--prepare', *start]:
            raise ValueError(f'Unexpected setup arguments {prepare!r}')
        run(prepare, 0)
        # Each run combines one choice from every argument-backed setting.
        for index in range(max(map(len, flags))):
            arguments = [arg for choices in flags for arg in choices[index % len(choices)]['args']]
            run(start + arguments, 0)
        run(['--setup', '--rom', str(game / 'default.xex'), '--build-dir', str(user)], 0)
        run(['--game', str(game), '--user-data-dir', str(user), '--fullscreen'], 0)
        for flag, value in [('--gpu', 'unknown'), ('--controller', 'bad'),
                            ('--shader-workers', '4'), ('--texture-storage', 'bad'),
                            ('--frame-queue', 'bad'), ('--frame-queue', ''),
                            ('--app-poll', 'bad'), ('--mouse-smoothing', 'maybe')]:
            run(start + [flag, value], 1)
        if any(game.iterdir()) or any(user.iterdir()):
            raise AssertionError('Parsing launcher options changed the dump or user profile')
    print(f'Checked {sum(map(len, flags))} choices from {len(flags)} launcher settings.')


if __name__ == '__main__':
    check(Path(sys.argv[1]).resolve(strict=True), Path(sys.argv[2]).resolve(strict=True))
