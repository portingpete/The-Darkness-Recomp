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
--game accepts either form. --user-data-dir overrides RECOMPLAUNCHER_DATA.
--audio-pack DIR, --video-pack DIR and --texture-pack DIR select optional mods.
--user-data-dir PATH selects the game's data folder on an ordinary Wine drive.
--installed-profile uses existing saves in the installed release with --game-dir.
For an AppImage or AppRun use --install-dir DIR to place the whole install.
EOF
}

mode=play
case "${1:-}" in
    play|mute|check) mode=$1; shift ;;
    help|--help|-h) usage; exit 0 ;;
esac

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
runtime_root=$root
if [[ ${RECOMPLAUNCHER_DATA:-} == /* ]]; then
    runtime_root="${RECOMPLAUNCHER_DATA%/}/linux-install"
    # Before UMU can create a prefix, check each existing component in order.
    prefix=''
    tail=${runtime_root#/}
    while [[ -n $tail ]]; do
        part=${tail%%/*}
        prefix="$prefix/$part"
        if [[ $part == .. || -L $prefix ]]; then
            printf 'Choose a direct Linux directory for RECOMPLAUNCHER_DATA: %s\n' "$prefix" >&2
            exit 1
        fi
        [[ $tail == */* ]] || break
        tail=${tail#*/}
    done
fi
check_runtime_dir() {
    if [[ -L $1 || ( -e $1 && ! -d $1 ) ]]; then
        printf 'Expected an ordinary runtime directory: %s\n' "$1" >&2
        exit 1
    fi
}
check_runtime_dir "$runtime_root"
[[ -n ${WINEPREFIX:-} ]] || check_runtime_dir "$runtime_root/proton"
[[ -n ${DARKRECOMP_RUNTIME_DATA:-} ]] || check_runtime_dir "$runtime_root/linux-data"
[[ -n ${DARKRECOMP_RUNTIME_CACHE:-} ]] || check_runtime_dir "$runtime_root/linux-cache"
if [[ -z ${UMU_FOLDERS_PATH:-} && -z ${DARKRECOMP_RUNTIME_DATA:-} ]]; then
    check_runtime_dir "$runtime_root/linux-data/umu"
fi
export WINEPREFIX="${WINEPREFIX:-$runtime_root/proton}"

# Windows removes dot components before resolving drive mounts and symlinks.
normalize_rooted_path() {
    local tail=${1#/} part
    rooted_path=''
    while [[ -n $tail ]]; do
        part=${tail%%/*}
        case "$part" in
            ''|.) ;;
            ..) rooted_path=${rooted_path%/*} ;;
            *) rooted_path+=/$part ;;
        esac
        [[ $tail == */* ]] || break
        tail=${tail#*/}
    done
    rooted_path=${rooted_path:-/}
}

# Translate for read-only checks. Keep the original Windows spelling in argv.
host_path_for() {
    local path=$1 drive mount tail rooted_path
    host_path=''
    if [[ $path =~ ^([A-Za-z]):[\\/] ]]; then
        drive=${BASH_REMATCH[1],,}
        mount="$WINEPREFIX/dosdevices/$drive:"
        if [[ ! -L $mount && ! -e $mount ]]; then
            case "$drive" in
                z) mount=/ ;;
                c) mount="$WINEPREFIX/drive_c" ;;
            esac
        fi
        if [[ -d $mount ]]; then
            if [[ -L $mount ]]; then
                mount=$(cd -P -- "$mount" && pwd -P) || return 0
            fi
            tail=${path:3}
            normalize_rooted_path "${tail//\\//}"
            host_path="${mount%/}$rooted_path"
        fi
    elif [[ $path == /* ]]; then
        host_path=$path
    fi
}

game="$root/Darkness"
args=()
custom_profile=0
explicit_game=0
setup=0
prepare=0
profile_dir="$root/build_native/Release"
profile_reference="Z:$profile_dir"
while (( $# )); do
    case "$1" in
        --setup) setup=1; args+=("$1"); shift ;;
        --prepare) prepare=1; args+=("$1"); shift ;;
        --installed-profile) custom_profile=1; args+=("$1"); shift ;;
        --rom|--game-dir|--game|--user-data-dir|--build-dir|--audio-pack|--video-pack|--texture-pack|--dump-textures|--preview-frame|--trace-renderer|--frame-timeline|--test-input|--test-quit-file)
            if (( $# < 2 )) || [[ -z $2 || $2 == --* ]]; then
                printf 'Missing path for %s\n' "$1" >&2
                exit 1
            fi
            path=$2
            if [[ $path =~ ^[A-Za-z]: || $path == \\\\* ]]; then
                host_path_for "$path"
            else
                [[ $path == /* ]] || path="$PWD/$path"
                path="Z:${path//\//\\}"
                host_path_for "$path"
            fi
            if [[ $1 == --build-dir || $1 == --user-data-dir ]]; then
                custom_profile=1
                profile_dir=$host_path
                profile_reference=$path
            elif [[ $1 == --rom || $1 == --game-dir || $1 == --game ]]; then
                if (( explicit_game )); then
                    printf 'Select the game once with --game-dir, --game or --rom.\n' >&2
                    exit 1
                fi
                explicit_game=1
                game=$host_path
                if [[ $mode == check && -z $game ]]; then
                    printf 'Cannot check this Wine path from Linux: %s\n' "$path" >&2; exit 1
                fi
                if [[ -n $game && ( $1 == --rom || ( $1 == --game && -f $game ) ) ]]; then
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
if (( ! custom_profile )) && [[ -n ${RECOMPLAUNCHER_DATA:-} ]]; then
    profile=$RECOMPLAUNCHER_DATA
    if [[ $profile == /* ]]; then
        profile="Z:${profile//\//\\}"
    elif [[ ! $profile =~ ^[A-Za-z]:[\\/] ]]; then
        printf 'RECOMPLAUNCHER_DATA must be an absolute directory.\n' >&2
        exit 1
    fi
    host_path_for "$profile"
    profile_dir=$host_path
    profile_reference=$profile
    args=(--user-data-dir "$profile" "${args[@]}")
    custom_profile=1
fi
cd -- "$root"
binary_dir="$root/build_native/Release"
binary="$binary_dir/DarkRecomp.exe"
shopt -s nocasematch
check_dump() {
    local required entry found complete=0
    for required in default.xex Content System; do
        found=0
        for entry in "$1"/*; do
            [[ ${entry##*/} == "$required" ]] || continue
            if [[ ${2:-} == ordinary && -L $entry ]]; then return 1; fi
            if [[ $required == default.xex ]]; then
                [[ -f $entry && -s $entry ]] && found=1
            else
                [[ -d $entry ]] && found=1
            fi
            (( found )) && break
        done
        if (( ! found )); then
            printf 'Missing game file or folder: %s/%s\n' "$1" "$required" >&2
            complete=1
        fi
    done
    return "$complete"
}
has_game_profile() {
    [[ -f $1/DarkRecomp.settings.ini || -f $1/saves/achievements.dat ||
       -d $1/saves/00000001_DEFAULT ]]
}
profile_has_no_marker_links() {
    local root=$1 entry
    for entry in "$root" "$root/DarkRecomp.dump-path" "$root/DarkRecomp.settings.ini" \
                 "$root/saves" "$root/saves/achievements.dat" "$root/saves/00000001_DEFAULT"; do
        [[ ! -L $entry ]] || return 1
    done
}
has_selection_file() {
    [[ ! -L $1 && -f $1 && -s $1 ]]
}
remembered_game_host_path() {
    local selection=$1 reference=${2//\\//} saved='' size
    local LC_ALL=C
    has_selection_file "$selection" || return 1
    [[ -r $selection ]] || return 2
    host_path_for "$reference"
    [[ -n $host_path ]] && resolve_remembered_directory && [[ $host_path -ef ${selection%/*} ]] || return 2
    size=$(stat -c %s -- "$selection") || return 2
    (( size <= 131072 )) || return 1
    # Native reads only the first line. A NUL terminator is invalid on that
    # line, but bytes after the newline do not take part in the selection.
    if IFS= read -r -d '' -n 131073 saved < "$selection"; then
        [[ $saved == *$'\n'* ]] || return 1
    fi
    (( ${#saved} <= 131072 )) || return 1
    saved=${saved%%$'\n'*}
    saved=${saved%$'\r'}
    [[ -n $saved ]] || return 1
    saved=${saved//\\//}
    case "$saved" in
        [A-Za-z]:/*) ;;
        [A-Za-z]:*|//*) return 1 ;;
        /*) saved="${reference:0:2}$saved" ;;
        *) saved="$reference/$saved" ;;
    esac
    host_path_for "$saved"
    [[ -n $host_path ]]
}
resolve_remembered_directory() {
    [[ -d $host_path ]] && return 0
    # Wine can open a case-variant spelling. Look for it only when an exact
    # path failed, and do not choose between ambiguous directory entries.
    local tail=${host_path#/} parent='' part entry match
    while [[ -n $tail ]]; do
        part=${tail%%/*}
        if [[ -d $parent/$part ]]; then
            parent+=/$part
        else
            [[ -r ${parent:-/} && -x ${parent:-/} ]] || return 2
            match=''
            for entry in "$parent"/* "$parent"/.[!.]* "$parent"/..?*; do
                [[ -d $entry && ${entry##*/} == "$part" ]] || continue
                [[ -z $match ]] || return 2
                match=$entry
            done
            [[ -n $match ]] || return 1
            parent=$match
        fi
        [[ $tail == */* ]] || break
        tail=${tail#*/}
    done
    host_path=$parent
}
remembered_game_is_usable() {
    remembered_game_host_path "$@" && resolve_remembered_directory || return $?
    [[ -r $host_path && -x $host_path ]] || return 2
    check_dump "$host_path" 2>/dev/null
}
local_selection_allows_prefix() {
    local result=0
    remembered_game_is_usable "$1" "$2" || result=$?
    # An ambiguous or inaccessible ordinary marker stays with native play.
    (( result == 1 ))
}
active_prefix_profile() {
    # A configured C: mapping is Wine's authority. Profile markers and the
    # prefix directories themselves still have to be ordinary paths.
    local drive="$WINEPREFIX/drive_c" mount="$WINEPREFIX/dosdevices/c:" entry result=0
    for entry in "$WINEPREFIX" "$drive" "$WINEPREFIX/dosdevices"; do
        [[ ! -L $entry && ( ! -e $entry || ( -d $entry && -x $entry ) ) ]] || return 1
    done
    if [[ ! -L $mount && ! -e $mount && ! -e $drive ]]; then
        prefix_profile_dir="$drive/DarkRecompData"
    else
        host_path_for 'C:\DarkRecompData'
        prefix_profile_dir=$host_path
    fi
    if [[ -n $prefix_profile_dir && ! -e $prefix_profile_dir && ! -L $prefix_profile_dir ]]; then
        host_path=$prefix_profile_dir
        resolve_remembered_directory || result=$?
        case $result in
            0) prefix_profile_dir=$host_path ;;
            2) return 1 ;;
        esac
    fi
    [[ -n $prefix_profile_dir ]] && profile_has_no_marker_links "$prefix_profile_dir"
}
reusable_prefix_profile() {
    active_prefix_profile &&
        { remembered_game_is_usable "$prefix_profile_dir/DarkRecomp.dump-path" 'C:/DarkRecompData' ||
          { ! has_game_profile "$root" && has_game_profile "$prefix_profile_dir"; }; }
}
prefix_profile_empty() {
    active_prefix_profile || return 1
    local profile=$prefix_profile_dir entry
    [[ -e $profile ]] || return 0
    [[ -d $profile && -r $profile && -x $profile ]] || return 1
    for entry in "$profile"/* "$profile"/.[!.]* "$profile"/..?*; do
        if [[ -e $entry || -L $entry ]]; then return 1; fi
    done
    return 0
}
installed_wrapper() {
    [[ ${DARKRECOMP_INSTALLED_GAME:-} == "$root" && $root == */game &&
       $WINEPREFIX == "${root%/*}/ge-prefix" && -f "$root/../LINUX_SETUP.json" ]]
}
reuse_installed_profile() {
    # Keep the installed profile on later play with an external dump.
    (( explicit_game && ! setup && ! prepare )) || return 1
    installed_wrapper || return 1
    local drive="$WINEPREFIX/drive_c" mount="$WINEPREFIX/dosdevices/c:"
    if [[ -e $mount || -L $mount ]]; then
        [[ $mount -ef $drive ]] || return 1
    fi
    has_game_profile "$root" && prefix_profile_empty
}
read_only_settings_parent() {
    local dump=$1 parent=${1%/*} entry=$1
    parent=${parent:-/}
    [[ ! -w $parent && -f $parent/DarkRecomp.settings.ini && ! -L $parent/DarkRecomp.settings.ini &&
       ! -e $parent/saves && ! -L $parent/saves ]] || return 1
    while [[ -n $entry && $entry != / ]]; do
        [[ ! -L $entry ]] || return 1
        entry=${entry%/*}
    done
    check_dump "$dump" ordinary
}
reuse_remembered_profile() {
    # The native picker can remember the dump in the binary directory and
    # open the release's portable user-data profile. Use native resolution
    # again when play explicitly selects that same dump.
    (( ! setup && ! prepare )) || return 1
    profile_has_no_marker_links "$root/user-data" && has_game_profile "$root/user-data" &&
        remembered_game_host_path "$binary_dir/DarkRecomp.dump-path" "Z:$binary_dir" &&
        resolve_remembered_directory && [[ $host_path -ef $game ]] && prefix_profile_empty
}
if (( ! explicit_game )); then
    # An external --setup normally writes the selection inside the prefix.
    # Consult that profile again unless another profile or selection was given.
    # A first AppRun --rom ... --play can create a profile in this prefix
    # without saving a dump selection. Reuse it when opening the installed
    # copy later, without displacing an existing local game profile.
    if (( ! custom_profile )) && reusable_prefix_profile &&
            local_selection_allows_prefix "$profile_dir/DarkRecomp.dump-path" "$profile_reference"; then
        profile_dir=$prefix_profile_dir
        profile_reference='C:/DarkRecompData'
        args=(--user-data-dir 'C:\DarkRecompData' "${args[@]}")
        custom_profile=1
    fi
    selection="$profile_dir/DarkRecomp.dump-path"
    if [[ $mode != check ]] && (( setup )); then
        game='' # The native setup dialog selects the dump.
    elif [[ -n $profile_dir ]] && has_selection_file "$selection"; then
        if [[ $mode == check ]]; then
            if remembered_game_is_usable "$selection" "$profile_reference"; then
                game=$host_path
            fi
        else
            game=''
        fi
    fi
fi
missing=0
for file in DarkRecomp.exe \
    avcodec-darkxma-62.dll avutil-darkxma-60.dll libwinpthread-1.dll \
    msvcp140.dll vcruntime140.dll vcruntime140_1.dll \
    CubeWnd.pc.xcr GameContext_Create.pc.xdf; do
    found=0
    # Windows release DLL names can retain mixed casing. Wine resolves them
    # case-insensitively even when the extracted folder is on Linux ext4.
    for candidate in "$binary_dir"/*; do
        [[ ${candidate##*/} == "$file" ]] || continue
        if [[ $file == DarkRecomp.exe ]]; then
            if (( found )); then
                printf 'Multiple files match DarkRecomp.exe in %s\n' "$binary_dir" >&2
                exit 1
            fi
            if [[ -L $candidate || ! -f $candidate || ! -s $candidate ]]; then
                printf 'Expected a regular DarkRecomp.exe: %s\n' "$candidate" >&2
                exit 1
            fi
            found=1
            binary=$candidate
        elif [[ -f $candidate && -s $candidate ]]; then
            found=1
            break
        fi
    done
    if (( ! found )); then
        printf 'Missing release file: %s\n' "$binary_dir/$file" >&2
        missing=1
    fi
done
if [[ -n $game ]]; then check_dump "$game" || missing=1; fi
if (( missing )); then
    printf 'Extract the entire Windows release ZIP and copy your own complete game dump into Darkness. See START_HERE.txt.\n' >&2
    exit 1
fi
if (( explicit_game && ! custom_profile && ! setup && ! prepare )) && installed_wrapper &&
        [[ -n $game && ! $game -ef "$root/Darkness" && ! -e $root/user-data && ! -L $root/user-data &&
           ! -e $root/saves && ! -L $root/saves ]] && ! has_game_profile "$root" && read_only_settings_parent "$game"; then
    printf 'The external game has legacy settings in a read-only directory. Use --user-data-dir with a writable profile or play the installed copy.\n' >&2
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

export XDG_DATA_HOME="${DARKRECOMP_RUNTIME_DATA:-$runtime_root/linux-data}"
export XDG_CACHE_HOME="${DARKRECOMP_RUNTIME_CACHE:-$runtime_root/linux-cache}"
# UMU otherwise uses the host Steam data directory when called from Flatpak.
export UMU_FOLDERS_PATH="${UMU_FOLDERS_PATH:-$XDG_DATA_HOME}"
export GAMEID="${GAMEID:-umu-default}"
export PROTONPATH="${PROTONPATH:-UMU-Proton}"
if [[ $mode == mute ]]; then args=(--mute "${args[@]}"); fi
# Wine can expose host mounts on Z: as reparse points. Use the ordinary C:
# drive in the portable prefix for a new external-dump profile.
if (( ! custom_profile )) && [[ -n $game && ! $game -ef "$root/Darkness" ]]; then
    parent=$(dirname -- "$game")
    if ! has_game_profile "$parent" && ! reuse_remembered_profile; then
        if reuse_installed_profile; then
            args=(--installed-profile "${args[@]}")
        else
            args=(--user-data-dir 'C:\DarkRecompData' "${args[@]}")
        fi
    fi
fi
unset DARKRECOMP_INSTALLED_GAME
exec umu-run "$binary" "${args[@]}"
