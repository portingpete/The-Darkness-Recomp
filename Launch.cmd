@echo off
rem The Darkness Recomp - single launcher.
rem Usage: Launch.cmd [mode] [extra game arguments...]
rem   play (default) - play with sound
rem   low-native     - reduced detail at native 1080p
rem   low-upscaled   - original detail upscaled from 432p, prefers 1080p60
rem   quality-native - original detail at native 1080p
rem   mute           - play muted
rem   preview        - engine preview build (muted by default)
rem   performance    - record an engine profile log for analysis
rem   render-profile - record a render-thread profile log for analysis
rem   steady-60      - one run with a 60 FPS ceiling plus a smoothness log
rem   stutter        - play with sound while recording slow-frame timings
rem   frame-drops    - short run recording every frame's timings for frame-drop analysis
rem Extra arguments are forwarded to the game, e.g. Launch.cmd play --fps 120
setlocal DisableDelayedExpansion
cd /d "%~dp0"
set "GAME_DIR=%~dp0Darkness"

set "MODE=play"
set "PRESET_ARGS="
if not "%~1"=="" (
    for %%M in (play low-native low-upscaled quality-native mute preview performance render-profile steady-60 stutter frame-drops check) do (
        if /i "%~1"=="%%M" set "MODE=%~1"
    )
    if /i "%~1"=="help" goto usage
    if "%~1"=="--help" goto usage
    if "%~1"=="-h" goto usage
    if "%~1"=="/?" goto usage
)
if /i "%MODE%"=="%~1" shift /1
set "REST="
:collect_args
if "%~1"=="" goto collected_args
if "%~1"=="--game-dir" if not "%~2"=="" set "GAME_DIR=%~2"
if "%~1"=="--game" if not "%~2"=="" set "GAME_DIR=%~2"
if "%~1"=="--game" if /i "%~nx2"=="default.xex" set "GAME_DIR=%~dp2."
if "%~1"=="--rom" if /i not "%~nx2"=="default.xex" goto invalid_rom
if "%~1"=="--rom" set "GAME_DIR=%~dp2."
if "%~1"=="--game-dir" if "%~2"=="" goto missing_path
if "%~1"=="--game" if "%~2"=="" goto missing_path
rem Preserve each argument's original quotes, including paths containing ampersands.
set REST=%REST% %1
shift /1
goto collect_args
:collected_args
rem Let the primary executable handle first setup and remembered external dumps.
rem Keep the preview/logging path for existing bundled-dump installations.
if /i "%MODE%"=="play" if not exist "%GAME_DIR%\default.xex" goto native_play
if /i "%MODE%"=="mute" if not exist "%GAME_DIR%\default.xex" goto native_play
if /i "%MODE%"=="play" if exist "%~dp0build_native\Release\DarkRecomp.dump-path" goto native_play
if /i "%MODE%"=="mute" if exist "%~dp0build_native\Release\DarkRecomp.dump-path" goto native_play
call :check_setup
if errorlevel 1 (
    pause
    exit /b 1
)
if /i "%MODE%"=="check" (
    echo Setup looks ready. Double-click Launch.cmd to play.
    exit /b 0
)

if /i "%MODE%"=="play" goto play
if /i "%MODE%"=="low-native" goto preset
if /i "%MODE%"=="low-upscaled" goto preset
if /i "%MODE%"=="quality-native" goto preset
if /i "%MODE%"=="mute" goto mute
if /i "%MODE%"=="preview" goto preview
if /i "%MODE%"=="performance" goto performance
if /i "%MODE%"=="render-profile" goto render_profile
if /i "%MODE%"=="steady-60" goto steady_60
if /i "%MODE%"=="stutter" goto stutter
if /i "%MODE%"=="frame-drops" goto frame_drops
goto usage

:native_play
if not exist "build_native\Release\DarkRecomp.exe" goto missing
set "SOUND_MODE="
if /i "%MODE%"=="mute" set "SOUND_MODE=--mute"
start "" "%~dp0build_native\Release\DarkRecomp.exe" %SOUND_MODE% %REST%
exit /b 0

:preset
set "PRESET_ARGS=--display-1080p60 --fullscreen --width 1920 --height 1080 --fps 60 --no-vsync --show-fps"
if /i "%MODE%"=="low-native" goto reduced_detail
for %%V in (DARK_DIRECT_10BIT_DISPLAY DARK_PACK_STATIC_VERTICES DARK_PACK_SKIN_VERTICES DARK_DISABLE_SHADOW_MAPS DARK_DISABLE_DEPTH_FOG DARK_MATERIAL_MODE DARK_SPARSE_EXPOSURE DARK_LOW_SURFACE_DETAIL DARK_MATERIAL_VERTEX DARK_MATERIAL_MIP_BIAS DARK_NEAR_LIGHTS DARK_MODEL_LOD_OFFSET) do set "%%V="
if /i "%MODE%"=="low-upscaled" (
    rem Fullscreen uses the active monitor dimensions after the optional mode switch.
    set "PRESET_ARGS=--prefer-display-1080p60 --fullscreen --fps 60 --no-vsync --show-fps --render-height 432"
) else (
    set "PRESET_ARGS=%PRESET_ARGS% --render-height 1080"
)
goto play

:reduced_detail
set "DARK_DIRECT_10BIT_DISPLAY=1"
set "DARK_PACK_STATIC_VERTICES=1"
set "DARK_PACK_SKIN_VERTICES=1"
set "DARK_DISABLE_SHADOW_MAPS=1"
set "DARK_DISABLE_DEPTH_FOG=1"
set "DARK_MATERIAL_MODE=5"
set "DARK_SPARSE_EXPOSURE=1"
set "DARK_LOW_SURFACE_DETAIL=1"
set "DARK_MATERIAL_VERTEX=1"
set "DARK_MATERIAL_MIP_BIAS=1"
set "DARK_NEAR_LIGHTS=250"
set "DARK_MODEL_LOD_OFFSET=600"
set "PRESET_ARGS=%PRESET_ARGS% --render-height 1080 --draw-distance 300 --no-bloom --anisotropy 2"

:play
if not exist "build_native\Release\DarkRecompPreview.exe" goto missing
echo Launching The Darkness with sound. Mouse captures when gameplay starts; F1 shows controls.
start "" "%~dp0build_native\Release\DarkRecompPreview.exe" --sound %PRESET_ARGS% %REST%
exit /b 0

:mute
if not exist "build_native\Release\DarkRecompPreview.exe" goto missing
echo Launching The Darkness muted. Mouse captures when gameplay starts; F1 shows controls.
start "" "%~dp0build_native\Release\DarkRecompPreview.exe" --mute %REST%
exit /b 0

:preview
if not exist "build_native\Release\DarkRecompPreview.exe" goto missing
echo Launching The Darkness preview. Mouse captures when gameplay starts; F1 shows controls.
start "" "%~dp0build_native\Release\DarkRecompPreview.exe" %REST%
exit /b 0

:performance
if not exist "build_native\Release\DarkRecomp.exe" goto missing
if not exist "build_native\run" mkdir "build_native\run"
:choose_perf_log
set "PROFILE_LOG=build_native\run\performance-%RANDOM%-%RANDOM%.log"
if exist "%PROFILE_LOG%" goto choose_perf_log
echo Performance recording is enabled. Your saved graphics settings will be used.
echo Resume your game and return to the area with the slowdown.
echo Look at the ground for 10 seconds, then look up for 20 seconds.
echo Repeat once, then close the game normally.
echo.
echo Profiling adds overhead, so use the normal play mode for regular play.
echo Recording to "%PROFILE_LOG%"
"build_native\Release\DarkRecomp.exe" --game-dir "%~dp0Darkness" --engine-preview --timeout-ms 0 --profile-engine --sample-engine %REST% > "%PROFILE_LOG%" 2>&1
set "PROFILE_EXIT=%ERRORLEVEL%"
echo.
echo Recording finished. Game exit code: %PROFILE_EXIT%
echo Saved log: "%~dp0%PROFILE_LOG%"
pause
exit /b %PROFILE_EXIT%

:render_profile
if not exist "build_native\Release\DarkRecomp.exe" goto missing
if not exist "build_native\run" mkdir "build_native\run"
:choose_render_log
set "RENDER_PROFILE_LOG=build_native\run\render-profile-%RANDOM%-%RANDOM%.log"
if exist "%RENDER_PROFILE_LOG%" goto choose_render_log
echo Recording the rendering thread. Your saved graphics settings will be used.
echo Return to the area with the stutter and look around for about a minute.
echo Close the game normally when finished.
echo This diagnostic recording adds some measurement overhead.
echo Recording to "%RENDER_PROFILE_LOG%"
"build_native\Release\DarkRecomp.exe" --game-dir "%~dp0Darkness" --engine-preview --timeout-ms 0 --trace-frame-hitches --sample-renderer %REST% > "%RENDER_PROFILE_LOG%" 2>&1
set "RENDER_PROFILE_EXIT=%ERRORLEVEL%"
echo Recording finished. Game exit code: %RENDER_PROFILE_EXIT%
echo Saved log: "%~dp0%RENDER_PROFILE_LOG%"
pause
exit /b %RENDER_PROFILE_EXIT%

:steady_60
if not exist "build_native\Release\DarkRecomp.exe" goto missing
if not exist "build_native\run" mkdir "build_native\run"
:choose_smooth_log
set "SMOOTHNESS_LOG=build_native\run\smoothness-60-%RANDOM%-%RANDOM%.log"
if exist "%SMOOTHNESS_LOG%" goto choose_smooth_log
echo Testing a 60 FPS ceiling for this run. Your other saved graphics settings are used.
echo This run does not edit your saved settings file.
echo Use the default play mode afterward to return to your saved frame limit.
echo For this comparison, leave Video Settings unchanged and revisit the same area.
echo Close the game normally when finished.
echo Recording to "%SMOOTHNESS_LOG%"
"build_native\Release\DarkRecomp.exe" --game-dir "%~dp0Darkness" --engine-preview --timeout-ms 0 --trace-frame-hitches --fps 60 %REST% > "%SMOOTHNESS_LOG%" 2>&1
set "SMOOTHNESS_EXIT=%ERRORLEVEL%"
echo Finished. Game exit code: %SMOOTHNESS_EXIT%
echo Saved log: "%~dp0%SMOOTHNESS_LOG%"
pause
exit /b %SMOOTHNESS_EXIT%

:stutter
if not exist "build_native\Release\DarkRecomp.exe" goto missing
if not exist "build_native\run" mkdir "build_native\run"
:choose_stutter_log
set "STUTTER_LOG=build_native\run\stutter-%RANDOM%-%RANDOM%.log"
if exist "%STUTTER_LOG%" goto choose_stutter_log
echo Stutter capture: plays normally WITH sound using your saved graphics settings.
echo No screenshots or profiling overhead; only lightweight slow-frame timings.
echo.
echo 1. Resume your game and go to the area that stutters.
echo 2. Play normally for 2-3 minutes; include one area transition if relevant.
echo 3. Close the game normally when finished.
echo.
echo Intro videos are skipped automatically until gameplay starts.
echo Recording to "%STUTTER_LOG%"
"build_native\Release\DarkRecomp.exe" --game-dir "%~dp0Darkness" --engine-preview --timeout-ms 0 --trace-frame-hitches --test-skip-intros %REST% > "%STUTTER_LOG%" 2>&1
set "STUTTER_EXIT=%ERRORLEVEL%"
echo.
echo Recording finished. Game exit code: %STUTTER_EXIT%
for /f %%N in ('findstr /c:"[FrameOutlier]" "%STUTTER_LOG%" ^| find /c /v ""') do set OUTLIERS=%%N
echo Slow-frame events recorded: %OUTLIERS% (a few at startup/transitions is normal).
echo If the game stuttered, send "%~dp0%STUTTER_LOG%" for analysis.
pause
exit /b %STUTTER_EXIT%

:frame_drops
if not exist "build_native\Release\DarkRecomp.exe" goto missing
if not exist "build_native\run" mkdir "build_native\run"
:choose_drop_dir
set "DROP_DIR=build_native\run\frame-drops-%RANDOM%-%RANDOM%"
if exist "%DROP_DIR%" goto choose_drop_dir
mkdir "%DROP_DIR%"
rem Per-frame CSV plus runtime stall attribution, for this run only.
set "DARKRECOMP_STALL_PROFILE=1"
echo Frame-drop capture: plays WITH sound using your saved graphics settings.
echo Every frame's timings are recorded; the overhead is small.
echo.
echo 1. Resume your game and go to the area where frames drop.
echo 2. Play normally for 1-2 minutes. Press F9 right after each drop you notice.
echo 3. Close the game normally when finished.
echo.
echo Intro videos are skipped automatically until gameplay starts.
echo Recording to "%DROP_DIR%"
"build_native\Release\DarkRecomp.exe" --game-dir "%~dp0Darkness" --engine-preview --timeout-ms 0 --trace-frame-hitches --test-skip-intros --frame-timeline "%DROP_DIR%\frames.csv" %REST% > "%DROP_DIR%\game.log" 2>&1
set "DROP_EXIT=%ERRORLEVEL%"
echo.
echo Recording finished. Game exit code: %DROP_EXIT%
findstr /l /c:"[FrameDropSummary]" "%DROP_DIR%\game.log"
set "DROP_PYTHON="
where python >nul 2>nul && set "DROP_PYTHON=python"
if not defined DROP_PYTHON where py >nul 2>nul && set "DROP_PYTHON=py -3"
if exist "%~dp0tools\analyze_frame_drops.py" if defined DROP_PYTHON (
    %DROP_PYTHON% "%~dp0tools\analyze_frame_drops.py" "%DROP_DIR%" > "%DROP_DIR%\report.txt" 2>&1
    if exist "%DROP_DIR%\report.txt" echo Analysis saved: "%~dp0%DROP_DIR%\report.txt"
)
echo Send the whole folder "%~dp0%DROP_DIR%" for analysis.
pause
exit /b %DROP_EXIT%

:invalid_rom
echo --rom requires the extracted default.xex.
exit /b 1

:missing_path
echo Missing game path.
exit /b 1

:missing
echo The game program is missing from this folder.
echo Extract the ENTIRE Windows release ZIP, then run Launch.cmd again.
echo Download: https://github.com/portingpete/The-Darkness-Recomp/releases
if exist "tools\build.ps1" echo Building from source? Run: powershell -ExecutionPolicy Bypass -File tools\build.ps1
exit /b 1

:check_setup
if not exist "build_native\Release\DarkRecomp.exe" goto missing
if not exist "build_native\Release\DarkRecompPreview.exe" goto missing
set "MISSING_GAME="
for %%F in (default.xex) do (
    if not exist "%GAME_DIR%\%%F" (
        echo Missing game file: "%GAME_DIR%\%%F"
        set "MISSING_GAME=1"
    )
)
for %%D in (Content System) do (
    if not exist "%GAME_DIR%\%%D\." (
        echo Missing game folder: "%GAME_DIR%\%%D"
        set "MISSING_GAME=1"
    )
)
if not defined MISSING_GAME exit /b 0
echo.
echo Copy the files from your own Xbox 360 game dump into:
echo   "%GAME_DIR%"
echo Put the files directly inside Darkness, without another folder in between.
echo See START_HERE.txt for the folder layout, then run Launch.cmd again.
exit /b 1

:usage
echo Usage: Launch.cmd [mode] [extra game arguments...]
echo Select an extracted copy with --game-dir DIR, --rom FILE, or --game DIR_OR_FILE.
echo.
echo   play ^(default^)  Play with sound.
echo   low-native      Low-end: native 1080p with reduced detail.
echo   low-upscaled    Low-end: 432p upscaled to 1080p60 or the current desktop mode.
echo   quality-native  Native 1080p with saved visual settings.
echo   mute            Play muted.
echo   preview         Engine preview build (muted by default).
echo   performance     Record an engine profile log for analysis.
echo   render-profile  Record a render-thread profile log for analysis.
echo   steady-60       One run with a 60 FPS ceiling plus a smoothness log.
echo   stutter         Play with sound while recording slow-frame timings.
echo   frame-drops     Short run that records every frame for frame-drop analysis; F9 marks a drop.
echo   check           Check that the program and game files are present.
echo.
echo Examples:
echo   Launch.cmd
echo   Launch.cmd mute
echo   Launch.cmd play --fps 120
echo   Launch.cmd stutter
echo   Launch.cmd frame-drops
exit /b 0
