# DarkRecomp XWC audio tool

This standalone, zero-dependency Rust tool inspects Xbox 360 XWC2 banks,
exports original XMA2 packets, measures their timeline and packages your own
PCM audio for the native player's experimental TV audio replacement feature.

## Build

From the repository root (Rust 1.74 or newer):

```text
cargo build --manifest-path tools/xwc_audio/Cargo.toml --target-dir <OUTSIDE_SOURCE_BUILD_DIR> --offline --locked --release
```

The binary is `darkrecomp-xwc-audio` (`.exe` on Windows). The crate is independent
of CMake and the native runtime. `--manifest-path` may also be an absolute path
when invoking Cargo from another directory.

## Commands

```text
darkrecomp-xwc-audio INPUT.xwc
darkrecomp-xwc-audio INPUT.xwc NEW_METADATA.json
darkrecomp-xwc-audio validate-xma INPUT.xwc
darkrecomp-xwc-audio export-xma INPUT.xwc EXACT_WAVE_NAME NEW_OUTPUT.xma.wav
darkrecomp-xwc-audio raw-timeline INPUT.xwc EXACT_WAVE_NAME
darkrecomp-xwc-audio pack-pcm INPUT.xwc EXACT_WAVE_NAME INPUT.s16le NEW.drpcm
```

Inputs are opened read-only. Report and RIFF outputs use exclusive `create_new`
creation and must not already exist; source banks are never modified. Selected
wave names must identify exactly one record. Inspection bounds metadata reads.
Envelope validation and export check absolute wave ranges, wrapper lengths,
format consistency, and complete 2048-byte packet bounds. Export copies the
original XMA2 format and encoded packets with a fixed 64 KiB buffer; it does not
re-encode audio. The exporter retains support for original XMA2 versions 3 and 4,
one-stream mono/stereo, with matching positive wrapper/format sample rates.

`raw-timeline` first validates the selected wave's XMA envelope and then reads
exactly its encoded payload, one complete packet at a time. This diagnostic is
restricted to the observed TV profile: original XMA2 format version 4, one
stream, mono/stereo, at 44100 or 48000 Hz. It reads each packet's first 32-bit word
as big-endian, sums its high six `frameCount` bits, and multiplies by 512 to give
**header-derived frames per channel**. It rejects any nonzero low-eight-bit
packet skip, truncated packet (including the final body), unsupported format,
or arithmetic overflow. Channel count does not multiply this timeline.

The diagnostic prints JSON with `headerDerivedCodecFrames`,
`headerDerivedFramesPerChannel`, `metadataSamplesPerChannel`, their signed
`headerDerivedMinusMetadataSamplesPerChannel` difference, packet count, rate,
channels, and `audioDecoded: false`. These are header arithmetic and bank
metadata. They do not establish decoded PCM length, playback, delay, trimming,
seeking, looping, or video synchronization.

An independent, previously saved native audit used the unchanged production
`XmaRawDecoder`, pulling 128 frames at a time without EOF or flushing. Its raw
frames matched this header formula for all 52 actual TV streams, with raw minus
metadata differences of 896..1404 frames per channel and no input/source drift.
That audit is separate evidence, not a decoder bundled with this tool; it was
not rerun for this integration. It does not certify runtime replacement or sync.

## Replace an existing TV track

Use the original wave name from the bank report. For a local movie or
soundtrack, install FFmpeg on PATH or set `DARK_FFMPEG` to its executable.
Run the following in PowerShell with the packer on PATH.

```powershell
$bank = '.\Darkness\Content\Waves_Xenon\Streamed_TV.xwc'
$track = 'video_theduskfall_shootitin'
New-Item -ItemType Directory -Path .\my-audio
darkrecomp-xwc-audio pack-media $bank $track .\my-edit.mp4 .\my-audio\duskfall.drpcm
.\build_native\Release\DarkRecomp.exe --game-dir .\Darkness --audio-pack .\my-audio
```

`pack-media` converts the first audio stream to the slot's rate and channel
count, trimming the end or adding silence there to fit the decoder timeline.
If the audio starts later than the movie, the packer adds the corresponding
silence at the start. Use the same edit for picture and sound. For a
video-only file, supply a separate soundtrack with any lead-in included.

For exact control, use `pack-pcm` with a new output path instead. Measure the
track first.

```powershell
$info = darkrecomp-xwc-audio raw-timeline $bank $track | ConvertFrom-Json
$info | Format-List rate, channels, headerDerivedFramesPerChannel
```

Prepare your own signed 16-bit little-endian raw PCM, interleaved for stereo,
with that rate and channel count. Include any desired lead-in and end padding.
The exact file size in bytes must equal `headerDerivedFramesPerChannel × channels × 2`.
The bank metadata's shorter sample count and a WAV header both cause a size mismatch.

```powershell
darkrecomp-xwc-audio pack-pcm $bank $track .\my-track.s16le .\my-audio\duskfall.drpcm
```

The tool refuses to overwrite an existing file. A `DRPCM003` file contains
replacement PCM, packet fingerprints, timing and the original wave's index,
offset and length. The bank stays untouched. Omit the option to disable the
pack, and unset `DARK_AUDIO_MOD_DIR`
if you used that environment variable. Combine with `--video-pack DIR` for
[video replacements](../video_mods/README.md).

The player accepts up to 64 regular `.drpcm` files, 768 MiB of PCM per file,
8 GiB total, in a directory with at most 256 entries. It preloads at most
512 MiB of PCM. The bonus TV programmes in DRPCM004 files always stream
from disk in 64 KiB chunks per voice. Ordinary tracks over 256 MiB and
any that exceed the remaining preload budget also stream. Keep the pack
on a local drive and leave its files in place during play. A failed read
returns that voice to the original soundtrack. Invalid packs leave original
audio enabled. The importer compares up to 64 opening packets of
each same-format wave in the bank and requires at least two to identify a
program. Indistinguishable openings fail import.

When the streamed loader supplies a unique wave location, the player checks
it together with the sample rate, channel count and first two packets.
This lets Duskfall start at the first sample even though several programs
share three silent packets. A different wave location rules out the match.
The player continues checking packets throughout playback.

Older `DRPCM002` packs and streams without a location use packet matching.
The player looks ahead in the available buffers. If the identifying packets
arrive late, it plays original audio until confirmation and switches at the
elapsed sample position. Rebuild older packs to enable early identification.
Seeks that start midstream use original audio. Identical streams in other
banks can share fingerprints and locations. The original decoder still
controls playback, buffer limits and stalls. Check the log for `[AudioMods]`
load and match events. Verify sync, channel changes and looping in game.
This replaces existing slots only. Keep original banks and exported audio private.

## Bonus programme audio

For a private copy with additional TV programmes, use the
[bonus TV importer](../video_mods/README.md#add-the-bonus-tv-programmes-from-a-local-ps3-copy).
It invokes two commands on your extracted banks.

```text
darkrecomp-xwc-audio append-tv XBOX.xwc PS3.xwc EXPANDED.xwc NAME [NAME ...]
darkrecomp-xwc-audio pack-tv-voice EXPANDED.xwc PS3.xwc NEW.drpcm NAME
```

The first command preserves all 52 existing Xbox wave indexes and offsets.
It appends a distinct range for each new voice. The game uses the difference
between the encoded and playable lengths to size its decoder buffers. A long
stock carrier paired with a shorter programme can exhaust the audio pool and
skip the film. The importer keeps the required whole XMA packets, including
read-ahead, and rebuilds the seek table, packet count and lengths together.
It verifies each retained packet against the original seek table.

The second command checks that the expanded bank contains the expected
header and original packet prefix. It reads the MPEG frames in the matching
PS3 wave, checks the encoded length, removes the leading 1,681 samples,
trims the end to the programme length and silences the remaining padding.
When updating an earlier import, rebuild the bank and voice packs together
in a new output folder. Their byte offsets and sizes can change.

These additions use `DRPCM004`. Its layout matches v3 but playback requires
the exact wave index, offset and length. Without that information a packet
match alone could replace the original programme with the new soundtrack.
Each accepted packet is still checked. Ordinary packs keep their v3
matching rules.

## Native source diagnostic

For developer tracing, set `DARK_XMA_ORIGIN_PROBE=1` before starting a fresh
native game process. The probe is off by default. It observes the original
streamed loader and emits at most 128 source allocation/lifecycle events to
stderr, without changing audio decoding or guest memory.

A successful diagnostic snapshot copies the retained bank pathname, local
wave index, slice extent and stream index into the decoder allocation record.
The host allocation generation changes on reuse; freeing a context clears its
record. Reset events retain that generation. Unsupported routes remain
unbound; numeric rejection values correspond to `XmaSourceIdentity::Rejection`.

The observed reference chain keeps the source objects alive, but concurrent
field stability and all runtime path variants still require validation. These
records are diagnostic evidence only. No PCM selection, replacement, seeking,
looping or synchronization is implemented by this probe.
