#!/usr/bin/env bash
# Launch the complete Windows release on Linux through UMU and Proton.
set -euo pipefail

usage() {
    cat <<'EOF'
Usage: ./Launch.sh [play|mute|check|help] [extra game arguments...]
  play (default)  Play with sound through UMU and Proton.
  mute            Play without sound.
  check           Check the release and UMU without launching or downloading.

Install umu-run using https://github.com/Open-Wine-Components/umu-launcher
or add build_native/Release/DarkRecomp.exe to Steam and select Proton.
See STEAM_DECK.md. WINEPREFIX, GAMEID and PROTONPATH overrides are respected.
Use --game-dir DIR or --rom PATH/TO/default.xex for an external extracted dump.
--audio-pack DIR, --video-pack DIR and --texture-pack DIR select optional mods.
--user-data-dir PATH selects the game's data folder on an ordinary Wine drive.
For an AppImage or AppRun use --install-dir DIR to place the whole install.
EOF
}

mode=play
case "${1:-}" in
    play|mute|check) mode=$1; shift ;;
    help|--help|-h) usage; exit 0 ;;
esac

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
game="$root/Darkness"
args=()
custom_profile=0
while (( $# )); do
    case "$1" in
        --rom|--game-dir|--user-data-dir|--build-dir|--audio-pack|--video-pack|--texture-pack|--dump-textures)
            if (( $# < 2 )) || [[ -z $2 || $2 == --* ]]; then
                printf 'Missing path for %s\n' "$1" >&2
                exit 1
            fi
            path=$2
            if [[ $1 == --build-dir || $1 == --user-data-dir ]]; then custom_profile=1; fi
            host_path=$path
            # Keep Wine arguments intact and validate them through their drive mapping.
            if [[ $path =~ ^[A-Za-z]: || $path == \\\\* ]]; then
                host_path=''
                if [[ $path =~ ^([A-Za-z]):[\\/] ]]; then
                    drive=${BASH_REMATCH[1],,}
                    mount="${WINEPREFIX:-$root/proton}/dosdevices/$drive:"
                    if [[ $drive == z && ! -d $mount ]]; then mount=/; fi
                    if [[ -d $mount ]]; then
                        tail=${path:3}
                        host_path="${mount%/}/${tail//\\//}"
                    fi
                fi
            else
                [[ $path == /* ]] || path="$PWD/$path"
                host_path=$path
                path="Z:${path//\//\\}"
            fi
            if [[ $1 == --rom || $1 == --game-dir ]]; then
                game=$host_path
                if [[ $mode == check && -z $game ]]; then
                    printf 'Cannot check this Wine path from Linux: %s\n' "$path" >&2; exit 1
                fi
                if [[ $1 == --rom && -n $game ]]; then
                    name=${game##*/}
                    if [[ ${name,,} != default.xex || ! -s $game ]]; then
                        printf 'Expected an extracted default.xex: %s\n' "$game" >&2; exit 1
                    fi
                    game=${game%/*}
                fi
            fi
            args+=("$1" "$path")
            shift 2 ;;
        *) args+=("$1"); shift ;;
    esac
done
cd -- "$root"
binary_dir="$root/build_native/Release"
binary="$binary_dir/DarkRecomp.exe"
shopt -s nocasematch
missing=0
for file in DarkRecomp.exe \
    avcodec-darkxma-62.dll avutil-darkxma-60.dll libwinpthread-1.dll \
    msvcp140.dll vcruntime140.dll vcruntime140_1.dll \
    CubeWnd.pc.xcr GameContext_Create.pc.xdf; do
    found=0
    # Windows release DLL names can retain mixed casing. Wine resolves them
    # case-insensitively even when the extracted folder is on Linux ext4.
    for candidate in "$binary_dir"/*; do
        if [[ -f "$candidate" && -s "$candidate" && ${candidate##*/} == "$file" ]]; then
            found=1
            [[ $file == DarkRecomp.exe ]] && binary=$candidate
            break
        fi
    done
    if (( ! found )); then
        printf 'Missing release file: %s\n' "$binary_dir/$file" >&2
        missing=1
    fi
done
if [[ -n $game ]]; then
    for required in default.xex Content System; do
        found=0
        for entry in "$game"/*; do
            [[ ${entry##*/} == "$required" ]] || continue
            if [[ $required == default.xex ]]; then
                [[ -f $entry && -s $entry ]] && found=1
            else
                [[ -d $entry ]] && found=1
            fi
            (( found )) && break
        done
        if (( ! found )); then
            printf 'Missing game file or folder: %s/%s\n' "$game" "$required" >&2
            missing=1
        fi
    done
fi
if (( missing )); then
    printf 'Extract the entire Windows release ZIP and copy your own complete game dump into Darkness. See START_HERE.txt.\n' >&2
    exit 1
fi
if ! command -v umu-run >/dev/null 2>&1; then
    printf 'umu-run was not found. Install UMU from https://github.com/Open-Wine-Components/umu-launcher\n' >&2
    printf 'Alternatively, add build_native/Release/DarkRecomp.exe to Steam and select Proton. See STEAM_DECK.md.\n' >&2
    exit 1
fi

if [[ $mode == check ]]; then
    printf 'Setup looks ready. ./Launch.sh starts the Proton test with sound.\n'
    exit 0
fi

export WINEPREFIX="${WINEPREFIX:-$root/proton}"
export XDG_DATA_HOME="${DARKRECOMP_RUNTIME_DATA:-$root/linux-data}"
export XDG_CACHE_HOME="${DARKRECOMP_RUNTIME_CACHE:-$root/linux-cache}"
# UMU otherwise uses the host Steam data directory when called from Flatpak.
export UMU_FOLDERS_PATH="${UMU_FOLDERS_PATH:-$XDG_DATA_HOME}"
export GAMEID="${GAMEID:-umu-default}"
export PROTONPATH="${PROTONPATH:-UMU-Proton}"
if [[ $mode == mute ]]; then args=(--mute "${args[@]}"); fi
# Wine can expose host mounts on Z: as reparse points. Use the ordinary C:
# drive in the portable prefix for a new external-dump profile.
if (( ! custom_profile )) && [[ -n $game && ! $game -ef "$root/Darkness" ]]; then
    parent=$(dirname -- "$game")
    if [[ ! -f $parent/DarkRecomp.settings.ini && ! -f $parent/saves/achievements.dat &&
          ! -d $parent/saves/00000001_DEFAULT ]]; then
        args=(--user-data-dir 'C:\DarkRecompData' "${args[@]}")
    fi
fi
exec umu-run "$binary" "${args[@]}"
