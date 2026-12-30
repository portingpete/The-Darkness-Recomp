# macOS on Apple Silicon

The native macOS port targets ARM64 Apple Silicon Macs. It builds the game's
PowerPC translation into an ARM64 executable, uses a Cocoa window and Metal
renderer, and uses native macOS services for memory, threads, audio, and input.
The macOS build does not use Rosetta, Wine, or Proton.

This is a development port. On an Apple M4, it has reached the title screen,
original menus, and opening car level with native audio, keyboard input, and
physical mouse-look.
Mouse menu selection, checkpoint creation, loading Continue after a restart,
and normal Command-Q shutdown have been exercised using isolated test saves.
Campaign completion, controller hardware, and full rendering fidelity remain
unverified.

## Build from source

Requirements:

- An Apple Silicon Mac running macOS 14 or newer.
- Xcode Command Line Tools (`xcode-select --install`).
- Git, Python 3.11 or newer, and CMake 3.24 or newer. Ninja is optional.
- Rust with the native `aarch64-apple-darwin` target for movement support (tested with Rust 1.90).
- The full extracted dump of a supported Xbox 360 copy of The Darkness,
  including its original `default.xex`, `Content/`, and `System/` directories.
- Internet access for the initial pinned XenonRecomp and FFmpeg source downloads.

From the repository folder, place the original extracted files inside
`Darkness/`, retaining the repository's `darkness_switch_tables.toml`. An ISO
alone does not contain the layout the build consumes. The same supported
executable revision checks as the Windows build apply.

If Python 3.11 or newer is available as `python3`, install local build tools:

```sh
python3 -m venv .venv
.venv/bin/python -m pip install cmake ninja
tools/build_macos.sh --jobs 4
```

The script uses `.venv/bin` when present. It downloads and patches the pinned
XenonRecomp dependency, builds it for ARM64, runs its instruction regressions,
verifies the original game revision, generates the complete translation,
builds the patched native XMA decoder, compiles the macOS application, and runs
the enabled native tests. Build products and dependencies live in `build_macos/`.
Game files, saves, and generated game code are excluded from Git.

Rebuild with the same command after source changes. AOT manifests include the
native import implementations; editing those files requires regeneration,
which the script performs automatically. No diagnostic/incomplete translation
option is enabled by this script.

## Launch and user data

From the repository folder:

```sh
./Launch-macOS.command
```

The launcher passes the repository's `Darkness/` folder to the native app. It
also accepts application arguments, for example:

```sh
./Launch-macOS.command --windowed --width 1280 --height 720
./Launch-macOS.command --user-data-dir "/path/to/isolated-test-data" --timeout-ms 30000
```

The executable is
`build_macos/DarkRecomp.app/Contents/MacOS/DarkRecomp`; run it with `--help`
for supported options. Command-Q quits, and Control-Command-F toggles
fullscreen. F8 saves a BMP screenshot under the user-data directory's `captures/` folder.

Use E to confirm menu selections or interact, WASD to move, and the mouse to
look. Gameplay captures the mouse automatically; Escape releases it, and F2
toggles capture. Click in gameplay to recapture after switching applications.
Ordinary Escape stays within the game without leaving macOS fullscreen.
I/J/K/L also provide keyboard camera controls. See [CONTROLS.md](CONTROLS.md)
for the shared gameplay bindings.

The default settings, saves, and application caches are stored under
`~/Library/Application Support/DarkRecomp/`. `--user-data-dir` selects a
separate directory for testing or another profile. Launchers can supply an
absolute path in `RECOMPLAUNCHER_DATA`. An explicit `--user-data-dir` or `--build-dir`
takes priority. Select an extracted game with `--game /path/to/Darkness`, or
pass its `default.xex` to `--game` or `--rom`. Original files stay in the
selected game directory.

A fresh Mac profile uses a 120 FPS cap and 1440p render height. Existing INI
settings retain their values; explicit `--fps` and `--render-height` arguments
take precedence. Performance qualification remains uncapped with `--fps 0`.

For an authored mission-entry diagnostic using a separate profile:

```sh
./Launch-macOS.command --test-mission 'NY1_Chinatown:ny1+layer1' \
  --user-data-dir "$PWD/build_macos/gameplay-chinatown" --timeout-ms 120000
```

`NY1_Consite:ny1+layer1` selects the first post-car map. IDs must match the
authored [mission catalog](runtime/native/developer_missions.cpp). This option
requires an explicit `--user-data-dir` and cannot be combined with `--test-start`
or `--renderer-smoke`. Use a fresh directory or a separate copy of a profile;
mission loading follows the original profile/campaign path and may autosave.
Keep the fixed benchmark profile separate. `[TestMission]` messages report
readiness, the single queued request, its engine status, and deadline failures.
Loading a mission does not itself establish player readiness or qualify FPS.

For Finder launches, the app writes its log to
`~/Library/Logs/DarkRecomp/runtime.log`. Terminal launches print output in the
terminal. To retain a terminal-run log:

```sh
./Launch-macOS.command > build_macos/runtime.log 2>&1
```

Use `--renderer-smoke --timeout-ms 2000` to exercise native window/Metal
initialization without starting the game. This diagnostic does not qualify
gameplay, material fidelity, or audio.

The application enables these validated native requests by default:

| Request | Environment variable |
| --- | --- |
| Specialize an Always alpha comparison | `DARK_METAL_NATIVE_ALPHA_ALWAYS` |
| Optimize immutable RGBA textures for GPU access | `DARK_METAL_OPTIMIZE_TEXTURES` |
| Optimize fragment helpers while preserving split arithmetic (macOS 15+) | `DARK_METAL_CONTRACT_OFF_HELPERS` |
| Retain compatible color storage during depth-only passes | `DARK_METAL_RETAIN_DEPTH_COLOR` |
| Batch guest snapshot reads without removing per-read validation | `DARK_MAC_BATCH_GUEST_READS` |
| Cache tracked spans within a guest snapshot read lease | `DARK_MAC_GUEST_READ_SPAN_CACHE` |
| Batch stored-geometry and completed-binding metadata reads | `DARK_MAC_EXTRA_METADATA_LEASES` |
| Replace stored-draw outputs without copying disengaged optional payloads | `DARK_MAC_STORED_DRAW_INTO` |
| Request `USER_INTERACTIVE` QoS for preview producers | `DARK_MAC_FRAME_PRODUCER_QOS` |
| Limit logical bloom conversion to the dirty region | `DARK_METAL_LOGICAL_BLOOM_DIRTY` |
| Retain the encoder across eligible full stencil clears | `DARK_METAL_IN_ENCODER_STENCIL_CLEAR` |
| Retain the encoder across eligible partial stencil clears | `DARK_METAL_IN_ENCODER_PARTIAL_STENCIL_CLEAR` |
| Use the eligible complete cached-region read wrapper | `DARK_MAC_CACHED_FULL_READ_WRAPPER` |
| Bind a compact fragment bank for proven layouts | `DARK_METAL_COMPACT_FRAGMENT_BANK` |
| Copy eligible original10 presentations directly | `DARK_METAL_PRESENT_BLIT` |

The fragment-helper request defaults to `1` on macOS 15 or newer and `0` on
macOS 14. On macOS 14 the renderer retains the original helpers even if that
request is explicitly enabled; metadata still records the requested value.
The other fourteen requests default to `1` on all supported macOS versions.

An explicit environment value is preserved. Set a variable to `0` to disable
that request, for example:

```sh
DARK_METAL_RETAIN_DEPTH_COLOR=0 ./Launch-macOS.command
```

These are requests subject to each path's existing eligibility checks;
performance metadata records the effective requested values. Standalone
renderer tests retain their default-off baseline. Native BC textures
(`DARK_METAL_NATIVE_BC`), native reciprocal square root (`DARK_METAL_NATIVE_RSQ`),
query coalescing (`DARK_METAL_COALESCE_QUERIES`), and unused-depth omission
(`DARK_METAL_OMIT_UNUSED_DEPTH`) remain opt-in. Native BC sampling differs from
the current RGBA decoder for some non-endpoint colors and alpha thresholds;
it awaits comparison with original hardware before becoming a default.
The tracked-span cache applies only within a batched-read lease. Set
`DARK_MAC_GUEST_READ_SPAN_CACHE=0` to disable just that cache; setting
`DARK_MAC_BATCH_GUEST_READS=0` disables the lease and its cache together.

`DARK_MAC_EXTRA_METADATA_LEASES` defaults to `1` in the app and requests two
additional bounded read leases in stored-geometry liveness and completed
vertex-binding metadata capture. Set it to `0` to disable those two leases.
It requires batched reads to be enabled and uses the existing tracked-span cache policy.
It retains the individual range, protection, alias, and stability checks.
Performance metadata records `extra_metadata_leases_requested`; a request
does not imply activation when batching is disabled.

`DARK_MAC_FRAME_PRODUCER_QOS` defaults to `1` in the app. Set it to `0` to
disable the request. It requests `USER_INTERACTIVE`, relative priority zero,
once on each actual preview-capture producer thread, outside capture locks.
Before/after requested QoS and the setter result are logged. OS failure is
logged and execution continues; later guest/native scheduling requests remain
unchanged. This works independently of thread diagnostics. Metadata records
`frame_producer_qos_requested`; requested QoS does not establish effective
priority or core placement. Standalone helper/renderer fixtures retain their
default-off policy.

The Mac app enables the eligible cached read wrapper and compact fragment bank
as part of its measured full-quality profile. Other developer experiments below
remain off unless explicitly requested; explicit environment overrides are preserved.

- `DARK_METAL_ADJACENT_CLEAR_FUSION=1` requests eligible adjacent full clears
  as render-pass load actions; metadata records `adjacent_clear_fusion_requested`.
- `DARK_MAC_FIXED_SMALL_GUEST_COPIES=1` requests constant-length copies for
  validated tracked chunks of 1, 2, 4 or 8 bytes. Per-read protection/alias
  checks and the untracked Mach fallback remain; metadata records
  `fixed_small_guest_copies_requested`.
- `DARK_MAC_CACHED_FULL_READ_WRAPPER=1` requests a read wrapper for a complete
  range within one readable cached region, inside an existing same-thread
  lease with tracked-span caching. Alias edges, region splits and every
  ineligible case use the generic reader. It caches no values or permissions
  and is enabled by the Mac app; standalone callers default off. Metadata records
  `cached_full_read_wrapper_requested`.
- `DARK_METAL_VERTEX_CONSTANT_ARENA=1` requests a bounded Metal buffer arena
  for the 4096-byte vertex constant bank at slot 0. It copies a fresh bank
  into a slice owned by the actual command buffer; other constants and the
  legacy fallback remain unchanged. This constructor-fixed experiment
  defaults off; metadata records `vertex_constant_arena_requested`. The
  64 MiB limit covers owned buffer capacity across active, submitted and
  pooled pages together; it is not a process or driver-memory bound.
- `DARK_METAL_VERTEX_CONSTANT_ARENA_CACHE=1` requests reuse of the last
  immutable uploaded bank within the same encoder and command, after a fresh
  comparison of all 4096 input bytes. It requires the arena request and makes
  no reduction in guest capture or source validation. This constructor-fixed
  option defaults off; metadata records `vertex_constant_arena_cache_requested`.
- `DARK_METAL_COMPACT_FRAGMENT_BANK=1` requests a 1024-byte fragment constant
  binding for a proven 64-vector shader layout. It preserves all captured
  constant bytes and shader calculations while removing unused padding.
  Unknown declarations, dynamic or out-of-bank accesses, and unproven layouts
  retain the original 4096-byte zero-padded binding. The Mac app enables this
  request; standalone callers default off. Metadata records
  `compact_fragment_bank_requested`. Its performance
  counters distinguish actual compact/full uploads from binding-cache hits;
  uploaded bytes count API payloads, not total driver or GPU memory traffic.
- `DARK_METAL_CALIBRATION_DONTCARE=1` requests DontCare only for the fully
  overwritten display-calibration target. The measured pair was performance-neutral.

`DARK_MAC_PROFILE_THREAD_RUNTIME=1` enables diagnostic-only thread logging.
Each observing thread collects requested `KeDelayExecutionThread` intervals for
120 seconds from its first diagnostic use, emitting periodic cumulative snapshots
at most once per five seconds, plus window-end and cooperative guest-thread exit
snapshots. Relative
intervals use log2 bins in 100 ns ticks; zero and absolute UTC requests are
separate. Completed/APC/failed/unwound and cached/nested timer paths are counted.
Only requests begun within that window are counted; an outstanding request may
finish later. Long waits can delay emission, and a forced process exit may omit
a final snapshot.
The first preview-capture scope on each actual producer reports its full
64-bit thread ID and its own `pthread_get_qos_class_np` result. Further capture
observations sample the clock every 1024 scopes, report at most once per five
seconds, and stop after a separate 120-second capture window. That API reports
requested QoS, not effective overrides or core placement. The diagnostic flag does
not change timer precision, notifications, priority, affinity, or scheduling
policy. Use a separate diagnostic run rather than treating its timings as an
unmodified performance run. Metadata records `thread_runtime_diagnostics_requested`.

`DARK_MAC_PROFILE_WORLD_SNAPSHOT_CPU=1` enables a bounded diagnostic of
calling-thread CPU and host wall time around the native world snapshot observer.
This measures the observer container, including its nested native work; it does
not measure exclusive guest or AOT CPU cost. A single producer owns the sampled
records and publishes a sealed snapshot for the main thread to write, without
per-sample logging. The main thread writes `observer-cpu-diagnostic.json` in
the selected user-data directory through a private, exclusive stream. The
diagnostic defaults off. Metadata records
`world_snapshot_cpu_requested`; enabled or malformed diagnostic metadata prevents
FPS qualification while preserving the raw performance and completeness evidence.

`DARK_MAC_PROFILE_MAIN_WORLD_CPU=1` enables bounded, sampled main-thread CPU
timing inside native world draws. Four boundaries separate preparation,
geometry/attachment work, and encoding/bookkeeping; early returns and exceptions
retain their actual reached boundaries. It follows the renderer's existing
single-main-thread contract and checks ownership on sampled calls. It does not
make the renderer safe for concurrent foreign callers. The main thread writes
an immutable report to `main-world-cpu-diagnostic.json` in the user-data directory.
The diagnostic defaults off. Metadata records `main_world_cpu_requested`;
enabled or malformed diagnostic metadata prevents FPS qualification. Timings
include instrumentation and exclude outer command/proof finalization and the
public render autorelease-pool drain; they are not exclusive renderer or GPU time.
The diagnostic also records selected helper-buffer activity from the actual
compiled pipeline, together with binding attempts, completions, uploads, and
cache skips. Unknown reflection remains unknown. These counts do not certify
that a helper can be omitted and do not change shader or binding work.

`DARK_METAL_SKIP_INACTIVE_HELPER_BINDS=1` enables an experimental omission of
helper-buffer binding calls only when reflection for the actual selected pipeline
confirms that the buffer is unused. Unknown reflection retains the binding.
Payload construction and validation remain in place, and an omitted binding does
not change the cache of bytes actually bound to the encoder. The experiment
defaults off. Metadata records `inactive_helper_binds_requested`; binding counters
describe CPU encoding work rather than GPU completion or a performance benefit.

`DARK_MAC_TRACE_GUEST_THREAD_DISPATCH=1` enables a bounded diagnostic at the
original guest thread dispatch call sites. It records the actual target and
object/register context before the callee, together with the owning thread's
64-bit ID and requested QoS getter result. It performs no additional guest-memory
reads or QoS setters. These observations do not establish effective QoS, physical
core placement or a performance benefit. The diagnostic defaults off; metadata
records `guest_thread_dispatch_trace_requested`, and enabled or malformed values
cannot qualify FPS. Missing or exhausted trace evidence remains unknown.

`DARK_MAC_APPLICATION_THREAD_QOS=1` requests a one-time self QoS change only
at the identified application-system callback, after checking its original
dispatch context. It defaults off. A sealed report records the full thread ID,
getter and setter return codes, and requested QoS before and after the attempt.
These entry observations do not establish sustained or effective QoS or physical
core placement. The original callback runs exactly once regardless of whether
the request is enabled, applicable, or successful. Metadata records
`application_thread_qos_requested`; use matched control runs to assess benefit.
The opt-in path also preserves QoS capability when the identified worker receives
a redundant remote normal-priority request (old priority 0, new priority 0).
It retains the guest priority value and old-value return while omitting that
legacy host priority call. Opt-in application priority transitions are serialized
through the decision and bookkeeping. Self requests and every other priority transition
retain their original host calls. Bounded immutable priority records identify
the classified target and each observed bypass or other transition; an observed
other transition or dropped record prevents treating the trial as uninterrupted
preservation evidence. This remains an experiment, with no default change.

Window width and height retain their AppKit point units. The initial window
shrinks uniformly to fit the visible screen after titlebar/border space.
Fullscreen startup automatically uses the owning display's aspect ratio,
including ultrawide: a 3440×1440 screen with 1440p selected renders at
3440×1440. Explicit `--width` or `--height` keeps the requested aspect instead.
The saved render height still controls resolution independently of Retina scale.
Presentation uses an explicitly fitted Metal sublayer with black bars in a
larger or differently shaped window, including fullscreen and Retina backing
changes. Menu-pointer mapping uses that same fit. Resizing the window changes
presentation only: the requested native render targets and drawable pixel
dimensions remain fixed.

The bundle declares the games category and both Game Mode support keys:
`GCSupportsGameMode` for macOS 14 or newer and `LSSupportsGameMode` for macOS 26
or newer. These declare eligibility; macOS decides whether to activate Game
Mode at runtime, and fullscreen is required. See [Apple's DTS guidance](https://developer.apple.com/forums/thread/782343).
Performance metadata records `graphics.fullscreen_requested` from the saved
or command-line setting. It does not report actual fullscreen or active Game
Mode, and no performance benefit is inferred from the declaration.

For uncapped native 1440p measurements, use `--windowed --width 2560 --height 1440
--render-height 1440 --fps 0 --performance-log /path/to/new-capture.jsonl`.
Metal rasterizes the scene at 2560×1440 while the original game retains its
bounded resource allocation dimensions. The optional `--profile-engine` adds
CPU phase counters. Captures record unique completed game frames, menu state,
CPU stages, and matching GPU completion IDs. Analyze a capture with:

```sh
.venv/bin/python tools/analyze_macos_performance.py /path/to/new-capture.jsonl \
  --warmup-seconds 30 --duration-seconds 60 --target-fps 120 \
  --require-original-display-precision
```

The analyzer checks gameplay separately from the 3D menus and reports average
FPS, frame-time percentiles, rolling minimum FPS, and GPU completion coverage.
The requested target is accepted only when the full steady-frame criteria pass;
an uncapped setting alone does not establish that performance. For 120 FPS,
qualification requires at least 60 seconds, average and minimum rolling
one-second rates of at least 120, and a 99th-percentile interval no greater
than 8.333334 ms, allowing only integer-nanosecond timestamp quantization.
The canonical result is `steady_target_fps_1440p_verified`. The analyzer retains
its historical 300 FPS default and legacy result field; pass `--target-fps 120`
explicitly for the current target.
For the native 3440×1440 ultrawide target, launch fullscreen without explicit
window dimensions, select `--render-height 1440`, and analyze with
`--target-width 3440 --target-fps 120`. Width defaults to 2560 for historical
captures; an ultrawide result must explicitly pass the same full-frame gates
at its own native width. The legacy 300 FPS result remains specific to 2560×1440.
Detailed performance logs use a checked 1 MiB full buffer. The process-only
`DARK_MAC_FRAME_LOG_BUFFER_MIB=16` option selects a 16 MiB buffer for an I/O
comparison; `1`, an empty value, or an unset variable retains the default.
Other nonempty values fail before opening the log. Run metadata records the
actual buffer size after `setvbuf` succeeds. This changes neither frame clocks
nor periodic flushing and allocates nothing when logging is disabled.
At a diagnostic deadline, the host requests capture closure and continues
rendering queued parts through an actual producer boundary. SDK closure waits
for the original swap body to return and publish its receipt. Future observation
is then closed without stopping original guest execution. The host drains the
final frame and GPU work before closing the log; a closure timeout fails the run.
Normal gameplay preserves RGB10A2 through the original gamma calibration,
then applies AA/scaling/brightness before conversion to the BGRA8 drawable.
Calibration reads integer source texels, matching the original shader's `Load`;
same-sized AA-off output also uses direct texels. Scaling and AA retain sampling.
Run metadata records actual target and calibration formats. Current goal
qualification requires `--require-original-display-precision`; historical
captures retain their recorded scope. Engine profiling, GPU profiling, present-format tracing,
runtime thread diagnostics, world snapshot CPU diagnostics, guest thread dispatch
tracing and command timeline captures cannot qualify when their metadata reports
them active.
Strict qualification also requires matching owned source, encoder, and
successful GPU completeness evidence. Older captures without that evidence
remain raw comparisons. These counters do not establish full pixel parity.

`DARK_METAL_DISPLAY_FETCH=1` opts into an experimental display path on the
tested M4 GPU family. At original 10-bit precision, 100% brightness, AA off and
matching native extents, it performs calibration and display as two draws in
one render pass. Metal retains the RGB10A2 boundary between the draws; the
calibrated texture is still stored for readback. Other settings and unsupported
inputs use the existing display path. This experiment defaults to off and
requires matching pixel, ownership and gameplay performance checks before
promotion.

`DARK_METAL_PRECLEAR_STENCIL_DISCARD=1` requests an experimental stencil store
policy. A world encoder may defer its stencil store decision until the encoder
ends. The renderer discards stencil only when an immediately following full
stencil clear replaces the same owned surface. Other boundaries and uncertain
matches store stencil. Color and depth retain their existing store actions.
The policy defaults to off; action counters describe encoded decisions and do
not establish GPU bandwidth savings or an FPS improvement.

`DARK_METAL_TRACE_COMMAND_TIMELINE=1` enables a bounded CPU submission and GPU
command timeline. It records host times around command creation and commit,
then reads Metal's kernel and GPU timestamps during existing command retirement.
It adds no GPU commands, callbacks or waits. Capture starts at frame 7000 and
retains the next 512 submissions, including commands without a guest frame ID.
Developer overrides `DARK_METAL_COMMAND_TIMELINE_START_FRAME` and
`DARK_METAL_COMMAND_TIMELINE_COMMANDS` accept positive integers; the latter is
limited to 512. Output is deferred until all selected commands retire, or
explicitly marked partial at shutdown. Command intervals may overlap and
include stalls; interval coverage does not measure exclusive GPU busy time.

Development builds support an optional IR profile-guided compilation pilot
through `DARK_PGO_MODE=OFF|GENERATE|USE`; normal builds default to OFF.
GENERATE instruments the translated PPC, runtime and Mac platform libraries
with atomic counters. Its captures are diagnostic and cannot qualify FPS.
The uninstrumented application controller writes the profile once at normal
shutdown before `_Exit`, checks the write result, and never resets live counters.
Training includes startup and the recorded gameplay segment; it does not claim
an exact counter boundary while guest worker threads remain active.

Use separate build directories, isolated saves and an empty training directory.
Run tests with `LLVM_PROFILE_FILE` pointing to a separate discard directory.
`tools/profile_macos.py` freezes a completed training build, merges finalized
raw data, and verifies source, assets, AOT, compiler, commands and profile hashes.
USE requires a SHA256-named profile and its provenance manifest, checked before
selected libraries compile. The pilot retains the existing floating-point,
volatile-access and native override rules and adds no LTO. Its provenance does
not claim every SDK or third-party dependency byte; keep those inputs fixed.
Run metadata records build mode, profile SHA256 and whether instrumentation is
present. Only an uninstrumented build can qualify the requested frame rate.
The compiler workflow follows [Clang's IR profiling documentation](https://clang.llvm.org/docs/UsersManual.html#profiling-with-instrumentation).

`DARK_MAC_OBSERVER_SYSTEM_FENV=1` selects an experimental macOS floating-point
environment API path for the frame-evidence observer. It saves an opaque system
snapshot, checks the restored raw control and status registers, and falls back
to the existing raw restoration on failure or mismatch. The mode is fixed before
guest workers start and recorded in performance logs. It defaults off and has
no established performance benefit.

`DARK_METAL_STATE_LOOKUP_CACHE=1` enables an experimental cache for repeated
depth/stencil and sampler lookups. It is fixed when each renderer is created
and defaults off. Performance logs record its requested mode and lookup counters
separately from the other renderer policies. Slow requests count attempts;
confirmed updates refer to map-owned states. A last-applied frame of zero is
unassociated with a frame. Performance benefit requires a measured comparison.

`DARK_MAC_AUDIO_DEVICE_UID` optionally selects a Core Audio output device for the
game's own audio queue. Omit it to follow the system default. An explicit UID
must name a live device with output channels; an invalid selection fails rather
than silently choosing another device. This setting does not change the Mac's
default audio output. Device startup and real buffer completions must be checked
when diagnosing a virtual-output stall before using that route for training.

`DARK_METAL_NATIVE_DISPLAY_MRT=1` enables a development-only compatibility8
display experiment; it defaults off. With original gamma, AA off and brightness
100, it can write the retained calibrated image and native drawable in one pass.
It requires matching actual formats/extents and a native pixel-for-pixel child
layer with an integer backing offset. Unsupported settings, layout, queries or
pipeline creation retain the original path. The `MetalNativeDisplayMrtPerformance`
log reports actual application and fallback counts; run metadata records only
the request. GPU byte tests compare both outputs and held-frame/query behavior.
The normal original10 path retains both passes.
An enabled request alone is not evidence of a performance improvement.

`DARK_METAL_ORIGINAL10_DISPLAY_MRT=1` selects a separate, default-off original10
display experiment on the validated Apple M4 device. It preserves the stored
RGB10A2 calibrated image and explicitly reproduces its quantization before
writing the BGRA8 display output in the same pass. It requires original10,
brightness 100, AA off, captured gamma, and matching native source, calibrated,
and output texture extents. The Cocoa view may fit those unchanged native pixels
into a different window size; both paths use the same subsequent presentation.
Unsupported inputs retain the original display path. Run metadata records
`original10_display_mrt_requested`; `MetalOriginal10DisplayMrtPerformance`
reports actual application separately. Numerical equivalence and a requested
flag do not establish a performance benefit.

`DARK_METAL_IN_ENCODER_STENCIL_CLEAR=1` requests an experimental full-surface
stencil clear within a compatible open render encoder. The Mac app enables it
by default after two full-quality comparisons gained 7.1% and 7.4%; set the value
to `0` to use the original clear path. Standalone renderer fixtures default off.
Eligible clears retain the color and depth attachments and replace stencil with a
full-coverage draw; other clears use the original path. Metadata records
`in_encoder_stencil_clear_requested`, and application counters distinguish
eligible clears from fallbacks. Encoder retention alone does not establish a
performance benefit.

`DARK_METAL_IN_ENCODER_PARTIAL_STENCIL_CLEAR=1` separately requests reuse for
eligible nonempty partial stencil clears. The Mac app enables it as part of the
measured full-quality profile; standalone callers default off. It preserves the
original scaled scissor, finite clamped vertex depth, and stencil-replace draw.
Other inputs use the original path. The partial-clear application ledger does
not imply fewer draws: the original partial clear already draws a triangle.

`DARK_METAL_TRACE_PRESENT_FORMATS=1` emits bounded owned present-resource
provenance for diagnosing format/key/gamma linkage; use it only in diagnostics.

`DARK_MAC_TRACE_MISSING_TEXTURE=1` records bounded texture-capture and renderer
resource evidence from already-read data. It preserves missing-texture rejection
and never substitutes a resource. Run metadata marks the request as diagnostic;
these captures cannot qualify the performance target.

`DARK_METAL_PRESENT_BLIT=1` requests a direct copy for eligible
original10 frontbuffer presentations. The Mac app enables this request;
standalone callers default off. It requires distinct,
standalone RGB10A2 textures with identical full extents and no active visibility
query. Other presentations retain the shader transfer. The copy preserves the
10-bit calibration stage; counters report actual application separately from
the requested flag. Eligibility changes still require pixel and lifetime validation.

`DARK_METAL_VERTEX_PREFIX64=1` requests a development-only smaller vertex
constant bank for proven unskinned draws. It defaults off. Eligible shaders
retain the original first64 float4 rows and unchanged references; unknown
source forms, higher active references, skinning and unsupported layouts use
the full bank. Separate shader identities and reflected buffer sizes keep
the two layouts distinct. Pixel, binding-order and lifetime tests plus matched
gameplay measurements are required before enabling it by default.

`DARK_METAL_VERTEX_PREFIX128=1` separately requests the original first128
float4 rows as a 2048-byte vertex bank. It defaults off and keeps all reference
indices unchanged. The same complete source, bounds and reflected-layout
checks apply. With both prefix options requested, the smallest proven
requested bank is selected; other draws retain all256 rows. Counters report
actual 1024/2048/4096-byte application separately. Matched gameplay validation
is required before promotion.

The normal Mac app enables `DARK_METAL_LOGICAL_BLOOM_DIRTY=1` after pixel,
lifetime and paired performance validation. Standalone renderer fixtures
default off, and an explicit `DARK_METAL_LOGICAL_BLOOM_DIRTY=0` retains full
conversions. After the initial full conversion, the cache
recomputes cells touched by later resolves and retains the other converted
texels. Texture dimensions, formats, arithmetic and sampling stay the same.
Counters distinguish full conversions, partial conversions and clean reuse.

`DARK_MAC_RENDER_THREAD_QOS=1` requests user-interactive QoS for the Mac app's
main rendering thread after AppKit startup. It defaults off. A startup log
records the requested classes before and after the attempt, plus API errors;
macOS determines effective scheduling. Matched measurements are required
before enabling this experiment by default.

`DARK_MAC_SPARSE_WORLD_BANK_RESET=1` enables an experimental reset of only
written constant rows in private captured draws. It defaults off. A sealed
queue handle limits mutation to image attachments; public mutable captures
retain full-bank clearing. Unwritten rows keep their original zero bytes,
and failed partial copies remain dirty until recycling. Per-thread counters
report actual clearing work. Byte equality, ownership tests and matched
gameplay measurements are required before promotion.

`DARK_MAC_WORLD_CONTROL_BLOCK_CACHE=1` requests an experimental allocator
cache for captured-draw `shared_ptr` control blocks. It defaults off. The
original recycler runs at the last strong reference; control-block storage
becomes reusable only after the last weak reference. Exact type, count, size,
alignment and retention limits govern caching, with the standard allocator
handling other requests. Counters describe storage events and requested bytes.
Ownership tests and matched gameplay measurements are required before promotion.

`--anisotropy 1` preserves the game's captured sampler settings; values 2, 4,
8 and 16 request enhanced filtering for eligible surfaces. Omitting this
option retains the loaded setting. Capture metadata records the chosen value
so measurements with different filtering settings can be distinguished.

## Create a development package

After a successful native build, run:

```sh
.venv/bin/python tools/package_macos.py --jobs 4
```

The packager rebuilds and signs the current app, verifies its ARM64 architecture,
deployment version, system framework dependencies, resource seal, and source
fingerprint, then writes a new dated directory under `build_macos/packages/`.
That directory contains a development ZIP and its SHA256 checksum. Publication
uses an atomic directory rename so both files appear together.

The ZIP contains the app, launch instructions, license notices, and a build
manifest with executable and source hashes. Original game files and saves are
excluded. This creates a local development package; it does not notarize or
publish the app.

## Toolchain checks without a game dump

```sh
tools/build_macos.sh --toolchain-only --jobs 4
PYTHONPATH=tests .venv/bin/python -m unittest \
  test_setup_generator test_game_revisions test_recompile.RecompileTests \
  test_native_menu_text test_xex_image -v
```

These checks exercise synthetic instruction and source fixtures and the host's
AES provider. They do not build or test the original game. The Apple Silicon
GitHub Actions workflow runs this subset because original game files are not
distributed with the project.

`--generate-only` additionally validates the user's original executable and
produces the verified C++ translation without building the host application.
`--debug` selects an unoptimized Debug build.

## Platform details

Guest vector operations use SIMDe's native ARM/NEON implementation. Guest
floating-point rounding is mapped to ARM64 FPCR encodings, and native
compilation preserves ordered floating-point operations.

Apple Silicon has 16 KiB host memory pages. The Xbox's E physical-memory alias
has a 4 KiB offset that cannot be represented as a direct macOS memory mapping.
Guest scalar, vector, atomic, cache-zero and jump-buffer accesses therefore
resolve that alias to the identical backing through `PPCGuestPointer`. This is
address translation for the native game runtime; the executable code is
compiled ahead of time.

XEX decoding uses the built-in CommonCrypto AES provider. The XMA decoder is
built from the same pinned FFmpeg source and raw-frame patch as Windows, using
native static ARM64 libraries. The build retains codec source, patch,
provenance, and LGPL notices under `build_macos/deps/`.

The renderer compiles the original shader templates through pinned glslang,
SPIRV-Tools, and SPIRV-Cross into Metal shaders. Automated GPU tests cover
material compilation, textures and mipmaps, depth, alpha discard, clip and cull
planes, partial clears, resolves, and visibility queries across render passes.

Current limitations: SMAA and MSAA selections use an explicitly reported FXAA
fallback. Controller vibration, the Windows developer panels, texture-mod pack
workers, and detailed Windows capture tools are not implemented in the macOS
frontend. Full campaign and visual parity testing remain outstanding.
