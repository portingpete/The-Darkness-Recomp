#!/bin/bash
set -euo pipefail
project_root="$(cd "$(dirname "$0")" && pwd)"
executable="$project_root/build_macos/DarkRecomp.app/Contents/MacOS/DarkRecomp"
if [[ ! -x "$executable" ]]; then
    echo "Build the native Apple Silicon app first: tools/build_macos.sh" >&2
    exit 1
fi
exec "$executable" --game-dir "$project_root/Darkness" "$@"
