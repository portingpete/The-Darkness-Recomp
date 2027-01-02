# Native keyboard and mouse controls

**Movement options:** In **Options > Controls > Movement Style**, choose
**Original** or **Alternate Movement** with Left/Right, the mouse wheel, or
confirm. Changes apply immediately and save for the next launch. Original is
the default.

Alternate Movement uses a 198-unit/second run speed, quick starts and stops,
normalized diagonals and stronger air steering. Hold **Alt** to walk at 99
units/second; remap Walk on the final Keyboard Controls page. Shift retains
Zoom. Crouching halves speed. The jump eases smoothly around the apex; softer descending gravity
and a fall-speed limit ease the return to the ground. Its camera keeps a level horizon. The original
eye position, crouch pose and camera collision still apply. Scripted movement, ladders, swimming and noclip use
their original handling.

**Alternate Movement is experimental.** Some contact/camera snags remain under
investigation. F5 > Player Speed scales horizontal movement in either style from
0.25x to 4x; 1x is the center line and retains the speeds above. This remains a
session-only developer option. Jump impulse
and gravity are independent of this slider. Click or drag the track, or use
Left/Right. Video Settings > FOV uses the same slider interaction:
Original is the minimum at the far left, and the maximum is 120 degrees.

The saved preference is `[Game] MovementStyle=original|alternate` in
`DarkRecomp.settings.ini`. Existing `doom` selections load Alternate Movement;
removed `hl2` selections and invalid values load Original.
See [movement notes](https://github.com/portingpete/The-Darkness-Recomp/blob/main/docs/MOVEMENT.md)
for integration details and limits.

Run `Launch.cmd` for audio, or `Launch.cmd mute` for a muted game.
Keyboard/mouse play captures the cursor as soon as Continue or a confirmed New
Game starts loading. Camera movement begins when the gameplay client is ready;
mouse movement during loading is discarded. Escape and Alt-Tab release capture.
The first controller you use while the game is focused shares the keyboard
and mouse profile. Press a button on the pad you want to play with. An idle
pad in a lower Windows slot can yield to an active pad. Once selected, that
controller stays assigned until you disconnect it.

Use `--controller auto` (the default) for both backends. For a Steam Controller
or Steam Deck, select the **Gamepad** layout in Steam Input and use
`--controller xinput`. For direct PS5 input over USB or Bluetooth, disable
Steam Input for this game and select `--controller dualsense`. RecompLauncher
offers the same options under **Controller input**.

DualSense controllers can connect directly over USB or Bluetooth. Cross confirms
and Circle goes back; Options pauses, and Create or a touchpad click supplies the
original Back action. Both sticks, analog triggers, shoulder buttons, stick
clicks, the D-pad and normal rumble are supported. PlayStation button prompts
appear after using the controller. Adaptive triggers and advanced haptics are
outside this first pass.

For direct DualSense input, use the controller without an XInput remapper such
as DS4Windows or Steam Input. If Windows lists a paired Bluetooth controller but
the game does not respond, wake it with the PS button or try a USB data cable.
Run `LaunchWithSettings.cmd` to choose video options and language before the game
opens, then play with audio. It reads and saves `DarkRecomp.settings.ini`, so
the pre-game launcher and in-game Video Settings share your choices.
Choose **Exit Game** in the pause or main menu and confirm to close the game,
or close its window. `Launch.cmd preview` and
`build_native/Release/DarkRecompPreview.exe` still default to muted;
the preview executable also accepts `--sound` or `--mute`.

Choose **Extra Content > Achievements** in the main menu to view achievement names,
descriptions and unlock status. Select a row to read its details; **Esc** returns
to the menu. The Xbox achievement screen opens a native viewer with earned points
and a **Close** button. Progress is saved locally in
`saves/achievements.dat`; keep that file when updating the port.

Normal launchers record lightweight slow-frame timings in their runtime log.
Automatic screenshots are disabled during normal play; use the preview executable's
`--capture-frames` option when diagnostic BMP captures are specifically needed.

Use `LaunchStallProfiler.cmd` to identify runtime hitches while playing with sound
and your saved settings. Close the game after reproducing the hitch, then open the
newest `build_native/run/desktop-*/runtime.log`. `[STALL]` lines report frames over
16.67 ms, runtime/HLE calls over 2 ms, and the largest contributors to a slow
frame. `[WAIT]` lines include duration, thread ID, guest PC/caller, function, and
the waited object or fence when available. Sections cover guest code, rendering,
audio, file I/O, waits, and Present. Profiling starts disabled; the launcher enables
`DARKRECOMP_STALL_PROFILE=1` only for its run. Extra game arguments are accepted.
Frame totals include normal pacing and VSync waits. Contributors use exclusive
wall time and show the frame thread separately from workers; concurrent worker
times can sum to more than the frame total. `pending=1` identifies a call still
in progress at the frame boundary. `dropped` or `incomplete_thread_intervals`
indicates that a bounded buffer or snapshot could not retain every observation.

For a requested rendering-stutter diagnostic, use `Launch.cmd render-profile`.
It records active render-thread instruction samples and their rendering phase in
`build_native/run/render-profile-*.log`. Close the game to finish recording. This
mode adds measurement overhead; use the normal launcher for regular play.

To record a gameplay stutter for later analysis, use `Launch.cmd stutter`.
It plays with sound under your saved graphics settings (no captures, no profiling),
auto-skips intro videos, and writes lightweight slow-frame timings to
`build_native/run/stutter-*.log` plus a slow-frame count at the end.

To find out what is causing frame drops, use `LaunchFrameDrops.cmd` (the same as
`Launch.cmd frame-drops`). Play for a minute or two where frames drop and press
**F9** right after each drop you notice. Each run writes a folder
`build_native/run/frame-drops-*` containing `frames.csv` (one row per presented
frame), `game.log` (runtime log with slow-frame stall reports) and, when Python is
installed, `report.txt` from `tools/analyze_frame_drops.py`. See RENDERING.md,
"Frame-drop timeline", for the columns.

Both launchers default to borderless fullscreen using your monitor's aspect ratio,
including ultrawide and 32:9 displays. **Alt+Enter** switches between fullscreen
and a resizable window. Gameplay expands horizontally; movies keep their
original proportions. Resizing the window fits the current image without
stretching. Restart on a different monitor to select its aspect ratio.

The internal render height defaults to 720 pixels. Video Settings offers 360p,
480p, 540p, 600p, 720p, 1080p, 1440p and 2160p. On Windows, the game switches
live when the new size is exactly 1×, 2× or 3× the current game buffers in
both dimensions. At 16:9, a game started at 360p can switch to 720p or 1080p.
A game started at 720p can switch to 1440p or 2160p. A move from 720p to
1080p needs a restart, as does a change in aspect mode. The game displays a
message when a restart is needed.
`--windowed --width 2560 --height 1080` selects
a window size and aspect ratio. Internal rendering supports up to 4096 x 2160,
preserving aspect at the width limit and rounding to supported game dimensions.

Open **F5** and check **Enable F6 resolution shortcut**, then press **F6** during
play to switch between **720p and 1440p** without reloading the level. The shortcut
starts disabled each launch; unchecking the option also cancels a pending switch.
A brief message shows the new resolution, which saves
automatically. The switch preserves the launch aspect ratio and existing game
buffers. It requires a game buffer 720 pixels high and at most 2048 pixels
wide, so doubling the width stays within 4096 pixels. This includes 16:9 launches at
720p, 1440p or 2160p, and typical 21:9 launches at 720p or 1440p. Other launch
resolutions or capped wide aspects show an unavailable message; choose 720p
before launching on a normal or 21:9 display to enable it.

Open **Options > Video Settings** for the game's native graphics rows:

- **Brightness:** 50% to 200%, with 100% neutral.
- **Gamma:** the original 12-step calibration control, with the middle position
  as default. Use Left/Right to adjust and choose Yes when leaving Options to save.
- **Color correction profile:** the original seven presets, from **Profile 0 (None)**
  through **Profile 6**. Use Left/Right to change and choose Yes when leaving
  Options to save.
- **Field of view:** Original or **60�120 horizontal degrees at 16:9**;
  ultrawide displays show more at the sides.
- **Bloom:** on by default; toggle the final-composite glow.
- **Reduce flicker:** Off by default. On holds animated lamp intensity
  steady while preserving light switches, destruction and color fades. Applies
  immediately and saves as `ReduceLightFlicker=1` in `[Display]` of
  `DarkRecomp.settings.ini`; listed as **Reduce light flicker** in the settings
  launcher. This covers light animation, not every screen flash or bloom artifact.
  In **v0.1.10**, a destroyed lamp can keep lighting the cemetery gate with
  this option on. To keep flicker reduction enabled, use a build that includes
  the lamp burnout fix. If you're playing v0.1.10 and can't summon the
  Darkling, turning **Reduce flicker** off in **Options > Video Settings**
  lets the broken lamps go dark immediately. [Lamp burnout fix](https://github.com/portingpete/The-Darkness-Recomp/pull/166)
- **Vertical sync:** off by default; synchronize presentation to the display.
- **Frame limit:** 30, 60 (default), 90, 120, 144, 165, 240, 360, or Unlimited.
- **Resolution** ranges from 360p to 2160p. See the live switching limits above.
- **Display:** windowed or borderless fullscreen.
- **Motion blur:** Off (default) or On.
- **Antialiasing:** Off (default), FXAA, SMAA, MSAA 2x, MSAA 4x, or MSAA 8x.
  Applies immediately and saves automatically.
- **Language:** System, English, German, French, Spanish, or Italian; requires a restart.
- **Texture filtering:** Original, 2x, 4x, 8x, or **16x anisotropic (default)**.
  Applies immediately to world textures while preserving the original UI and effects sampling.
  Explicit levels override the original world-texture setting; Original preserves it.

Use Up/Down to select a row, Left/Right to change its value, or confirm to
cycle forward. On a controller, use the D-pad and A. Press Escape, Backspace
or B to go back. Most PC graphics changes apply immediately. Restart after changing
the language or aspect mode, or when the resolution message asks you to.
Gamma uses the original game profile and save confirmation.

PC settings save automatically to `DarkRecomp.settings.ini` in the active
profile. RecompLauncher normally uses `recompdata/DarkRecomp.settings.ini`.
With `--user-data-dir`, look in the directory you supplied. The settings row
shows an error if the game cannot save your change.

**Draw distance** is in the settings launcher opened by `LaunchWithSettings.cmd`
(the in-game Video Settings page has no free row): Original, Far (3000 units),
Medium (2000), **Near (1500, default)** or Very near (1000). Original keeps the
game's own ranges, which most levels leave unlimited; choose it to restore the
original look. A shorter distance stops
drawing props and physics objects beyond it, which lowers the draw-call count in
large open views at the cost of distant objects disappearing; characters, pickups
and moving engine paths are always drawn. It is saved as `DrawDistance` in
`[Display]`; `--draw-distance N` overrides it for one run.

**Model detail** on Windows. In RecompLauncher, choose **Display > Model detail
distance** and select **2×** or **4×** to keep detailed meshes visible farther
away. The launcher remembers your choice. Select **Original** to restore the
default.

For a single session, run `Launch.cmd play --model-lod-distance 2`. Use `4` for
the longer range or `1` for Original. The setting affects models with
distance-based mesh changes, including props. Higher settings can increase GPU
work. Objects still disappear at the same draw distance.

All play modes use saved settings. Direct-launch options `--fov 100`, `--fps 120`,
`--render-height 720`, `--fullscreen` / `--windowed`, and `--vsync` / `--no-vsync`
override their saved values for that run. `--fov 0` selects Original. Editing a
menu option saves the current selection, including overrides. Valid custom
values remain unchanged until you adjust their row.

Choose **Language** in **Options > Video Settings**, or in the settings launcher
opened by `LaunchWithSettings.cmd`. In-game changes save immediately and take
effect after restarting; the launcher applies your choice when you click Play.
System follows the Windows UI language when it is English, German, French,
Spanish, or Italian. Other UI languages use English. To change the setting
by hand, close the game, edit the active profile's `DarkRecomp.settings.ini`
and relaunch. This example selects English.

```ini
[Game]
Language=en
```

Use `en`, `de`, `fr`, `es`, or `it`; `auto` restores automatic selection.
The matching language content must be present in your own dump. Run
`Launch.cmd play --language en` to choose English for one run. When launching
`DarkRecomp.exe` directly, use the same `--language en` option; full English
language names are also accepted. This override applies only to that run and
does not replace your saved language choice when you adjust graphics settings.

The supported Russian localization uses the English content slot. With that
dump, choose **English**, or **System** on Russian Windows, to load its translated
text and audio. Keep its own executable and all matching content files together.
The added video, keyboard/mouse and exit menus follow the same selection.
Their Russian strings are in `assets/localization/native_menu_ru.json`; see
[the translation guide](assets/localization/README.md) for editing and rebuilding.

In menus, move the cursor over a choice and click to select it. The game releases
mouse capture while a menu is open and captures it automatically when keyboard/mouse
gameplay starts or resumes. Controller menu navigation leaves the mouse released.
After a manual release or Alt-Tab, click inside gameplay to recapture the mouse;
that first gameplay click only captures it.
Press **F1** for the controls guide, **F2** to toggle capture, or **Escape**
to pause and release the cursor. Alt-Tab, loss of focus, and closing the window
also release it. Click again after returning to the game.

- **WASD:** move; **mouse:** look.
  Set `DARK_MOUSE_CAMERA_CADENCE=1` before launching to try sampling fresh
  mouse movement at camera updates as well as regular input updates. This
  experimental option reduces batching but may make camera motion less even.
  Unset it to restore the default timing. Sensitivity stays the same.
  For mouse smoothing, choose **Controls > Mouse smoothing** in RecompLauncher,
  launch with `--mouse-smoothing on` or set `DARK_MOUSE_SMOOTHING=1`.
  It spreads movement over 16 ms and preserves the total turn during
  continuous gameplay. This can add a slight delay. The default is off.
  The command line takes precedence over the environment variable.
- **Space:** jump while the mouse is captured; confirm or skip intros when released.
- **E:** use / confirm; **R:** reload; **Ctrl** or **C:** crouch.
- **Left click:** fire the right weapon; **right click:** fire the left weapon.
- **Middle click** or **Shift:** zoom.
- **Wheel:** previous/next choice in dialogue and menus, even with the mouse
  captured; during gameplay with mouse capture, cycle weapons. Releasing
  capture with **F2** disables gameplay wheel input. **1 / 2:** cycle weapons.
- **Q:** manifest Darkness; **G:** use Darkness power; **3 / 4:** cycle powers.
- **Hold V** during mouse-captured gameplay on Windows or Proton to open the
  power ring. Move toward a power and release V to select it. Return to the
  center to cancel. Dimmed powers are locked. Time keeps moving while the
  ring is open. Rebind **Power Ring** on page 5 to a key or mouse button.
  If an older profile already uses V, choose a free binding there.
- **F:** redirect Darkling; **Tab:** journal; **Enter:** Start / pause.
- **Menus:** arrows to navigate, **E** or released **Space** to confirm,
  **Escape** or **Backspace** to go back.
- **Keyboard alternatives:** I / J / K / L to look, Z / X to fire left / right.

These are the default bindings. Open **Options > Controls > Keyboard bindings**
to change gameplay keys, mouse buttons, and wheel directions inside the original game menu. **Previous** and **Next**
switch between five pages of actions. Select a primary or secondary slot, then
press the new key or mouse button, or scroll up/down; **Escape** cancels capture and **Delete** clears the slot.
Left, right, middle, and the two side buttons (**M4 / M5**) can be assigned,
along with **Alt**. Release the click used to select a slot before pressing
the button or wheel direction to bind. **WHEEL UP / WHEEL DN** can be assigned
to either slot.
Each scroll step briefly presses its assigned action. Page **5 / 5** contains
**Prev Dialogue** and **Next Dialogue**, with separate primary and secondary slots.
Their defaults are **3 / Wheel Up** and **4 / Wheel Down**. Bind a different key,
mouse button or wheel direction there, or clear a slot with **Delete**.
Dialogue bindings only act while choices are visible. They can share inputs with
gameplay bindings without replacing them; weapon scrolling resumes after choices
close. Clearing the dialogue wheel slots disables wheel selection in dialogue.
Ordinary menu navigation remains available regardless of these bindings.
**Alt+Enter** and other host shortcuts stay available.
**Defaults** stages the original selection. **Save** applies the changes
and writes the `[Keyboard]` section of `DarkRecomp.settings.ini`.
**Cancel** or Back discards unsaved edits. Menu navigation stays available outside
key capture; reserved host shortcuts cannot be assigned.
In-game keyboard prompts follow the selected bindings.

The original game's camera sensitivity controls the controller. Mouse look
uses a separate, linear sensitivity and follows the game's inversion option.
Open **Options > Controls > Mouse sensitivity** to adjust it from **0.1x to 10x**
in 0.1x steps with Left/Right. Confirm or clicking the value increases it.
Changes apply immediately and save between launches; the default is **1x**.
The `--mouse-sensitivity` launch argument overrides the saved value for that run.
For example, `Launch.cmd play --mouse-sensitivity 2` uses a 2x multiplier.
Add `--mute --timeout-ms 0 --engine-preview` for a
muted interactive run. The play modes supply the interactive flags; the default
mode plays with sound instead of `--mute`.

## Developer tools

You can enable **Invincible** and **Infinite Ammo** before play from
**Accessibility > Combat assists** in RecompLauncher. The same options are
available separately as `--invincible` and `--infinite-ammo`. For example,
`DarkRecomp.exe --invincible --infinite-ammo` starts with both enabled.
Change them during play with **F5**. The command-line choices apply for this
run. RecompLauncher reapplies its selection on later launches until you
change it. These assists make the session casual and stop live achievement
export under Proton.

Press **F5** to open or close the developer panel. Select a campaign destination
and press **Load**, choose a player speed from **0.25× to 4×**, or toggle
**Invincible**, **Noclip**, **Infinite Ammo**, **Enemies Ignore Player** and
**Auto-Break Nearby Lights**.
Player controls become available once a player is active.
**Infinite Ammo** keeps loaded rounds from being spent when you fire. Reload or
switch weapons first if your gun is already empty.
**Enemies Ignore Player** makes the player ineligible for ordinary AI targeting.
Scripted damage and encounters can still occur.
**Auto-Break Nearby Lights** breaks nearby lit fixtures as you move through a
level. Turning it off stops breaking additional lights.
**Unlock All Weapons** grants 14 conventional campaign firearms plus both
Darkness guns and the power needed to use them. Use it in a combat area such
as Pier 19. The panel reports how many weapons the current area could prepare.
**Unlock all Darkness** grants all six original Darkness abilities.
**Max Darkness level** raises progression to the original maximum, level 5;
it preserves an existing higher heart count. These one-shot grants can be included
in later autosaves. Back up your checkpoint before changing progression.
**Enable F6 resolution shortcut** allows the live resolution hotkey for this session;
it starts off. **Restore defaults** returns to 1× speed and disables all cheat
toggles and the F6 shortcut. Broken lights and one-shot grants may autosave.
**Load** closes the panel before the mission's opening sequence; press F5 to reopen it.

Loading a mission restarts the current session, then loads the destination
through the game's commands. It can write an autosave. Back up your checkpoint
before jumping between missions if you want to preserve your current progress.
The panel releases mouse capture and
blocks gameplay input while open; close it, then click the game or press F2
to resume mouse control.

## Implementation

Keyboard input uses Win32 window messages. Mouse look uses foreground Raw Input
(`WM_INPUT` / `GetRawInputData`) with relative mouse counts. These native C++
paths feed the AOT game's existing input ABI directly. No virtual controller,
external remapper, or runtime interpreter is installed or required. Physical
XInput controllers remain supported. DualSense input uses a native Rust HID
backend on the same background input worker, with no extra runtime DLL.

Relative mouse counts are kept separately from the XInput state. Reading
controller input does not consume mouse movement or turn it into a held stick
velocity. Mouse counts feed the game's relative-angle commands, bypassing
stick dead zones, acceleration and speed limits while retaining the original
player look restrictions, pitch bounds and zoom behavior. The default is
8/65536 turn per count (about 0.044 degrees). Fractions smaller than one game
angle unit carry into the next movement; fast swipes split into complete angle
commands instead of wrapping their signed-short fields. Releasing capture
clears held mouse buttons, queued wheel events and pending motion.
Absolute-position raw devices are not used for look.

Action bindings follow the original [2K game manual](https://device.report/m/ba98250caa0f4727559b5c36a08a35cb76cb0d40ca14be8787638ba49d708053).
Raw Input uses the [Microsoft Win32 interface](https://learn.microsoft.com/en-us/windows/win32/inputdev/using-raw-input).

## Prompt artwork source

In-game button prompts use the light keyboard and mouse artwork from
[Xelu's free CC0 prompt pack](https://thoseawesomeguys.com/prompts/). When a physical
controller becomes the primary active input, prompts switch to PlayStation
symbols for a direct DualSense connection or the original Xbox artwork for
XInput; keyboard/mouse activity, focus loss, or controller
disconnect restores the keyboard/mouse set. Shared action icons combine their
bindings, such as R/Esc in menus or Shift/middle mouse during gameplay.
Gameplay prompts use their action bindings, so portal choices show R without
Esc. Keyboard and mouse keycaps use 64px artwork and appear 25% larger when
the screen layout has room. The artwork is embedded in the
game; no separate icon download is needed.

## Diagnostic graceful stop

For automated local tests, pass `--test-quit-file <new-file-path>`. The file
must not exist when the process starts. To end the run, create it containing
exactly `quit` followed by LF or CRLF. After two matching background reads,
the display loop requests the normal window shutdown path.

The quit file has its own worker and works without `--test-input`, including
when that script has an invalid command, reaches its 256-line limit, or has a
blocked file read. Incomplete or extra bytes do not request shutdown. This
opt-in signal is checked by the display loop after startup; `--timeout-ms`
retains its separate diagnostic process-termination behavior.

## Texture pack authoring (experimental)

The optional world texture-pack loader can export original textures and load
edited DDS files. Export and one opaque 2x wall replacement have been verified
in-game on Windows. Other materials and whole-game coverage remain experimental.
This path is independent of the original game files.

Run with `--dump-textures <new-directory>` to export eligible owned 2D surface
textures. The directory must be new. Export is bounded to 256 files and 128 MiB
per run; existing files are never overwritten. Each filename is a SHA256 content
key for the original decoded pixels, dimensions, codec and authored mip levels.
Unavailable base levels, render targets, video, fixed/post-process UI, prompts,
subtitles and cubes are not replacement candidates. Some 3D intro and menu
surfaces share eligible surface programs and can appear in the export.

Edit a dumped texture in a DDS-capable editor and place the edited file in a
separate pack directory, keeping its original 64-character filename. Launch
with `--texture-pack <directory>`. Replacements must keep the aspect ratio and
use the original dimensions or a uniform 2x/4x enlargement, at most 4096 per
axis. The supported format is one tightly packed RGBA8/BGRA8 UNORM DDS image
with every mip through 1x1. Compression, sRGB, arrays, cubes, volumes and
premultiplied alpha are not supported. The [DDS tool](tools/texture_mods/README.md)
validates this subset or packs raw RGBA bytes with a simple box mip chain.

Pack files are cached for the run; restart after editing them. A missing,
unsupported or over-budget replacement keeps the original texture. The cache
uses at most one quarter of the ordinary texture-cache budget, capped at
128 MiB, plus resources still retained by current draw bindings. File reads,
content hashing and immutable GPU creation run on the owned worker. With both
options omitted, no texture-pack worker or file access is enabled.

## Video replacement packs (experimental)

The [video pack tool](tools/video_mods/README.md) imports an authored WMV3 or
Theora file for an original video pathname. Set `DARK_VIDEO_MOD_DIR` to the new
pack directory before launching a build with the loader. Omit or clear that
variable to select original videos. The tool also converts footage to Theora
and imports matching local MPEG-2 TV clips with `import-tv`.

The importer checks codec, frame rate, duration and audio stream layout. The
original decoder, playback clock and screen geometry remain in use. External
XWC audio is separate. Payloads are pinned against writes/deletion for the run;
restart with a newly built pack after editing. Current bounds and qualification
limits are in the tool's README.
