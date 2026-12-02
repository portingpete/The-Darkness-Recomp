# Application polling in Canal Street

The [Chapter 1 graveyard replay](graveyard.md) covers the separate camera-dependent
slowdown and its texture-cache measurements.

The application worker runs once per game frame and repeatedly checks for
returned frame buffers. In the stock build at a 60 FPS cap, the worker used
28.77 seconds of CPU time in 29.93 seconds of Canal Street gameplay. Windows
thread times were sampled for the TID in the game's 30-second
`[ApplicationPoll]` report. That window contained 87,368,822 pump passes.

## Replay

From the repository root, set `$disc` to the absolute path to the extracted
game dump and `$privateRun` to a separate absolute user-data directory for
each run. Use identical settings and seed both runs from the same shader
cache. The example uses the Release build. For a single-config build, set
`$exe` to `.\build_native\DarkRecomp.exe`.

```powershell
$exe = '.\build_native\Release\DarkRecomp.exe'
$mode = 'yield' # Use 'notify' for the comparison run.
& $exe --game-dir $disc --user-data-dir $privateRun --engine-preview --timeout-ms 315000 `
    --test-skip-intros --windowed --width 1280 --height 720 --render-height 720 --fps 60 `
    --no-vsync --language en --mute --preview-frame "$privateRun\shot.bmp" `
    --test-input .\docs\validation\issue-117\canal-street-input.txt --app-poll $mode
```

The [input script](canal-street-input.txt) loads Chinatown, walks through the
transfer passage, turns in Canal Street station and holds the final view.
Check the selected mode in the log. The benchmark prototypes used notifications
by default and selected yield with `DARK_APP_POLL=1`.

## Original Windows measurements (PR #191)

The host was an i9-14900K with an RTX 5080 running native D3D11. Worker CPU
is user plus kernel CPU time divided by elapsed time, expressed as a
percentage of one logical processor. Guest render rate and interval estimates
come from sampling the guest frame counter. DXGI reported occlusion on the
private desktop. Displayed FPS, Steam Deck temperature and graveyard
performance remain unmeasured.

All runs below used a 60 FPS cap. Each row compares the same replay phase
and executable. The four-core mask used four physical E-cores (0xF0000).

| CPU affinity | Canal Street phase | Worker CPU, yield / notify | Guest Hz, yield / notify | Estimated p99 ms, yield / notify | Intervals above 33.33 ms, yield / notify |
| --- | --- | ---: | ---: | ---: | ---: |
| All 32 logical processors | Walking and turns | 95.9% / 18.0% | 59.81 / 60.01 | 20.43 / 19.84 | 2 / 0 |
| All 32 logical processors | Stationary, 40 s | 96.6% / 16.0% | 59.98 / 59.38 | 19.89 / 18.31 | 1 / 1 |
| Four E-cores | Walking and turns | 92.3% / 20.9% | 59.96 / 59.98 | 20.25 / 25.71 | 0 / 2 |
| Four E-cores | Stationary, 40 s | 91.2% / 17.9% | 59.98 / 59.80 | 18.62 / 30.56 | 0 / 17 |

The last column counts intervals whose sampling bounds exceeded 33.33 ms.
In the two matched pairs the input reached the same station landmarks with small camera differences.
The four-core replay shortened the final hold to 45 seconds. Both comparisons
use its first 40 seconds.

The unrestricted notification run also had a guest render gap of at least
455 ms during the hold. On four cores the 17 long intervals in the matched
notification run each contained 15 to 22 successful reads of the unchanged
counter. The yield run had zero. In a second notification run the camera
remained in the arrival cutscene at the walking checkpoints, so its walking
and hold samples are excluded. The cause of that progression difference is
unresolved.

In a separate uncapped four-core check, both modes held the same Chinatown
staircase view. The full-window guest rates were 159.97 Hz for yield and
166.84 Hz for notifications. In the last 15 seconds those rates were 175.07
and 166.56 Hz respectively. Steady-state throughput is inconclusive.

Yield remains the default. The experimental notification mode is available to
investigate application-thread CPU use. The hitches and cutscene difference in these runs motivated the follow-up below.

## Original Proton smoke (PR #191)

The opt-in runtime reached Fulton Street in Ubuntu WSL2 with GE-Proton 11-12,
DXVK 3.1.1 and Mesa llvmpipe 25.2.8. With `DARK_APP_POLL=notify`, one
30-second report logged 22,609 pump passes and 22,595 queue waits. The first
Fulton capture had black patches. A later capture showed the station sign,
stairs and an NPC. The game and launcher exited with status 0 after 135 s.
This run used software Vulkan and private saves, settings, prefix and caches.
A separate Windows boot confirmed `--app-poll notify` overrides
`DARK_APP_POLL=1` and exits normally on a quit request.

## Four-core high-resolution wait

The comparison uses the same i9-14900K four-E-core mask, private desktop,
720p render and output, warm shader seed, 60 FPS cap and Chinatown entry as
the original four-core experiment. Each run played through the transfer
passage into Canal Street. The walking interval ends at the final view of
Nicky Barrucci, followed by a 40-second stationary sample. The test counts
guest-frame gaps whose lower bound exceeds 33.33 ms. The counter is sampled
outside the game. The private window was occluded, so displayed frame
intervals and physical Steam Deck performance remain unmeasured.

| Four-core run | Walking CPU | Walking p99 | Walking gaps | Hold CPU | Hold p99 | Hold gaps |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Yield control | 91.2% | 20.40 ms | 2 | 90.1% | 18.71 ms | 0 |
| PR #191 notification control | 20.7% | 27.90 ms | 3 | 19.6% | 22.72 ms | 8 |
| High-resolution run 1 | 23.8% | 22.95 ms | 0 | 28.6% | 19.92 ms | 0 |
| High-resolution run 2 | 22.2% | 20.05 ms | 0 | 19.5% | 19.61 ms | 1 |
| Scoped event ownership | 22.8% | 20.62 ms | 5 | 21.1% | 18.30 ms | 0 |
| Final pair, yield | 92.8% | 20.01 ms | 0 | 91.4% | 18.35 ms | 0 |
| Final pair, reviewed notifications | 20.4% | 20.29 ms | 0 | 19.3% | 18.29 ms | 0 |

CPU is the measured application worker's share of one logical processor.
The high-resolution runs reached the matching corridor and final NPC view
and exited normally. The arrival cutscene started at slightly different
points in the timed replay, so the table excludes transition timings.

The earlier condition-variable timeout used Windows' millisecond wait.
A separate 120-sample host probe measured a 15.02 ms p99 for a requested
1 ms timeout at ordinary timer resolution. The interruptible event wait
had a 1.62 ms p99. With a 1 ms multimedia timer request, the corresponding
p99s were 3.05 and 1.72 ms. This probe measures timeout granularity.
The gameplay comparison measures the combined change to event signaling
and timeout handling. Individual frame gaps can also include scheduling
delays and other game work.

The scoped-ownership build used the same timer and also released the event
claim on unwinding. Its hold had zero confirmed long gaps. Its walk included
a gap of at least 124 ms. Walking hitches have also occurred in yield mode,
and these samples do not distinguish the cause of each one.

At the uncapped Chinatown staircase, one matched 25-second pair counted
159.17 guest render boundaries/s with high-resolution notifications and
159.86 with yield. The five-second bins varied within both runs.

The reviewed build uses yield on subsequent passes of the frame callback if
a precision timer cannot be created or armed. Separate Windows fault
injection checks exercised both failures and verified that a guest object
wait still used its existing fallback. In WSL2, GE-Proton 11-12 and DXVK
3.1.1 on llvmpipe reached Fulton Street with player controls active. The
reviewed executable recorded 84,039 queue waits, including 81,846 timer
expirations, and exited normally. This was a software Vulkan functional run.

In the final paired replay, the reviewed executable and yield control both
reached the station corridor and final NPC view. Neither had a confirmed
gap over 33.33 ms during the walk or the hold. Hold guest rates were
59.98 Hz in both modes. The reviewed notification hold used 19.3% of a
logical CPU, compared with 91.4% for its yield control and 19.6% in the
earlier notification control. The four high-resolution hold samples had
0, 1, 0 and 0 long gaps. Walking remained variable across runs. Yield
remains the default and `--app-poll notify` selects the high-resolution wait.

The yield and PR #191 notification controls used executable SHA-256
`04d0cf3b94193e9c0b90d467d25d232b199aec65255b3aaab716d2c8acece39d`.
The reviewed Windows and Proton executable was
`338575bd0205be18a62ef0989b5e8e68b7143a4a4589b542cce9f96d0bb80831`.
