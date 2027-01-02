# The Darkness Recomp

An experimental native Apple Silicon macOS port is available from source, using
ARM64 game code, Metal graphics, Cocoa, and native audio. See [macOS build and
validation notes](MACOS.md). The downloadable releases below remain Windows builds.

A native Windows x64 port of **The Darkness (Xbox 360)**. The original executable
is translated to C++ ahead of time and built into `DarkRecomp.exe` with a D3D11
renderer. The Windows build can also run through Proton on Linux.

**[Download for Windows](https://github.com/portingpete/The-Darkness-Recomp/releases)**
· [Controls](CONTROLS.md)
· [Linux & Steam Deck](STEAM_DECK.md)
· [Build from source](#build-from-source)
· [Troubleshooting](#troubleshooting)

> **Bring your own game dump.** Original game code, assets, and binaries are not
> included. You need the extracted files from a supported Xbox 360 copy, including
> its original `default.xex`. An ISO alone will not work.

## Download and play

**Requirements:** 64-bit Windows 10/11 and a graphics driver that supports
Direct3D feature level **11_0** or higher. Integrated and dedicated GPUs use
the same renderer.
The Windows release includes runtime and audio dependencies; no compiler, Python,
or separate audio setup is needed to play.

1. [Download the Windows release](https://github.com/portingpete/The-Darkness-Recomp/releases).
   Under **Assets**, choose `The-Darkness-Recomp-v...-windows-x64.zip`, then
   right-click it and choose **Extract All**. GitHub's **Source code** downloads
   are for building the project yourself.
2. Open **build_native/Release/DarkRecomp.exe**. On first launch, select
   **default.xex** in your complete extracted dump. The game remembers that
   folder. If you already copied your dump into **Darkness/**, it starts directly.
3. Open the same executable to play again. Use **Options > Video Settings**
   to change graphics and language.

From a terminal, use `DarkRecomp.exe --setup --rom "D:\Games\Darkness\default.xex"`
to remember a dump, or omit `--setup` for a single run. Use `--fullscreen`,
`--build-dir DIR` and `--help` for unattended launches. An external dump
uses **user-data/** in the release folder for new saves, settings and caches.
Existing profiles beside a dump remain available. **--build-dir** selects an
explicit profile directory. Use `--game PATH` with either an extracted
directory or its `default.xex`. When using a separate profile, pass the same
profile path on subsequent launches to reuse its saved dump selection.

### RecompLauncher

Select the extracted Xbox 360 **folder** containing `default.xex`,
`Content` and `System`. The included [launcher profile](recomplauncher.json)
starts DarkRecomp.exe directly. It uses the launcher's Proton on Linux.
During setup the same executable verifies the selected game revision and
prepares the achievement folder. It exits before opening a game window.
If the revision is unsupported, keep the reported SHA-256 and media ID
for your issue report and keep your game files private.
RecompLauncher keeps saves in **recompdata/saves/**, settings in
**recompdata/DarkRecomp.settings.ini** and disposable caches in
**recompdata/cache/**. The game reads this location from
`RECOMPLAUNCHER_DATA`, which the launcher converts to a Windows path under
Proton. An explicit `--user-data-dir` or `--build-dir` takes priority.

For a low-resolution start, choose **Display > Render resolution > 360p**
in RecompLauncher. At 16:9, that starting size lets you switch to 720p or
1080p in **Video Settings** during play. Some combinations require a
restart. See the [live resolution limits](CONTROLS.md).

To bring over an existing game, close it, back up both profiles, then copy
the **saves** directory and **DarkRecomp.settings.ini** from the old profile
into a fresh **recompdata** directory. Check the release folder, **user-data/**
or the parent of your external dump for the old profile. If both profiles have
progress, keep them separate and select the desired one with `--user-data-dir`.

**Moving saves to Linux or Steam Deck.** Keep the original backup. In the
new profile, use a regular folder named `saves` and a settings file named
`DarkRecomp.settings.ini`. Match the capitalization exactly. Proton can
read a folder called `Saves` while the launcher's backup misses it. If you
find both spellings, keep separate copies of each before choosing which
progress to use. Check the new backup for your checkpoints and settings.

On a laptop the game tries the high-performance GPU first.
Use `--gpu system` to follow the system preference or `--gpu power-saving`
to prefer the low-power GPU. Use **Gamepad** in Steam Input with
`--controller xinput` for a Steam Controller. For a direct DualSense
connection, disable Steam Input for the game and use `--controller dualsense`.
See [controller setup](CONTROLS.md) for automatic selection.

If the camera skips during turns while the frame rate stays steady, try
**Display > Frame queue > Paced** or `--frame-queue paced` on Windows or
Proton. This experimental option limits how far the engine can run ahead
and allows more small batches to queue within a frame. It can use more
memory. If performance drops, select **Buffered** or
pass `--frame-queue buffered` to restore the default. For uneven mouse
input, try **Controls > Mouse smoothing** or `--mouse-smoothing on`.

If the frame rate drops when you face an open area, try
**Display > Object draw distance > Very near** in RecompLauncher or pass
`--draw-distance 1000`. Distant props can disappear and some walls may look
darker. Restore **Near** (`--draw-distance 1500`) for the default view.

If a CPU core stays busy between frames, try **Display > CPU use between
frames > Wait for work (experimental)** or `--app-poll notify`. If frame
pacing gets worse, switch back to **Standard** (`--app-poll yield`).
See the [cemetery measurements](docs/validation/issue-143/README.md)
for both settings on Windows.

For stutters when facing a busy room, try
**Texture storage > Original BC** or `--texture-storage original-bc`.
This experimental option uploads compatible BC1 and BC3 textures in their
original compressed format. It can reduce GPU cache use and keeps a bounded
copy of source blocks in system memory. Some GPUs round colors and
transparency differently. If you see changes around cutout edges, select
**RGBA** or pass `--texture-storage rgba` to restore the default.
See the [Chinatown replay](docs/validation/issue-128/README.md) for the
measurements under texture cache pressure and how to repeat the test.

The first launch builds a local shader cache. On Windows and Proton, the
game can use up to three helper threads for this step, depending on available
cores and the graphics device. If startup runs low on memory, select
**Graphics > Shader compilation at startup > Single thread** or pass
`--shader-workers 0`. Values from 1 to 3 limit the number of helpers. These
threads exit before gameplay.

**Joyce delivery in Chinatown.** If the engine asks for a missing
`alltextures.000.xtc` or `alltextures.001.xtc` during the Butcher scene,
Windows builds can recover some reads from the original XDF and streaming
files. This can pause loading. The game keeps the recovered data under
`cache/scene-textures/` in a managed profile or `build_native/run/scene-textures/`
in the standard layout. This requires a drive that supports sparse files.
Your dump and saves stay untouched by recovery. If the scene still stops,
include the `[XDF]` lines, the last `[File]` error and the point in the
delivery when reporting it. The cache only serves verified ranges.

Keep the whole release folder together. See [START_HERE.txt](START_HERE.txt) for
the expected folder layout and help with startup problems.

## Features and controls

- Full gameplay with keyboard, mouse, and controller input, XMA audio, saves,
  and persistent achievement tracking.
- Native DualSense input over USB/Bluetooth, normal rumble and PlayStation
  button prompts. See [CONTROLS.md](CONTROLS.md) for connection details.
- Resolution, FOV, original Xbox gamma calibration and color profiles, bloom,
  frame cap, VSync, FXAA/SMAA/MSAA antialiasing, 16x texture filtering, and a
  draw distance for props in large open views. Near is the default.
  Original keeps the level's own distance limits.
- Remappable keys and mouse buttons, clickable menus, and adjustable subtitle size.
- **Experimental Alternate Movement** with faster response and stronger air steering,
  selected live in **Options > Controls > Movement Style**. Original is the default;
  occasional contact/camera snags remain under investigation. F5 developer options
  have a 0.25x-4x speed slider with its 1x default marked in the center.
  Video Settings has an FOV slider from Original to 120 degrees.
- Optional light flicker reduction, applied live from Video Settings or selected
  in the settings launcher; original light animation remains the default.
- Language selection and support for the original disc revision and the
  [Russian localization identified in issue #37](https://github.com/portingpete/The-Darkness-Recomp/issues/37).

The mouse captures automatically when keyboard/mouse gameplay starts or resumes
after a menu. Click the game window to recapture after a manual release or Alt-Tab.
**F1** shows controls, **F2** toggles capture, and **Esc** releases it.

Use **Options > Video Settings** for graphics and **Options > Controls > Keyboard
bindings** to remap inputs. `LaunchWithSettings.cmd` uses the game's remembered
dump location and profile. For a separate profile, launch it with the same
`--game PATH` and `--user-data-dir DIR` arguments you use to play. Choose a
different dump with `LaunchWithSettings.cmd --setup`. The game remembers it
after verifying the executable. See [CONTROLS.md](CONTROLS.md) for the full
input and settings guide.

<details>
<summary>Menu settings, languages, achievements, and developer tools</summary>

**Subtitles.** **Options > Subtitles > Subtitle Size** adjusts dialogue subtitles
from 50% to 200% and applies immediately in game. The default 100% retains the
original text size; the setting is saved for the next launch.
Higher-resolution subtitles use scalable Arial glyphs with grayscale antialiasing,
while retaining the game's spacing, wrapping, fades and outlines. Original bitmap
glyphs remain the fallback when the system font or a character is unavailable.
Encoded alphabets require a verified font atlas, independently of the executable's
language. Other translations retain their original bitmap subtitles.

**Menus and bindings.** Click menu choices to select them; the mouse wheel also
changes choices and **E** confirms. Use **Options > Controls > Keyboard bindings**
to remap gameplay keys and mouse buttons.
The five-page game menu supports primary/secondary keys, clear, defaults, and Save/Cancel.
Page 5 configures dialogue-choice controls independently of weapon switching;
the same keys and wheel directions can be used in both contexts.
**Exit Game** in the pause or main menu closes the game after confirmation.

**Achievements.** Choose **Extra Content > Achievements** in the main menu to see
the original achievement list. Gameplay unlocks persist in `saves/achievements.dat`.
The list uses your game dump's achievement text and selected language;
multiplayer achievements require their original gameplay conditions.
Xbox Live synchronization is unavailable.

When RecompLauncher enables an achievement session, the game shares its
native achievement list and saved unlocks through the local session. It
reports a new unlock once the save succeeds. The launcher decides whether
achievements are available for your account. Under Proton the launcher can
read **recompdata/achievements/545407EE.toml**. This file is a copy of
progress for the launcher. Keep **saves/achievements.dat** with your saves.
If the launcher is watching another port's folder, run its setup again with
your DarkRecomp profile. Setup creates an empty progress file only if the
file is missing. The launcher checks **recompdata/.1414793198.1** to see
whether setup completed. This separate receipt contains no player data.
Keep the extracted Xbox 360 folder available for every launch.
To run setup manually from the release folder, use
`build_native\Release\DarkRecomp.exe --prepare --game-dir "D:\Games\Darkness" --user-data-dir recompdata`.
Scripted runs and developer actions make native sessions casual and stop
live progress export under Proton.

**Combat assists.** In RecompLauncher, choose **Accessibility > Combat assists**
to start with invincibility, infinite ammo, or both. The command-line switches
are `--invincible` and `--infinite-ammo`. Both start off by default.
Assisted sessions follow the achievement rules above.

**Developer tools.** Press **F5** for mission selection, player speed,
invincibility, noclip, all Darkness abilities, and maximum Darkness level.
Enable the F6 resolution shortcut there to allow live 720p/1440p switching;
the shortcut starts off. Mission loading and Darkness grants can autosave;
see [CONTROLS.md](CONTROLS.md#developer-tools) before changing progression.

**Languages.** Choose **Language** in **Options > Video Settings** or the settings
launcher: System default, English, German, French, Spanish, or Italian. In-game changes
take effect after restarting. See [CONTROLS.md](CONTROLS.md) for language overrides
and the full input guide.

The original supported disc executable and the Russian localization identified
in [issue #37](https://github.com/portingpete/The-Darkness-Recomp/issues/37) are
recognized automatically. Copy all files from the matching dump, including its
own `default.xex`. The Russian localization uses the game's English content
slot: choose **English**, or **System default** on Russian Windows. Its translated
text, fonts, and audio come from that dump.

The added in-game PC menus also use Russian with that dump: video settings,
keyboard and mouse bindings, and Exit Game. Their translation source is
[assets/localization/native_menu_ru.json](assets/localization/native_menu_ru.json).
See [the translation guide](assets/localization/README.md) to improve the wording
and rebuild the menus.

</details>

## Steam and Linux

Add the Windows executable to Steam using the instructions below. On Linux and
Steam Deck, the Windows build runs through Proton. Some releases include an
AppImage installer; see the [Linux and Steam Deck guide](STEAM_DECK.md) for setup.
**Steam Deck gameplay and performance remain unverified.**

<details>
<summary>Add the Windows release to Steam</summary>

In Steam, choose **Games > Add a Non-Steam Game > Browse** and select
`build_native/Release/DarkRecomp.exe` in the extracted release. Set **Start In**
to the extracted release folder and leave **Launch Options** empty. Sound and
normal gameplay are enabled by default. Keep the whole release folder together.

The shortcut must target the game executable so Steam can follow the running
game for its overlay, Steam Input, and session status. If you already added
`Launch.cmd` or `DarkRecompPreview.exe`, edit that shortcut's **Properties** to
use `DarkRecomp.exe` and remove `--sound` from Launch Options. The optional
`tools/add_steam_shortcut.py` helper preserves existing shortcuts; it does not
retarget them automatically.

</details>

<details>
<summary>Run the Windows build on Linux through Proton</summary>

For releases that provide a `The-Darkness-Recomp-vX.Y.Z-steam-deck-x86_64.AppImage`
asset, download it from [Releases](https://github.com/portingpete/The-Darkness-Recomp/releases)
in Steam Deck Desktop Mode. Mark it executable in Dolphin's **Properties >
Permissions**, then open it and select your extracted game dump. The wizard
installs the Windows release with verified UMU and GE-Proton downloads into
**The-Darkness-Recomp-data/** beside the AppImage. It requires Python 3.10+,
KDialog or Zenity, and writable Linux storage.

Open the same AppImage to play again. You can also extract the matching
**.tar.gz** and run **AppRun**. Both formats accept the same setup and game
options. [Linux setup, CLI examples and updates](STEAM_DECK.md#appimage-installer-in-desktop-mode)

The Windows build can run through Proton on Linux. `Launch.sh` and the file I/O
compatibility fixes were tested with GE-Proton11-7 in Ubuntu 24.04 under WSL2.
The opening level rendered with audio and created checkpoint saves; memory,
file I/O and save-storage tests passed. Visible camera movement and completion
of the opening tutorial were not confirmed. Steam Deck gameplay and performance
remain unverified; a native Linux build is not available.

For automatic setup from Windows with Ubuntu in WSL2, double-click
**SetupLinux.cmd**, then **PlayLinux.cmd**. The installer copies the game to
Linux storage and preserves that copy's saves and settings on later updates.
See [STEAM_DECK.md](STEAM_DECK.md) for prerequisites, options, Steam shortcuts
and the verified test scope.

</details>

## Updating

**To update without compiling,** close the game and extract a newer Windows
release ZIP into your existing game folder, replacing the included program files.
Keep your game dump and your entire profile, including `saves/` and
`DarkRecomp.settings.ini`. An external dump can have its profile in
`user-data/`. RecompLauncher uses `recompdata/`. You do not need to rebuild.

To check only published releases with the release updater, run:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File tools\update_release.ps1
```

**When upgrading from v0.1.10 or earlier, extract the new Windows ZIP once.**
The old updater rejects the added `recomplauncher.json` file. Preserve
your game dump, saves and settings. If RecompLauncher manages the install,
use its Update action. Both built-in updaters skip managed launches.

**LaunchWithUpdates.cmd** instead builds and installs commits from the official
`main` branch before playing. It requires the [build tools below](#build-from-source)
and a complete supported game dump. The main branch can be older than a preview
release. To keep the downloaded version, start `DarkRecomp.exe` or `Launch.cmd`.

<details>
<summary>Commit updates and source checkouts</summary>

Close the game before updating. For downloaded installations, the updater keeps
a source clone in **build_native/updates/source-build/source/** and copies
your selected dump there. To reuse a previous external cache, pass its full
source directory to **-SourceRoot** in **tools/update_commits.ps1**.
Allow space for another game copy and compiler outputs. The first build
can take several minutes.

The updater preserves game files, saves, achievements, and settings. It tests the
build and verifies the resulting package and files with SHA-256 hashes before
installing. Recovery copies and build logs are kept under **build_native/updates/**.
Network failures still
let you play the installed version; build failures stop the update and leave the
previous program files available through **Launch.cmd**.

**LaunchWithUpdates.cmd** also updates source checkouts. The checkout must be
clean and able to fast-forward to official `main`; it preserves local edits and
commits and refuses divergent histories. It rebuilds and tests the selected
commit before marking the installed program current. Alternatively, pull and
build manually:

```powershell
git pull --ff-only
powershell -ExecutionPolicy Bypass -File tools\build.ps1
```

Keep your game dump and existing build directory. Unchanged generated files
retain their timestamps so the native build can reuse previous compilation work.

If an older setup stopped with `AOT gate: Generator failed (0)`, these same
commands install the missing generator patches and regenerate the output.

</details>

## Build from source

For Windows, install Git, Visual Studio 2022 with the **C++ and ClangCL tools**,
CMake 3.24+, Python 3.11+, MSYS2 MinGW64 GCC and `make` at `C:\msys64`, and
standalone LLVM at `C:\Program Files\LLVM` (including `llvm-lib.exe` for audio).
Alternate movement and the resource-worker notification helper require Rust with
the `x86_64-pc-windows-msvc` target and `rustc` on PATH (tested with Rust 1.90).
These two helpers have no Cargo dependencies. The DualSense backend and
XDF texture reader also require Cargo on PATH. The build uses the versions
in each crate's `Cargo.lock`. Configure `-DDARK_RUST_RESOURCE_WAIT=OFF` to
use the original resource polling path. Other libraries still require Rust.
Allow approximately 15 GB free. The first build requires an internet connection.

1. Copy your complete original extracted dump into `Darkness/`. Keep the included
   `darkness_switch_tables.toml`; other game files are not committed.
2. Run the build command below. It sets up dependencies, generates the C++
   translation and XMA codec, compiles, and runs the tests.
3. Double-click **Launch.cmd**. Windows output is in `build_native/Release/`.

```powershell
powershell -ExecutionPolicy Bypass -File tools\build.ps1
```

The build downloads pinned XenonRecomp source and applies the bundled Darkness
patches automatically. Checkouts from the older setup instructions are supported.

See [CPU capture and resource-wait changes](docs/performance/cpu-resource-waits.md)
for validation scope, diagnostic comparison modes, and runtime rollback.

<details>
<summary>Game-file layout and revision checks</summary>

Copy every file and folder from your dump, including any language content:

```text
Darkness/
  default.xex                  # Original encrypted executable
  Content/                     # Plus all other content folders from your dump
  System/                      # Engine shaders and system data
  darkness_switch_tables.toml   # Already included in the repository
```

Copy the original extracted files into **Darkness**, then launch the game.
The runtime uses Windows' built-in AES provider to decode `default.xex` and
expand its zero-filled blocks in memory. It checks both the original file and
decoded image against an approved pair of SHA-256 hashes before executing game code.
The Russian executable shares the same translated code, imports and TLS layout;
its localization data remains intact. Startup menu overrides also preserve the
dump's cached strings and fonts.
The source generator also reads the original `default.xex` directly.
Any approved executable can be used to build the shared translation.
Older `_uncrypted.xex` and `basefile.exe` files may remain in the folder; they
are not read.

The game checks the supported revision automatically at launch; no manual hash
check is needed. If it reports `default.xex differs from the supported AOT revision`,
your dump uses a different revision or a modified executable. This does not by
itself mean your extraction is corrupt. The diagnostic lists the received file's
SHA-256 and byte size, then the supported revision names and hashes from the
[revision catalog](config/game_revisions.toml). Include your disc/media ID and
the newest `build_native/run/desktop-*/runtime.log` when reporting the problem.
Do not post game files.

</details>

<details>
<summary>Launchers and diagnostic recording</summary>

- `Launch.cmd` — Play with sound
- `Launch.cmd low-upscaled` — Render at 432p with your saved visual settings and upscale to fullscreen. If 1080p60 is unavailable, use the current desktop resolution and refresh rate.
- `Launch.cmd low-native` — Render at native 1080p with reduced detail, shorter draw distance, and bloom disabled
- `Launch.cmd quality-native` — Render at native 1080p with your saved visual settings
- `LaunchWithSettings.cmd` — Choose settings and language, then play with sound
- `LaunchWithUpdates.cmd` — Check for updates, then play with sound
- `LaunchStallProfiler.cmd` — Play with sound and record runtime stalls in the runtime log
- `Launch.cmd mute` — Play muted
- `Launch.cmd preview` — Engine preview build (muted by default)
- `Launch.cmd stutter` — Play with sound while recording slow-frame timings
- `LaunchFrameDrops.cmd` (`Launch.cmd frame-drops`) — Short run that records every frame for frame-drop analysis
- `Launch.cmd performance` / `render-profile` / `steady-60` — Diagnostic recording runs
- `Launch.cmd help` — Full usage

Extra arguments reach the game untouched, e.g. `Launch.cmd play --fps 120`.

The three 1080p presets request a fullscreen 1920×1080 display at 60 Hz,
enable the FPS counter, and target 60 FPS. The launcher restores the previous
desktop mode when the game exits. Actual frame rates depend on the scene and GPU.

**Optional Vulkan translation on Windows**

Place a matching pair of trusted **64-bit DXVK** `d3d11.dll` and `dxgi.dll`
files in a new `dxvk` subdirectory next to `DarkRecomp.exe`. Keep both DLLs
inside that subdirectory so they load only on request. Use
`Launch.cmd play --graphics dxvk` to try Vulkan, then omit the flag to return
to the default D3D11 path. The game loads these libraries as executable code.
Use only a pair you trust. A missing pair or graphics module already loaded
by another component can prevent selection. Proton users should keep their
existing DXVK setup and omit the flag. The optional Windows backend keeps
logs and shader data under `user-data/cache/dxvk` beside the release, or
under `cache/dxvk` in the selected profile. Existing `DXVK_LOG_PATH` and
`DXVK_SHADER_CACHE_PATH` settings take precedence. Frame generation is unavailable.

To report a combat slowdown, run `LaunchFrameDrops.cmd`. Press **F9** after a
quiet stretch and again after a few seconds of close-range fighting. On exit,
the run folder contains `frames.csv` and `game.log`. With Python installed,
`report.txt` shows the median, 95th percentile, worst frame time, and number
of slow frames for the three seconds leading up to each marker. Include the
level and what was happening at each press when sharing the recording.

Downloaded releases supply `LaunchStallProfiler.cmd` and `LaunchShadowCapture.cmd`
in the ZIP ending in `-windows-x64-debug-launchers.zip`. Extract it into the installed
game folder, beside `Launch.cmd`. These launchers are also in source checkouts.

For runtime hitch diagnostics, use `LaunchStallProfiler.cmd`, reproduce the hitch,
then close the game. The newest `build_native/run/desktop-*/runtime.log` includes
`[STALL]` reports for frames over 16.67 ms and runtime/HLE calls over 2 ms,
`[WAIT]` details, and the largest slow-frame contributors. The launcher uses
your saved game settings. Profiling is disabled by default; set
`DARKRECOMP_STALL_PROFILE=1` to enable it for another launch, or use
`tools/run_native.py --stall-profile` for a bounded development run. Calls made
for every world draw are not timed at level 1, so busy scenes keep their normal
speed while profiled; `DARKRECOMP_STALL_PROFILE=2` times them too (about 20%
slower engine frames in busy views). Build with
`-DDARK_STALL_PROFILER=OFF` to exclude the profiler completely.
For engine freezes that last longer than a frame, `DARKRECOMP_STALL_WATCH=80`
adds a `[StallWatch]` report per stall over 80 ms. Each report gives every
thread's Windows scheduling state (running, ready or waiting, and why), its CPU
time within the sampled window and the guest call stacks (see `RENDERING.md`).

</details>

<details>
<summary>Tests, release packaging, and project layout</summary>

**Tests**

The build already runs the full suite. To re-run it later:

```powershell
ctest --test-dir build_native -C Release --output-on-failure
```

**Release packaging**

Before publishing, complete the [release validation gates](https://github.com/portingpete/The-Darkness-Recomp/blob/main/docs/RELEASING.md),
including a cold-cache Proton/DXVK game run for Linux/Steam Deck artifacts.

Maintainers can build, test, and package a Windows ZIP with:

```powershell
python tools/package_release.py --version v0.1.7
```

Run from a clean, committed checkout with the build prerequisites installed.
The Windows ZIP, optional debug launchers ZIP and their SHA-256 checksums
land in `build_native/releases/`. The Windows ZIP includes the normal launchers,
runtime dependencies, notices, and audio-library source. Diagnostic launchers
are only in the separate ZIP, with instructions for extracting it beside
`Launch.cmd`. Game dumps, saves, settings, build tools, and diagnostic logs
are excluded from both packages.

To package the Steam Deck installer on Linux from that Windows ZIP, see
[the AppImage packaging instructions](STEAM_DECK.md#build-the-installer-appimage-maintainers).
The packager validates the release manifest and hashes, bundles the current
setup engine with the released Windows payload, and uses locally supplied
AppImage tools.

**Project layout**

- `app/` — Windows entry points and display settings
- `assets/` — Button prompts and PC menu localization
- `cmake/` — CMake helpers
- `config/darkness.toml` — Translation configuration
- `renderer/` — D3D11 backend and engine scene reconstruction
- `runtime/` — Native kernel, audio, input, XMA, and filesystem bridges
- `tools/` — Translator driver, `build.ps1`, shader/menu/XMA codegen
- `tests/` — Native and contract tests run by CTest

</details>

## Troubleshooting

- **Graphics startup failure.** Check the newest `build_native/run/desktop-*/runtime.log`.
  If the default GPU cannot create the required D3D11 device, the renderer tries
  the available hardware adapters. Include the GPU model, driver version, and
  log when reporting a failure. On Windows, `dxdiag` lists the feature levels
  for each GPU on its Display or Render tab.
- **Missing files or DLLs:** extract the whole release and keep the launchers and
  `build_native/` together. Check the [folder layout](START_HERE.txt).
- **Unsupported revision:** if startup reports `default.xex differs from the
  supported AOT revision`, your dump uses a different revision or modified
  executable. When [reporting an issue](https://github.com/portingpete/The-Darkness-Recomp/issues),
  include your edition and the rejection message from the newest
  `build_native/run/desktop-*/runtime.log`. The message includes the file size,
  SHA-256 and, when available, the title ID, media ID and version fields
  from the executable header. These fields identify the copy for diagnosis.
  A matching media ID alone cannot establish compatibility.
  From a source checkout, run `python tools/check_game_revision.py /path/to/default.xex`
  with Python 3.11 or newer. Linux also needs the Python `cryptography` package
  for encrypted files. Share the resulting JSON and keep game files private.
  The optional `execution_info` block uses eight hexadecimal digits per
  field. It can remain available even when image decoding fails.
  `matches_aot_profile` compares translated code and loader requirements.
  `approved` also requires the exact executable and decoded image pair in
  [the catalog](config/game_revisions.toml). The check only reads the file
  and exits with status 1 for unapproved revisions.
  The [Games on Demand revision with media ID 20FB0D97](https://github.com/portingpete/The-Darkness-Recomp/issues/151)
  has a different executable and remains unsupported. With a current release
  manifest, Linux setup checks the executable before copying the game or
  downloading compatibility tools. The game verifies it again on every launch.
- **Save recovery.** Close the game and back up the whole profile first.
  Campaign progress is in `saves/00000001_DEFAULT/`. Each checkpoint, chapter
  and player profile file is written separately. The host keeps the previous
  file until it has the new data and final file length. An interrupted write
  may leave a `_xcontent.meta.tmp.*` file in `saves/`. These files can
  contain padding or incomplete data. Leave them out of any restore.
  If the game replaced the entire container, look for an earlier copy in
  `saves/_xcontent.replaced.*/00000001_DEFAULT/`. On long Windows paths, look
  for a folder such as `saves/_old123ABC/`. Its name ends in six hex digits.
  Copy the whole recovery folder, including `_xcontent.meta`, to a fresh
  profile as `saves/00000001_DEFAULT/`. Launch with `--user-data-dir`
  pointing to the new profile.
- **Stutters or hitches:** use the optional diagnostic launchers described above
  and include the resulting runtime log.

<details>
<summary>Compatibility with other games and title updates</summary>

This executable ports **The Darkness**, using translated code and engine
integration for its supported Xbox 360 revision. It cannot load another Xbox
game by replacing the files or changing a hash. Supporting a different title
requires its own translation configuration, runtime integration, renderer,
and testing. The upstream XenonRecomp toolchain is a starting point for that
work.

**Title Update 1 and DM Haunt** are tracked in
[#88](https://github.com/portingpete/The-Darkness-Recomp/issues/88).
Keep the original disc dump intact. This build does not apply Xbox 360
title-update packages or load the DM Haunt multiplayer map. A changed
executable needs its own verified entry in the revision catalog. If the
translated code or loader requirements change, it also needs its own
translation. Multiplayer is unavailable.

</details>

## Documentation

- [Getting started](START_HERE.txt) — release folder layout and startup help.
- [Controls and settings](CONTROLS.md) — bindings, launcher options, languages,
  and developer tools.
- [Linux and Steam Deck](STEAM_DECK.md) — AppImage installation, Proton setup,
  diagnostics, and validation scope.
- [Rendering](RENDERING.md) — renderer internals and frame pacing.
- [Translation guide](assets/localization/README.md) — edit and rebuild PC menus.
- [XWC audio tool](tools/xwc_audio/README.md) — bank inspection, XMA export, timing checks and experimental PCM replacement packs
- [DDS texture tool](tools/texture_mods/README.md) — RGBA8 DDS helper and experimental world texture packs; one 2x wall replacement verified in-game
- [Video pack tool](tools/video_mods/README.md) imports timed WMV3 and Theora replacements for the optional read-only loader.
- [Bonus TV importer](tools/video_mods/README.md#add-the-bonus-tv-programmes-from-a-local-ps3-copy) adds the PS3 programmes to a private Xbox game copy. Playback testing is in progress.

## License and credits

GPLv3 — see [COPYING](COPYING), matching the upstream
[UnleashedRecomp](https://github.com/hedge-dev/UnleashedRecomp) /
[XenonRecomp](https://github.com/hedge-dev/XenonRecomp) toolchain this port builds on.

Development includes assistance from OpenAI Codex.
