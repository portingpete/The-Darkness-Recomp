# Chapter 1 graveyard

The camera position in the [reported slowdown at 3:09](https://www.youtube.com/watch?v=1-kNhOJOZ2Y&t=189s)
looks out from the church alley into the cemetery. Turning in place changes
the scene from roughly 2,950 world draw commands to 275. A small texture
cache made repeated visits to the dense view expensive on the Windows host.

## Replay

Use a separate user-data directory for each executable. For a warm-cache
comparison, seed both directories from the same shader cache. Set `$disc`
to the extracted game directory and `$privateRun` to the run directory.
Launch from the repository root with a fresh timeline path.

```powershell
$exe = '.\build_native\DarkRecomp.exe' # Use build_native\Release for a multi-config build.
New-Item -ItemType Directory -Force $privateRun | Out-Null
& $exe --game-dir $disc --user-data-dir $privateRun --engine-preview --timeout-ms 0 `
    --test-skip-intros --windowed --width 1280 --height 720 --render-height 720 `
    --fps 60 --no-vsync --app-poll notify --frame-timeline "$privateRun\frames.csv"
```

1. Load `NY1_Cemetery:ny1+layer1` from the F5 developer menu. For the
   comparison, enable invincibility and enemy ignore and walk at normal speed.
2. Open the first stairwell door. Follow the pipes past the picnic table,
   round the high-voltage room and open the gray door to the alley. Follow
   the church windows past the dumpster and the graffitied corner.
3. Stop at the opening, near player position `(-276, -188, 0)`. Look across
   the tombs with the church windows on the left and the rounded crypt on
   the right (bearing A, yaw about −5°, pitch about −5°).
4. Mark the steady view with F9. Hold still for 20 seconds, turn toward the
   wall (bearing B, yaw about −177°) and repeat. Turn back to A without
   moving and repeat once more. Compare the inner 17 seconds of each hold.
   Check the texture budget in the log at each bearing. Frame timeline rows
   require accepted presents. See the [timeline guide](../../../RENDERING.md#frame-drop-timeline).

## Four-core cache-pressure comparison

An i9-14900K and RTX 5080 ran native D3D11 with affinity `0xF0000` (four
physical E-cores), 720p, a 60 FPS cap and the same warm shader cache. In the
first replay the game selected 256 MiB at bearing A, then raised its budget
to 601 MiB before the return. The return ran close to 60 guest frames/s.
To repeat the pressure on both visits, both comparison builds used
`imageHardwareBudget_ = 256 * TextureBudgetPolicy::MiB` in D3D11
initialization. Production builds still choose the budget from adapter and
available host memory.

The private desktop occluded native D3D11 presents. The rates below count
guest render boundaries and the p99 estimates use external samples of that
counter. Producer CPU measures the engine thread's CPU time per frame.
Command counts are medians. The three screenshots from each run were checked
for matching scene geometry, materials and lighting.

| Version | Bearing | Guest frames/s | Guest interval p99 (ms) | Median producer CPU (ms) | World commands |
| --- | --- | ---: | ---: | ---: | ---: |
| Baseline (`c2f1bb0`) | A | 2.94 | 468.6 | 311.85 | 2,952 |
| Baseline | B | 60.00 | 18.7 | 1.68 | 273 |
| Baseline | A return | 2.88 | 464.5 | 321.84 | 2,931 |
| Candidate (`ac4f749`) | A | 33.24 | 33.5 | 27.33 | 2,925 |
| Candidate | B | 60.01 | 20.3 | 1.59 | 272 |
| Candidate | A return | 33.12 | 35.6 | 27.57 | 2,913 |

Image uploads per guest frame fell from 294 to 25 on first arrival and
from 305 to 28 on return. These rates use the upload-counter reports
fully contained in each hold. On the baseline, 49 and 48 intervals in
the dense holds had lower sampling bounds above 100 ms. On the candidate,
zero intervals had lower bounds above 50 ms. The dense view still missed
the 60 FPS cap. Each executable completed one matched A/B/A route.

## Accepted presents with a larger cache

Separate baseline and production-candidate replays used Windows DXVK 3.2
on the RTX 5080. All selected 2,048 MiB. All nine ten-second holds recorded
599 accepted world intervals, with zero non-successful Present calls within
those intervals. Median image uploads per frame were zero in each hold.

| Version | A p99 (ms) | B p99 (ms) | A return p99 (ms) | Median submitted world draws, A / B / return |
| --- | ---: | ---: | ---: | ---: |
| Baseline, notify | 17.36 | 18.94 | 17.15 | 2,940 / 276 / 2,940 |
| Production candidate, yield | 17.17 | 17.15 | 17.19 | 2,875 / 229 / 2,758 |
| Production candidate, notify | 17.09 | 17.09 | 17.14 | 2,925 / 273 / 2,928 |

Both versions sustained the frame cap at these landmarks. On the same
production executable, mean process CPU per accepted interval at A, B and
return measured 37.24 / 27.34 / 37.89 ms with yield and 33.76 / 20.50 /
33.53 ms with notify. This timeline metric sums process cycles across
threads. The camera positions and draw counts differed between runs.
Performance on a physical Steam Deck remains unverified.

## Accepted presents at 256 MiB

The Windows DXVK 3.2 replay used the same four physical E-cores, RTX 5080,
warm shader seed, 720p output, and courtyard route. The diagnostic hardware
cap held both image-cache budgets at 256 MiB at all three bearings. FPS is
the reciprocal of the mean interval between successful world presents.
Worker CPU is the application polling thread's kernel and user time divided
by elapsed time, expressed as a percentage of one logical CPU.

The baseline was the squash merge of #193 (`c8037b8`). Its ten-second holds
delivered 33.90 / 60.00 / 31.49 FPS at A, B and A return. Dense-view p99
intervals were 34.06 and 37.30 ms.

An intermediate native D3D11 trace on the same four cores isolated decoded
output allocation. Across 709 dense guest frames, decoding still cost
6.19 ms/frame after vectorizing the block and channel conversion. Allocating
the BC outputs took 2.34 ms/frame. The Windows decoder can now reuse up to
3 MiB of free vector storage after the last owner releases an image.
This storage is separate from the CPU and GPU image-cache limits. All
texels are overwritten from the current source before publication.

The following paired runs used the same executable built from `7ed349e`.
Each camera hold lasted 30 seconds. Both modes submitted about 2,900 world
draws in the dense views, retained both pistols and the HUD, and recorded
zero deferred uploads. Dense-view upload traffic averaged 12.1–13.3 MiB per
accepted interval. The poses differed by up to 1.57 game units and 3.03°.

| Poll mode | View | Accepted FPS | p99 (ms) | Intervals over 33 ms | Worker CPU | Mean process CPU (ms/frame) |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| Notify | A | 59.10 | 26.29 | 7 | 62.3% | 44.97 |
| Notify | B | 60.00 | 19.60 | 1 | 46.0% | 19.58 |
| Notify | A return | 59.96 | 17.56 | 0 | 60.5% | 44.37 |
| Yield | A | 59.96 | 17.31 | 1 | 76.4% | 46.45 |
| Yield | B | 60.00 | 17.61 | 0 | 81.6% | 25.81 |
| Yield | A return | 59.95 | 17.40 | 1 | 76.0% | 46.77 |

Compared with yield, notify used 4.6% less aggregate process CPU per second
on arrival and 5.1% less on return. The longest first-arrival notify
interval was 102.46 ms. The engine thread consumed 12.85 ms of CPU during
its 108.29 ms producer interval. The display thread spent 94.49 ms waiting
for engine output in the accepted interval.

A fresh notify replay on the same executable delivered 59.97 / 60.00 /
59.27 FPS, with p99 intervals of 17.23 / 17.96 / 23.44 ms. The longest
interval on first arrival was 31.53 ms. The repeat's slow frames instead
clustered on return, with a 45.32 ms maximum. Engine CPU in that frame was
13.24 ms across 48.63 ms of producer wall time. Both replays held 60 FPS
over sustained stretches of the dense view, with intermittent late frames.
The captures do not identify what delayed the producer on those frames.

### Sensitivity to the return view

With verbose movement and camera probes disabled, a quiet 30-second arrival
at 2,952 median world draws ran at 59.91 FPS (17.75 ms p99). A later quiet
return at a different camera depth drew 3,004 and ran at **32.10 FPS**
(239.03 ms p99, 600.90 ms maximum). The renderer uploaded a median of
50 images per frame, averaging 16.43 MiB/frame. Moving back to 2,952 draws
in that same process produced **55.65 FPS** over the remaining 24.82 seconds
(24.72 ms p99). These are accepted world presents with notify and a fixed
256 MiB budget. The deeper angle is a separate workload. The 256 MiB
optimization still falls short of a reliable 60 FPS across the courtyard.

### Automatic budget

With the ordinary Release executable and automatic budgeting, notify
delivered 60.00 FPS in all three ten-second holds. The selected cache
budget ranged from 1,066 to 1,482 MiB across the holds. P99 intervals were
17.32 / 18.66 / 17.75 ms. The larger-cache and fixed-budget results use
the same Windows host. Steam Deck frame pacing requires a hardware replay.
