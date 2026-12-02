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
