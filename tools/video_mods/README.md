# Video replacement packs

This dependency-free Rust tool imports an authored replacement for an original
WMV3 or Theora video. The optional native loader selects the new file at the
original guest pathname. The game's decoder and playback clock remain in use;
external XWC audio banks are unchanged. On Windows, pass `--video-pack DIR`
to select a video pack. Use `--audio-pack DIR` separately for an authored
[PCM replacement](../xwc_audio/README.md#replace-an-existing-tv-track)
on the original soundtrack's timeline.

The original clips come from your own game dump. To build a pack, supply
locally authored replacement clips. Players can use a compatible pack shared
by its creator.

Build with Rust 1.74 or newer. The `create` and `create-batch` commands require
`ffprobe` from FFmpeg on PATH, or the executable path in `DARK_FFPROBE`.
Importing a Theora 3.2.1 source also requires `ffmpeg` for a full decode check.
Set `DARK_FFMPEG` to use a specific executable.

```powershell
cargo build --release --locked --manifest-path tools/video_mods/Cargo.toml
tools/video_mods/target/release/darkrecomp-video-pack.exe create K:/Games/Darkness Content/Videos/Theora/IngameMisc/fultontv.ogg C:/Art/fultontv-hd.ogg C:/Packs/FultonHD
$env:DARK_VIDEO_MOD_DIR = 'C:/Packs/FultonHD'
```

Launch a native build containing the video-pack loader with that environment
variable set. Omit or clear it to use original videos. Each pack maps exact
original video paths to payload files; it does not replace whole directories.
Payloads are pinned against writes and deletion until their final runtime
owner closes. Build a new pack for an edit and select it on the next launch.

## Convert footage for an existing TV slot

Edit your footage to the same cut and duration as the original Xbox 360 clip.
The game plays the original XWC soundtrack. The converter takes the first
video stream from your local file, matches the slot's frame rate, and pads the
picture to fit its original shape. Use `--scale 2` for twice the original
width and height. The default is `1`, and each axis is limited to 2048 pixels.
The converter preserves the slot's pixel aspect ratio, including the non-square
pixels used by some music videos.

The Xbox video decoder accepts Theora through version 3.2.0. Modern encoders
usually produce version 3.2.1. The tool converts the pack copy to 3.2.0 by
updating its identification header, translating the keyframe positions on Ogg
pages and recalculating their checksums. The same conversion applies to
`create` and `create-batch` when importing a prepared 3.2.1 clip.
[Theora granule-position specification](https://github.com/xiph/theora/blob/main/doc/spec/spec.tex#L7450-L7465)

Install FFmpeg with the `libtheora` encoder and `ffprobe` on PATH, or set
`DARK_FFMPEG` and `DARK_FFPROBE` to the executable paths. For example, to
replace the Fulton TV picture with an edited MP4, run this after building:

```powershell
$tool = 'tools/video_mods/target/release/darkrecomp-video-pack.exe'
$game = 'K:/Games/Darkness'
$slot = 'Content/Videos/Theora/IngameMisc/fultontv.ogg'
& $tool convert-theora "$game/$slot" 'C:/Art/fulton-edit.mp4' 'C:/Art/fulton-hd.ogg' --scale 2
& $tool create $game $slot 'C:/Art/fulton-hd.ogg' 'C:/Packs/FultonHD'
```

Choose a new output filename. The converter decodes the entire encoded clip
and checks its timing against the original before publishing. If FFmpeg reports
a decode error, the converter retries once using independent keyframes. This
can make the file larger. The 2 GiB pack limit still applies. A duration
difference greater than one original frame is rejected.

## Import matching TV clips from a local MPEG-2 collection

Use `import-tv` to build a pack from a folder of `.m2v` files, such as TV
footage from your own extracted PS3 copy. Supply the Xbox game directory,
the source folder and a new pack directory.

```powershell
& $tool import-tv $game 'D:/PS3/TV footage' 'C:/Packs/TV' --scale 2
$env:DARK_VIDEO_MOD_DIR = 'C:/Packs/TV'
```

The importer scans subfolders for matching filenames, ignoring case and
extension. Each source must match the cut of its Xbox TV program. It reports
titles with no corresponding Xbox slot and stops if a name has multiple
possible matches. For differently named clips, use `convert-theora` with the
two explicit paths. The Xbox channel schedule and XWC soundtrack supply the
program order and audio.

## Add the bonus TV programmes from a local PS3 copy

The experimental [TV importer](../import_tv_extras.py) adds 20 entries to
ToonTV, SciFi, Timeless and KO. It appends each programme after the existing
ones on its channel. It converts 19 new pictures and reuses the Xbox movie
already present for the last KO entry. All 20 voices come from your local
PS3 TV bank. No media is provided.

Use an unmodified, extracted Xbox game, an extracted PS3 copy and a new empty
location outside both. The importer recognizes the original discs by their
registry and startup cache files. Keep the output private. It contains game
data and includes a full copy of the game. Allow about 50 GiB of free space
for a full import. Try a single programme first. Encoding a full collection
can take a long time.

From the project root, install Python 3.11 or newer, Rust 1.74 or newer,
FFmpeg with libtheora and ffprobe. Run these commands in PowerShell.

```powershell
cargo build --locked --release --manifest-path tools/video_mods/Cargo.toml
cargo build --locked --release --manifest-path tools/xwc_audio/Cargo.toml
$game = 'K:/Games/Darkness'
$disc = 'D:/Games/PS3/TheDarkness'
$bonus = 'E:/Games/DarknessTV'
python tools/import_tv_extras.py $game $disc --list
python tools/import_tv_extras.py $game $disc $bonus --program video_popeye_spreelunch
```

Repeat `--program` to include more shows or omit it to import all 20 in a
fresh directory. Use `--video-tool` and `--audio-tool` to specify custom
Rust build paths.

Select the broadcast order when creating the copy. `--order bonus-first`
puts the imported shows at the beginning of each affected channel. This can
save hours of waiting on a movie channel. `--order ps3` places the selected
shows in their original PS3 sequence among the Xbox programmes. The default
is `--order append`. All three keep the original shows in the same relative
order. A TV may be tuned to a programme already in progress.

```powershell
python tools/import_tv_extras.py $game $disc 'E:/Games/CartoonTV' --program video_popeye_spreelunch --order bonus-first
```

`--scale 2` doubles the width and height of new videos.
The default is 1. A conversion over the 2 GiB video limit fails before
publication. Use scale 1 for long films. An interrupted import leaves the
partial folder in place so you can inspect the error. Choose a new output
path for the next attempt.

Start this checkout's Windows build with all three paths. The importer
prints a command with your actual paths when it finishes.

```powershell
& 'C:/Games/DarkRecomp/build_native/Release/DarkRecomp.exe' --game-dir "$bonus/Darkness" --audio-pack "$bonus/audio" --user-data-dir "$bonus/user-data"
```

Keep the audio directory paired with that exact game copy. The new bank
uses original Xbox voices for timing and spatial placement. Omitting the
pack can play those original voices over the bonus pictures. To return
to the stock lineup, launch your original game with its usual profile
and omit the bonus audio pack.

The `convert-tv-extra` subcommand differs from `convert-theora` in one
important respect. The Xbox clip supplies the target dimensions and the
PS3 elementary stream supplies the actual picture count, frame rate and
display aspect. Bonus shows use independent frames to avoid a second encode
when FFmpeg rejects an interframe stream in the game's format. The tool checks
the complete Theora decode and the final granule before making the new
movie available. Keep the new registry, startup cache and TV bank together.
The importer rebuilds the cache entries for the new file offsets.

## Build a pack from several prepared replacements

For several clips, save a UTF-8 mapping file with one target and replacement
path per line. Use a literal tab between the paths. Replacement paths can be
absolute or relative to the mapping file, and can contain spaces.

```text
Content/Videos/Theora/IngameMisc/PaulieConSite.ogg	Paulie HD.ogg
Content/Videos/Theora/IngameMisc/Paulie_idle.ogg	Paulie idle HD.ogg
```

```powershell
tools/video_mods/target/release/darkrecomp-video-pack.exe create-batch K:/Games/Darkness C:/Art/clips.tsv C:/Packs/PaulieHD
$env:DARK_VIDEO_MOD_DIR = 'C:/Packs/PaulieHD'
```

`create-batch` validates every clip before creating the pack directory. Duplicate
targets are rejected, including case and separator variations. Each pack can
contain up to 128 clips. The combined `media.txt` records the probe results
for each target.

The importer checks the original and replacement with bounded `ffprobe` calls.
They must retain the same codec, frame rate, audio stream layout and timeline
(duration and start within one original frame). Video must be 8-bit YUV 4:2:0
with even dimensions no larger than 2048 per axis. An explicit
`--allow-aspect-change` permits a different aspect ratio; otherwise pad or crop
the authored image to the original ratio. The original screen geometry remains
in control, so aspect changes can distort the image on that screen.

The game directory, replacement and output parent must be ordinary paths.
Reparse points, symlinks, parent traversal and existing output directories are
rejected. Inputs are opened read-only. If writing fails, the importer preserves
the incomplete directory for inspection. It publishes `videos.tsv` atomically
after the payloads and report have been synced. On Unix, pack output requires
a filesystem that supports hard links.
No game media is included in this repository or redistributed by the tool.

The native loader validates the complete bounded manifest, original container,
payload containers and exact byte sizes before publishing any entry. An invalid
pack is disabled with a diagnostic and the original videos remain selected.
Container signatures do not certify a media bitstream; use the importer and
test playback for the intended scene, loop and seek behavior.

A byte-identical WMV copy played through the original decoder at 1024x576 and
advanced to subsequent startup movies. At Canal Street Station, the original
game decoder opened an authored 400×304 replacement for the 200×152 Duskfall
music video. Its decoded frames showed the authored counters 78, 108 and 138
at 3.12, 4.32 and 5.52 seconds. Two rendered views of the station's CRT
showed counters 4164 and 4208 on its screen. The 3.2.1 control exited after
its first 16 KiB read. Looping and synchronization with the XWC soundtrack still need
in-game verification.

The manifest is a UTF-8 tab-separated file with complete LF or CRLF lines:

```text
DARKRECOMP_VIDEO_V1
content/videos/theora/ingamemisc/fultontv.ogg	video.ogg	123456
```

There are at most 128 entries and 64 KiB of manifest data. Payloads are plain
basenames of the matching container, at most 2 GiB each. `check MANIFEST`
validates manifest syntax only.
