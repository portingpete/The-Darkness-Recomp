# Application polling in Canal Street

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

## Windows measurements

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
investigate application-thread CPU use. The measured hitches and cutscene
timing make it unsuitable as a general fix for issue #117.

## Proton smoke

The opt-in runtime reached Fulton Street in Ubuntu WSL2 with GE-Proton 11-12,
DXVK 3.1.1 and Mesa llvmpipe 25.2.8. With `DARK_APP_POLL=notify`, one
30-second report logged 22,609 pump passes and 22,595 queue waits. The first
Fulton capture had black patches. A later capture showed the station sign,
stairs and an NPC. The game and launcher exited with status 0 after 135 s.
This run used software Vulkan and private saves, settings, prefix and caches.
A separate Windows boot confirmed `--app-poll notify` overrides
`DARK_APP_POLL=1` and exits normally on a quit request.
