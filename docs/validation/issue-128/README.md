# Chinatown street performance

This checks the street before Butcher's kitchen in [#128](https://github.com/portingpete/The-Darkness-Recomp/issues/128).
The camera faces the crosswalk, parked car and storefronts. Keep normal
AI enabled. The replay makes the player invincible to hold the view.
It uses the developer mission selector and can write a checkpoint. Give
each run a **separate disposable profile** with the same settings and
subway save. Never point the test at the profile you play with.

## Repeat the view

Use a Windows Release build with a working [DXVK setup](../../../CONTROLS.md).
Start in the repository root in PowerShell 7.4 or later to keep the native
log streams in their original encoding. Set `$disc` to the extracted game directory
and `$run` to an absolute path to a private, writable copy of the test
profile. Check that the game is closed and that the directory exists.
Keep the same graphics driver and shader-cache state for both runs.
For a single-config build, adjust the executable path.

```powershell
$exe = '.\build_native\Release\DarkRecomp.exe'
$storage = 'rgba' # Repeat with original-bc and a separate clone of the profile.
& $exe --game-dir $disc --user-data-dir $run --engine-preview --timeout-ms 240000 `
    --test-skip-intros --windowed --width 1280 --height 720 --render-height 720 `
    --fps 60 --no-vsync --language en --mute --graphics dxvk --antialiasing off `
    --app-poll yield --fov 0 --mouse-smoothing off --invincible --texture-storage $storage `
    --test-input .\docs\validation\issue-128\chinatown-street-input.txt `
    --preview-frame "$run\shot.bmp" --frame-timeline "$run\frames.csv" `
    --trace-frame-hitches > "$run\stdout.log" 2> "$run\game.log"
python tools/analyze_frame_drops.py "$run\frames.csv" --log "$run\game.log"
```

Compare `shot-input-17.bmp` and `shot-input-23.bmp` within and across runs.
Reject a different bearing, starting position, route, foreground obstruction
or interrupted run. A timed walk can end at a different position even with
the same commands. Check the selected device, cache budgets, original BC
upload and fallback counts, the timeline footer and the final input receipt.

For a matching take, measure the central 3.6 seconds of the five-second
hold with the following command. Older timelines lack separate preload
counters. The script reports those as unrecorded.

```powershell
python docs/validation/issue-128/measure.py $run
```

When testing a shortcut that redirects output to a desktop log, add
`--stdout path/to/runtime.log` using the log from that same run.

To check the calculation manually, find the final
`released key=87` receipt in the input log. Convert the tape's elapsed
milliseconds to the timeline clock by adding
`1000 * (qpc - origin_qpc) / qpc_frequency - elapsed` from that receipt.
Use wait 19 completion plus 700 ms as the start and wait 20 completion
minus 700 ms as the end. Count accepted world frames once, then report
`1000 / mean(interval_ms)`, p95 of `interval_ms` and the sum of
`image_uploads`. Check preload uploads separately.

## Observations

Two pairs used instrumented builds with both texture caches held at
256 MiB. This is a controlled low-budget experiment. Production uses
automatic budgets.

| Pair | Texture storage | FPS | p95 (ms) | Display image uploads |
| --- | --- | ---: | ---: | ---: |
| 1 | RGBA | 25.74 | 45.21 | 14,325 |
| 1 | Original BC | 60.00 | 16.97 | 0 |
| 2 | RGBA | 25.50 | 47.36 | 13,839 |
| 2 | Original BC | 60.01 | 17.00 | 0 |

Both pairs ran RGBA first on Windows with DXVK. The original BC path
kept the compatible images compressed. Each BC run recorded 1,841
compressed uploads from startup through gameplay with zero fallbacks.

A separate Windows preview on an RTX 5080 used the automatic 2,048 MiB
budgets, a warm shader cache and original BC. It delivered 216 frames at
60 FPS in the same window. The RGBA control shifted the foreground by 18
pixels and its budgets fell to 1,946 MiB. We excluded it from comparison.

The large improvement concerns repeated uploads under cache pressure.
The kitchen fight, other views and handheld performance need separate tests.

## Image quality

Keeping the compressed source blocks can change sampled colors and opacity.
To test this separately from frame timing, create a 1024 × 1024 BC3 image
with one block per ordered pair of 8-bit alpha endpoints. Use each of the
eight alpha selectors twice per block. Compare D3D11 shader point loads
against the same image decoded to RGBA8 by the CPU. Check the normalized
alpha against 0.5 before converting the samples back to bytes.

| Adapter | Different results for alpha ≥ 0.5 out of 1,048,576 | Largest alpha difference in 8-bit steps |
| --- | ---: | ---: |
| Windows WARP | 1,546 | 1 |
| GeForce RTX 5080 | 4,086 | 7 |

All RGBA8 control loads reproduced the CPU bytes. These synthetic blocks
give every alpha combination equal weight. The counts do not predict how
many pixels will look different in a scene with filtering and lighting.
Use the default RGBA path as the reference when comparing images.
