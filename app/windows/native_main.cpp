#include <intrin.h>
#include "runtime/native/runtime.h"
#include "runtime/native/recomp_launcher.h"
#include "runtime/native/xex_image.h"
#include "runtime/native/stall_profiler.h"
#include "stall_watch.h"
#include "runtime/native/startup_trace.h"
#include "runtime/native/audio_driver.h"
#include "runtime/native/input.h"
#include "native_mouse.h"
#include "native_shutdown.h"
#include "startup_message_pump.h"
#include "native_launch_paths.h"
#include "game_setup.h"
#include "resource.h"
#include "developer_tools_window.h"
#include "achievements_window.h"
#include "developer_resolution_shortcut.h"
#include "keyboard_settings.h"
#include "mouse_settings.h"
#include "runtime/native/keyboard_menu.h"
#include "runtime/native/movement_settings.h"
#include "display_options.h"
#include "display_window.h"
#include "display_settings.h"
#include "runtime/native/display_mode.h"
#include "runtime/native/fov_settings.h"
#include "runtime/native/draw_distance.h"
#include "runtime/native/language_settings.h"
#include "runtime/native/video_settings_menu.h"
#include "runtime/native/menu_pointer.h"
#include "runtime/native/storage.h"
#include "renderer/d3d11/shader_bytecode_cache.h"
#include "dxvk_backend.h"
#include "runtime/native/developer_tools.h"
#include "test_input_parser.h"
#include "frame_metrics.h"
#include "fps_counter.h"
#include "frame_timeline.h"
#include "renderer/d3d11/gpu_frame_timer.h"
#include "runtime/native/frame_io_counters.h"
#include "renderer/engine/engine_performance.h"
#include "frame_pacer.h"
#include "display_reuse.h"
#include "resolution_status.h"
#include "thread_policy.h"
#include "renderer/engine/scene_work.h"
#include "cpu_sampler.h"
#include "renderer/d3d11/display_context_d3d11.h"
#include "renderer/engine/render_trace.h"
#include "renderer/d3d11/engine_preview.h"
#include "ppc_recomp_shared.h"
#include <cstdio>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <thread>
#include <string>
#include <algorithm>
#include <sstream>

using namespace DarkRecomp::Native;
static NativeMouseWindow* mouseWindow = nullptr;
static DeveloperToolsWindow* developerToolsWindow = nullptr;
static AchievementsWindow* achievementsWindow = nullptr;
static bool displayResizePending = false;
static bool fullscreenTogglePending = false;
static DeveloperResolutionShortcut resolutionShortcut;
// The owned renderer target survives flip-discard presents. Once DXGI accepts
// its display copy, keep that image until rendering or display state changes.
static NativeDisplayReuse displayReuse;
// Flush buffered logs on a fatal Windows exception before WER terminates the
// process; buffered logging keeps per-write disk latency off hot threads.
static LONG WINAPI DarkFlushLogsOnFatalException(PEXCEPTION_POINTERS) {
    fflush(nullptr);
    return EXCEPTION_CONTINUE_SEARCH;
}
static void finishAudioEvidence() {
    // Process termination bypasses object destruction. For an opt-in recording, use
    // the driver's existing cancellation/join path before exiting so the tap
    // and trace writers persist partial captures as well as completed ones.
    if (GetEnvironmentVariableW(L"DARKRECOMP_AUDIO_TAP", nullptr, 0) ||
        GetEnvironmentVariableW(L"DARKRECOMP_RESAMPLER_TRACE", nullptr, 0))
        AudioRenderDriver::instance().shutdown();
}
static void printAudioHealth() {
    const auto audio=AudioRenderDriver::instance().counters();
    std::fprintf(stderr,"[AudioHealth] queuedBuffers=%u queuedFrames=%llu started=%u starvationPasses=%llu starvationBytes=%llu engineGlitches=%u maxCallbackUs=%llu mmcss=%u errors=%llu\n",
        audio.queuedBuffers,audio.queuedFrames,unsigned(audio.playbackStarted),audio.starvationPasses,
        audio.starvationBytes,audio.engineGlitches,audio.maxCallbackMicros,unsigned(audio.workerMmcss),audio.deviceErrors);
}
static bool takeProfiledNativeMessage(MSG& message) noexcept {
    // PeekMessage can synchronously deliver sent window messages even when
    // it returns no queued message. Attribute that work separately from input.
    StallProfiler::Scope profile(StallProfiler::Section::Other, "native PeekMessage");
    return takeNativeMessage(message);
}
static LRESULT CALLBACK NativeWindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    LRESULT startupResult = 0;
    if (handleNativeStartupWindowMessage(window, message, wParam, lParam, startupResult)) return startupResult;
    StallProfiler::Scope callback(StallProfiler::Section::Other, "NativeWindowProc",
        0, 0, message, "win32-message");
    {
        StallProfiler::Scope input(StallProfiler::Section::Other, "NativeWindowProc input",
            0, 0, message, "win32-message");
        if (nativeInput().windowMessage(window, message, wParam, lParam))
            return message == WM_XBUTTONDOWN || message == WM_XBUTTONUP ? TRUE : 0;
    }
    if (resolutionShortcut.handle(message, wParam, lParam)) return 0;
    if (message == WM_GETMINMAXINFO) {
        RECT minimum{0, 0, 320, 180};
        AdjustWindowRect(&minimum, WS_OVERLAPPEDWINDOW, FALSE);
        auto limits = reinterpret_cast<MINMAXINFO*>(lParam);
        limits->ptMinTrackSize = {minimum.right - minimum.left, minimum.bottom - minimum.top};
        return 0;
    }
    if (message == WM_SYSKEYDOWN && wParam == VK_RETURN && (lParam & (LPARAM(1) << 29))) {
        if (!(lParam & (LPARAM(1) << 30))) fullscreenTogglePending = true;
        return 0;
    }
    if (message == WM_SIZE && wParam != SIZE_MINIMIZED) displayResizePending = true;
    if (message == WM_PAINT || message == WM_SIZE || message == WM_DISPLAYCHANGE ||
        message == WM_SHOWWINDOW || message == WM_ACTIVATEAPP)
        displayReuse.invalidate();
    // The modeless panel keeps rendering/engine updates running, but game
    // input and mouse capture stay suspended even if the owner gets focus.
    if (mouseWindow && (!developerToolsWindow || !developerToolsWindow->isOpen()) &&
        (!achievementsWindow || !achievementsWindow->isOpen())) {
        StallProfiler::Scope mouse(StallProfiler::Section::Other, "NativeWindowProc mouse",
            0, 0, message, "win32-message");
        if (mouseWindow->message(message, wParam, lParam)) return 0;
    }
    if (message == WM_CLOSE) { DestroyWindow(window); return 0; }
    if (message == WM_DESTROY) { PostQuitMessage(0); return 0; }
    StallProfiler::Scope defaultProc(StallProfiler::Section::Other, "native DefWindowProc",
        0, 0, message, "win32-message");
    return DefWindowProcW(window, message, wParam, lParam);
}

int wmain(int argc, wchar_t** argv) {
    std::fprintf(stderr,"[Build] nativeInputs=%s\n",DARK_NATIVE_INPUT_FINGERPRINT);
    // Buffer both streams: unbuffered stderr turned every log write into a
    // disk syscall, stalling the display thread ~50ms every 5s report (and
    // jittering hot threads on every write). 64KB buffers make steady-state
    // logging memcpy-fast; the 5s report, clean shutdown and every fatal
    // path below flush. DARK_UNBUFFERED_LOG=1 restores _IONBF for debugging.
    if (std::getenv("DARK_UNBUFFERED_LOG") && std::getenv("DARK_UNBUFFERED_LOG")[0] == '1') {
        setvbuf(stdout, nullptr, _IONBF, 0);
        setvbuf(stderr, nullptr, _IONBF, 0);
    } else {
        setvbuf(stdout, nullptr, _IOFBF, 65536);
        setvbuf(stderr, nullptr, _IOFBF, 65536);
    }
    SetUnhandledExceptionFilter(DarkFlushLogsOnFatalException);
    StartupTrace::mark("native-main.enter");
    StallProfiler::initializeFromEnvironment();
    struct StallProfilerLifetime {
        ~StallProfilerLifetime() { StallProfiler::shutdown(); }
    } stallProfilerLifetime;
#if DARK_NATIVE_SSSE3
    int cpuFeatures[4]{};__cpuid(cpuFeatures,1);
    if(!(cpuFeatures[2]&(1<<9))) {
        fputs("This build requires SSSE3. Rebuild with -DDARK_NATIVE_SSSE3=OFF for baseline x64.\n",stderr);
        return 1;
    }
#endif
    std::filesystem::path gameDir, userDataDirectory;
    bool setup = false, prepare = false, useDxvk = false;
    bool installedProfile = false;
    bool startInvincible = false, startInfiniteAmmo = false;
    DXGI_GPU_PREFERENCE gpuPreference = DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE;
    uint32_t timeout = 0;
    unsigned targetFps = 60;
    bool rendererSmoke = false;
    std::filesystem::path rendererTrace;
    bool manualShadowCapture=false;
    bool enginePreview = true;
    auto frameQueue = PreviewFrameQueue::Buffered;
    bool muted = false;
    bool sampleEngine=false,sampleWorkers=false;
    unsigned sceneWorkers=0, shaderWorkers=3;
    bool traceFrameHitches=false;
    std::filesystem::path frameTimelinePath;
    std::filesystem::path previewFrame,testInputPath,testQuitPath,texturePackPath,textureDumpPath;
    bool testStart=false,testSkipIntros=false;
    bool fullscreen = false;
    uint32_t windowWidth = 0, windowHeight = 0, renderHeight = 720;
    float commandLineFov = 0;
    bool overrideFov = false;
    unsigned commandLineDrawDistance = 0;
    bool overrideDrawDistance = false;
    float commandLineMouseSensitivity = kDefaultMouseSensitivity;
    bool overrideMouseSensitivity = false;
    GameLanguage commandLineLanguage = GameLanguage::System;
    bool overrideLanguage = false;
    bool overrideFps = false, overrideFullscreen = false, overrideRenderHeight = false;
    bool overrideVsync = false, verticalSync = false;
    bool overrideShowFps = false, showFps = false;
    std::optional<bool> bloom, motionBlur, reduceLightFlicker;
    std::optional<unsigned> brightness, subtitleScale, anisotropy;
    std::optional<AntialiasingMode> antialiasing;
    std::optional<DisplayAspectMode> aspect;
    for (int i = 1; i < argc; ++i) {
        std::wstring arg = argv[i];
        if (arg == L"--game-dir" || arg == L"--game" || arg == L"--rom") {
            try { gameDir = DarkRecomp::gameDirectoryArgument(arg, i + 1 < argc ? argv[++i] : L""); }
            catch (const std::exception& error) { std::fprintf(stderr, "%s\n", error.what()); return 1; }
        }
        else if (arg == L"--setup") setup = true;
        else if (arg == L"--prepare") prepare = true;
        else if (arg == L"--installed-profile") installedProfile = true;
        else if (arg == L"--invincible") startInvincible = true;
        else if (arg == L"--infinite-ammo") startInfiniteAmmo = true;
        else if (arg == L"--user-data-dir" || arg == L"--build-dir") {
            if (i + 1 >= argc) { fputs("--user-data-dir requires a directory.\n", stderr); return 1; }
            try { userDataDirectory = userDataDirectoryArgument(argv[++i]); }
            catch (const std::exception& error) { std::fprintf(stderr, "%s\n", error.what()); return 1; }
        }
        else if (arg == L"--timeout-ms" && i + 1 < argc) timeout = wcstoul(argv[++i], nullptr, 10);
        else if (arg == L"--controller") {
            const std::wstring_view mode = i + 1 < argc ? argv[++i] : L"";
            if (mode != L"auto" && mode != L"xinput" && mode != L"dualsense") {
                fputs("--controller requires auto, xinput or dualsense.\n", stderr); return 1;
            }
            if (_wputenv_s(L"DARK_CONTROLLER", argv[i])) {
                fputs("Cannot set the gamepad input mode.\n", stderr); return 1;
            }
        }
        else if (arg == L"--mouse-smoothing") {
            const std::wstring_view mode = i + 1 < argc ? argv[++i] : L"";
            if (mode != L"on" && mode != L"off") {
                fputs("--mouse-smoothing requires on or off.\n", stderr); return 1;
            }
            if (_putenv_s("DARK_MOUSE_SMOOTHING", mode == L"on" ? "1" : "0")) {
                fputs("Cannot set mouse smoothing.\n", stderr); return 1;
            }
        }
        else if (arg == L"--frame-queue") {
            const std::wstring_view mode = i + 1 < argc ? argv[++i] : L"";
            if (mode == L"paced") frameQueue = PreviewFrameQueue::Paced;
            else if (mode == L"buffered") frameQueue = PreviewFrameQueue::Buffered;
            else { fputs("--frame-queue requires buffered or paced.\n", stderr); return 1; }
        }
        else if (arg == L"--texture-storage") {
            const std::wstring_view mode = i + 1 < argc ? argv[++i] : L"";
            if (mode != L"original-bc" && mode != L"rgba") {
                fputs("--texture-storage requires original-bc or rgba.\n", stderr); return 1;
            }
            if (_putenv_s("DARK_BC_TEXTURES", mode == L"original-bc" ? "1" : "0")) {
                fputs("Cannot set the texture storage mode.\n", stderr); return 1;
            }
        }
        else if (arg == L"--gpu") {
            const std::wstring_view mode = i + 1 < argc ? argv[++i] : L"";
            if (mode == L"high-performance") gpuPreference = DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE;
            else if (mode == L"power-saving") gpuPreference = DXGI_GPU_PREFERENCE_MINIMUM_POWER;
            else if (mode == L"system") gpuPreference = DXGI_GPU_PREFERENCE_UNSPECIFIED;
            else { fputs("--gpu requires high-performance, power-saving or system.\n", stderr); return 1; }
        }
        else if (arg == L"--graphics") {
            const std::wstring mode = i + 1 < argc ? argv[++i] : L"";
            if (mode != L"d3d11" && mode != L"dxvk") {
                fputs("--graphics requires d3d11 or dxvk.\n", stderr); return 1;
            }
            useDxvk = mode == L"dxvk";
        }
        else if (arg == L"--app-poll") {
            const std::wstring mode = i + 1 < argc ? argv[++i] : L"";
            const char* setting = nullptr;
            if (mode == L"notify") setting = "notify";
            if (mode == L"yield") setting = "1";
            if (mode == L"original") setting = "0";
            if (!setting) { fputs("--app-poll requires notify, yield or original.\n", stderr); return 1; }
            if (_putenv_s("DARK_APP_POLL", setting) != 0) {
                fputs("Could not set the application polling mode.\n", stderr); return 1;
            }
        }
        else if (arg == L"--fps" && i + 1 < argc) {
            const wchar_t* text = argv[++i];
            wchar_t* end = nullptr; targetFps = wcstoul(text, &end, 10);
            if (!end || end == text || *end || targetFps > 1000) { fputs("FPS must be 0 (uncapped) through 1000.\n", stderr); return 1; }
            overrideFps = true;
        }
        else if (arg == L"--renderer-smoke") rendererSmoke = true;
        else if (arg == L"--profile-engine") profileEngineCpu=true;
        else if (arg == L"--trace-frame-hitches") traceFrameHitches=true;
        else if (arg == L"--frame-timeline") {
            if (i + 1 >= argc || !*argv[i + 1]) { fputs("--frame-timeline requires a new CSV path.\n", stderr); return 1; }
            frameTimelinePath = argv[++i];
        }
        else if (arg == L"--sample-engine") sampleEngine=true;
        else if (arg == L"--sample-renderer") sampleRendererCpu=true;
        else if (arg == L"--sample-workers") sampleWorkers=true;
        else if(arg==L"--shader-workers") {
            const std::wstring_view count=i+1<argc?argv[++i]:L"";
            if(count.size()!=1 || count[0]<L'0' || count[0]>L'3') {
                fputs("--shader-workers requires 0 through 3.\n",stderr);return 1;
            }
            shaderWorkers=unsigned(count[0]-L'0');
        }
        else if(arg==L"--scene-workers" && i+1<argc) {
            const wchar_t* text=argv[++i];wchar_t* end=nullptr;
            const auto value=wcstoul(text,&end,10);
            if(!*text || !end || *end || value>256) {fputs("Scene workers must be 0 through 256.\n",stderr);return 1;}
            sceneWorkers=unsigned(value);
        }
        else if (arg == L"--trace-renderer" && i + 1 < argc) rendererTrace = argv[++i];
        else if (arg == L"--shadow-capture" && i + 1 < argc) {
            rendererTrace=argv[++i];manualShadowCapture=true;enginePreview=true;
            if(rendererTrace.empty()) {fputs("Shadow capture requires a new directory.\n",stderr);return 1;}
        }
        else if (arg == L"--test-input" && i + 1 < argc) testInputPath=argv[++i];
        else if (arg == L"--test-quit-file" && i + 1 < argc) testQuitPath=argv[++i];
        else if (arg == L"--audio-pack" || arg == L"--video-pack") {
            if (i+1 >= argc || !*argv[i+1] || std::wstring_view(argv[i+1]).starts_with(L"--")) {
                fputs("Audio/video packs require a directory.\n", stderr); return 1;
            }
            if (_wputenv_s(arg == L"--audio-pack" ? L"DARK_AUDIO_MOD_DIR" : L"DARK_VIDEO_MOD_DIR", argv[++i])) {
                fputs("Cannot set the audio/video pack directory.\n", stderr); return 1;
            }
        }
        else if (arg == L"--texture-pack" || arg == L"--dump-textures") {
            if(i+1>=argc || !*argv[i+1]) {fputs("Texture pack/dump requires a directory.\n",stderr);return 1;}
            if(arg==L"--texture-pack")texturePackPath=argv[++i];
            else textureDumpPath=argv[++i];
        }
        else if (arg == L"--test-start") testStart=true;
        else if (arg == L"--test-skip-intros") testSkipIntros=true;
        else if (arg == L"--engine-preview") enginePreview = true;
        else if (arg == L"--no-engine-preview") enginePreview = false;
        else if (arg == L"--mute") muted = true;
        else if (arg == L"--sound") muted = false;
        else if (arg == L"--fullscreen") { fullscreen = true; overrideFullscreen = true; }
        else if (arg == L"--windowed") { fullscreen = false; overrideFullscreen = true; }
        else if (arg == L"--vsync") { verticalSync = true; overrideVsync = true; }
        else if (arg == L"--no-vsync") { verticalSync = false; overrideVsync = true; }
        else if (arg == L"--show-fps") { showFps = true; overrideShowFps = true; }
        else if (arg == L"--no-show-fps") { showFps = false; overrideShowFps = true; }
        else if (arg == L"--bloom" || arg == L"--no-bloom") bloom = arg == L"--bloom";
        else if (arg == L"--motion-blur" || arg == L"--no-motion-blur") motionBlur = arg == L"--motion-blur";
        else if (arg == L"--reduce-light-flicker" || arg == L"--no-reduce-light-flicker")
            reduceLightFlicker = arg == L"--reduce-light-flicker";
        else if ((arg == L"--brightness" || arg == L"--subtitle-scale" || arg == L"--anisotropy") && i + 1 < argc) {
            uint32_t value = 0;
            if (!parseDisplayDimension(argv[++i], value) ||
                (arg == L"--anisotropy" ? !validAnisotropyLevels(value) : value < 50 || value > 200)) {
                std::fwprintf(stderr, L"Invalid value for %ls.\n", arg.c_str()); return 1;
            }
            if (arg == L"--brightness") brightness = value;
            else if (arg == L"--subtitle-scale") subtitleScale = value;
            else anisotropy = value;
        }
        else if (arg == L"--antialiasing" && i + 1 < argc) {
            static constexpr std::wstring_view modes[] = {L"off", L"fxaa", L"smaa", L"msaa2x", L"msaa4x", L"msaa8x"};
            const auto match = std::find(std::begin(modes), std::end(modes), argv[++i]);
            if (match == std::end(modes)) { fputs("Unknown antialiasing mode.\n", stderr); return 1; }
            antialiasing = AntialiasingMode(match - modes);
        }
        else if (arg == L"--aspect" && i + 1 < argc) {
            const std::wstring_view mode = argv[++i];
            if (mode == L"auto") aspect = DisplayAspectMode::Auto;
            else if (mode == L"stretch-4x3") aspect = DisplayAspectMode::Stretch4x3;
            else { fputs("Aspect must be auto or stretch-4x3.\n", stderr); return 1; }
        }
        else if (arg == L"--language" && i + 1 < argc) {
            if (!parseGameLanguage(argv[++i], commandLineLanguage)) {
                fputs("Language must be auto, en, de, fr, es or it.\n", stderr); return 1;
            }
            overrideLanguage = true;
        }
        else if (arg == L"--fov" && i + 1 < argc) {
            if (!DarkRecomp::parseFieldOfView(argv[++i], commandLineFov)) {
                fputs("FOV must be 0 (Original) or 60 through 120 horizontal degrees at 16:9.\n", stderr); return 1;
            }
            overrideFov = true;
        }
        else if (arg == L"--model-lod-distance") {
            uint32_t value = 0;
            if (i + 1 >= argc || !parseDisplayDimension(argv[++i], value) || !setModelLodDistance(value)) {
                fputs("Model LOD distance must be 1 (Original), 2 or 4.\n", stderr);
                return 1;
            }
        }
        else if (arg == L"--draw-distance" && i + 1 < argc) {
            const std::wstring_view text = argv[++i];
            unsigned value = 0;
            bool valid = !text.empty() && text.size() <= 5;
            for (const wchar_t c : text) {
                if (c < L'0' || c > L'9') { valid = false; break; }
                value = value * 10 + unsigned(c - L'0');
            }
            if (!valid || !validDrawDistance(value)) {
                fputs("Draw distance must be 0 (Original) or 1 through 65535 world units.\n", stderr); return 1;
            }
            commandLineDrawDistance = value;
            overrideDrawDistance = true;
        }
        else if ((arg == L"--width" || arg == L"--height" || arg == L"--render-height") && i + 1 < argc) {
            uint32_t value = 0;
            if (!parseDisplayDimension(argv[++i], value)) { fputs("Invalid display dimension.\n", stderr); return 1; }
            if (arg == L"--width") windowWidth = value;
            else if (arg == L"--height") windowHeight = value;
            else { renderHeight = value; overrideRenderHeight = true; }
        }
        else if (arg == L"--mouse-sensitivity" && i + 1 < argc) {
            const wchar_t* text = argv[++i];
            wchar_t* end = nullptr;
            const float value = float(wcstod(text, &end));
            if (!end || end == text || *end || !isValidMouseSensitivity(value)) {
                fputs("Mouse sensitivity must be between 0.1 and 10.\n", stderr); return 1;
            }
            commandLineMouseSensitivity = value;
            overrideMouseSensitivity = true;
        }
        else if (arg == L"--preview-frame" && i + 1 < argc) previewFrame = argv[++i];
        else {
            fputs("Usage: DarkRecomp [--game-dir <directory>] [--timeout-ms N (default 0, no deadline)] [--renderer-smoke] [--trace-renderer <new directory>] [--engine-preview | --no-engine-preview] [--mute] [--fps 60 (default; 0 uncapped)] [--profile-engine] [--sample-engine] [--mouse-sensitivity 1.0] [--language auto|en|de|fr|es|it] [--preview-frame <new BMP path>] [--test-input <file>] [--test-quit-file <new file>] [--test-start] [--test-skip-intros]\n", stderr);
            fputs("  --user-data-dir <directory> isolates settings, saves and application caches; omitted preserves installed paths.\n", stderr);
            fputs("  --rom <extracted default.xex> selects a dump. --setup remembers the selection for later launches. --build-dir is an alias for --user-data-dir.\n", stderr);
            fputs("  --game accepts an extracted directory or default.xex. --user-data-dir overrides RECOMPLAUNCHER_DATA.\n", stderr);
            fputs("  --installed-profile uses saves already in this release with a selected external game folder.\n", stderr);
            fputs("  --prepare verifies --game-dir and initializes the launcher achievement file without starting the game. Supply --user-data-dir or RECOMPLAUNCHER_DATA.\n", stderr);
            fputs("  --brightness 50..200 --subtitle-scale 50..200 --anisotropy 1|2|4|8|16 --aspect auto|stretch-4x3\n"
                  "  --antialiasing off|fxaa|smaa|msaa2x|msaa4x|msaa8x --[no-]bloom --[no-]motion-blur --[no-]reduce-light-flicker\n", stderr);
            fputs("  --test-input file lines (max 256, own-process diagnostics only): numeric '<key> [<holdMs 1..10000>]' (bare menu keys hold 250ms, I/J/K/L hold 2000ms; gameplay keys WASD/E/R/F/X/Z/C/Q/G/1-4/Tab/Back/Shift/Ctrl plus arrows/Space/Return/Esc/IJKL; 116=F5 panel,117=gated F6); 'mouse <dx> <dy>' (+/-10000, held 2000ms); 'capture' game screenshots; '0' inspects; 'dev open|close|status|defaults', 'dev mission <ID>', 'dev speed <preset>', 'dev invincible|noclip|ammo|ignore|lights|resolution on|off', 'dev darkness unlock|max', 'dev weapons unlock', 'dev capture <absolute BMP path>'; an invalid line blocks later commands until that line is fixed.\n", stderr);
            fputs("  A recording is such a file written in advance: 'wait <ms 1..600000>', 'wait world|menu|player' ('menu' and 'player' need the developer panel open), '#' comment lines and 'quit' (normal shutdown) let it play unattended; waits ahead of the first command keep --test-skip-intros active.\n", stderr);
            fputs("  Complete each --test-input command with a newline; an owned worker reads at 250ms intervals and publishes after two matching reads. Dispatch checks every 250ms (normally about 750ms total latency). Maximum file size: 256KiB.\n", stderr);
            fputs("  --test-quit-file: the path must not exist at startup. Create it with exactly quit followed by LF or CRLF to request normal window shutdown after two matching background reads. This works independently of --test-input.\n", stderr);
            fputs("  --texture-pack <directory> opts into content-keyed RGBA8 DDS world texture replacements. --dump-textures <new directory> exports eligible originals for authoring (bounded to256 files/128MiB). Omitted leaves original textures.\n",stderr);
            fputs("  --app-poll yield|notify|original selects the application queue wait mode (default yield, experimental notify).\n", stderr);
            fputs("  --graphics d3d11|dxvk selects ordinary D3D11 or an optional local dxvk/ pair on Windows.\n", stderr);
            fputs("  --gpu high-performance|power-saving|system selects a hardware GPU preference (default high-performance).\n", stderr);
            fputs("  --controller auto|xinput|dualsense selects both backends, Steam Input/Xbox, or native PS5 HID.\n", stderr);
            fputs("  --mouse-smoothing on|off spreads uneven mouse input over 16 ms (default off).\n", stderr);
            fputs("  --frame-queue buffered|paced selects standard buffering or experimental frame pacing for camera turns.\n", stderr);
            fputs("  --texture-storage rgba|original-bc retains original BC1/BC3 blocks on compatible textures if selected (default rgba).\n", stderr);
            fputs("  --invincible and --infinite-ammo start with the corresponding F5 assists on for this session.\n", stderr);
            fputs("  --audio-pack DIR and --video-pack DIR select optional local replacement packs.\n", stderr);
            fputs("  --test-input also accepts 'mouse125 <dx> <dy>' (250 samples at 8 ms intervals), 'ring up|right|down|left|center' (default V binding) and 'summon' (Q+F).\n", stderr);
            fputs("  Display: --fullscreen or --windowed; --width W --height H selects window/aspect size; --render-height H controls internal resolution (180..2160, default 720). Alt+Enter toggles borderless fullscreen; enable the F6 resolution shortcut in the F5 developer panel to switch live 720p/1440p with a 720-high guest up to 2048 wide (disabled by default).\n", stderr);
            fputs("  Options > Video Settings contains native PC graphics controls. Saved settings apply unless explicitly overridden. --vsync / --no-vsync overrides vertical sync; --show-fps / --no-show-fps overrides the on-screen FPS counter (F3 toggles it live); --fov 0 (Original) or 60..120 overrides horizontal FOV at 16:9 for this run.\n", stderr);
            fputs("  --model-lod-distance 1|2|4 keeps detailed model meshes visible farther away for this run (default 1).\n", stderr);
            fputs("  --draw-distance N skips generic and physics objects beyond N world units for this run (0 = Original; default 1500; saved as [Display] DrawDistance).\n", stderr);
            fputs("  --no-bloom disables bloom for this run. --anisotropy N selects original filtering (1) or 2x, 4x, 8x or 16x anisotropic filtering.\n", stderr);
            fputs("  --trace-frame-hitches records bounded slow-frame stage timings without enabling per-draw profiling or instruction sampling.\n", stderr);
            fputs("  --sample-renderer samples only active rendering on this game's display thread; opt-in diagnostics add overhead.\n", stderr);
            fputs("  --frame-timeline <new CSV path> records one row per presented frame (display stages, engine frame timing, GPU time, uploads, file reads); F9 adds a marker. See Launch.cmd frame-drops.\n", stderr);
            fputs("  --shadow-capture <new directory> enables two F8 captures of complete rendered frames, shadow resources and matching screenshots.\n",stderr);
            fputs("  --shader-workers N caps startup shader helpers (0 to 3, default 3). Use 0 for serial startup.\n",stderr);
            fputs("  --scene-workers N opts into experimental parallel geometry/texture jobs (up to N helpers); default 0, serial.\n",stderr);
            return (arg == L"--help" || arg == L"-h") ? 0 : 1;
        }
    }
    if ((windowWidth == 0) != (windowHeight == 0) ||
        (windowWidth && (windowWidth < 320 || windowHeight < 180)) || renderHeight < 180 || renderHeight > kMaximumRenderHeight) {
        fputs("Specify both --width (320..16384) and --height (180..16384); render height must be 180..2160.\n", stderr);
        return 1;
    }
    if((rendererSmoke || !enginePreview) && (!texturePackPath.empty() || !textureDumpPath.empty())) {
        fputs("Texture packs/dumps require the gameplay renderer.\n",stderr); return 1;
    }
    if (!frameTimelinePath.empty() && (rendererSmoke || !enginePreview)) {
        fputs("The frame timeline requires the gameplay renderer.\n", stderr); return 1;
    }
    if (!frameTimelinePath.empty() && std::filesystem::exists(frameTimelinePath)) {
        fputs("The frame timeline CSV path must not exist yet.\n", stderr); return 1;
    }
    try {
        if (installedProfile && (prepare || setup || gameDir.empty()))
            throw std::runtime_error("Use --installed-profile with a game path for play only.");
        if (prepare) {
            if (setup) throw std::runtime_error("Omit --setup when using --prepare.");
            if (gameDir.empty() || !DarkRecomp::completeDump(gameDir)) {
                puts("wrong-input game Choose the complete extracted folder containing default.xex, Content and System.");
                return 1;
            }
            const auto profile = launcherUserDataDirectory(userDataDirectory);
            const char* revision = prepareLauncherProfile(profile, [&] {
                puts("progress 0.1 Verifying the extracted Xbox 360 game");
                fflush(stdout);
                try {
                    return verifyGameRevision(gameDir);
                } catch (const UnsupportedGameRevision&) {
                    // RecompLauncher offers the game picker again on this signal.
                    // Report profile, filesystem and runtime faults separately.
                    puts("wrong-input game Unsupported default.xex. Choose a supported Xbox 360 copy. See the setup log for revision details.");
                    throw;
                }
            }, RecompLauncher::prepareProfileFiles);
            std::printf("progress 1 Verified %s and prepared the game profile\n", revision);
            return 0;
        }
        puts("DarkRecomp native Windows AOT runtime - development build, gameplay incomplete");
        wchar_t executable[32768]{};
        const DWORD length = GetModuleFileNameW(nullptr, executable, DWORD(std::size(executable)));
        if (!length || length >= std::size(executable)) throw std::runtime_error("Cannot locate DarkRecomp.exe.");
        const auto bin = std::filesystem::path(executable).parent_path();
        const DarkRecomp::GameSetup selection{bin, launcherUserDataDirectory(userDataDirectory)};
        if (installedProfile) userDataDirectory = selection.installedProfile();
        if (useDxvk) {
            // Select the backend before a first-run shell dialog can load
            // system graphics modules. This path does not need the dump.
            const auto profile = selection.requestedProfile.empty()
                ? DarkRecomp::releaseDirectory(bin) / L"user-data" : selection.requestedProfile;
            DarkRecomp::selectDxvk(bin, profile / L"cache/dxvk");
        } else if (!selection.requestedProfile.empty() && UserDataDetail::underWine()) {
            // Proton supplies its own graphics DLLs. Keep their defaults in
            // the managed profile without changing which DLLs Wine loads.
            DarkRecomp::configureDxvkStorage(selection.requestedProfile / L"cache/dxvk");
        }
        if (gameDir.empty() && !setup) {
            try { gameDir = selection.installedGame(); }
            catch (const std::runtime_error&) {
                // Display, audio and accessibility options can accompany
                // first setup. Never leave unattended diagnostics in a picker.
                if (rendererSmoke || testStart || testSkipIntros || timeout ||
                    !testInputPath.empty() || !testQuitPath.empty() || !rendererTrace.empty() ||
                    !previewFrame.empty() || !frameTimelinePath.empty()) throw;
            }
        }
        if (gameDir.empty()) {
            auto selected = DarkRecomp::chooseDump();
            if (!selected) return 0;
            gameDir = *selected;
            setup = true;
        }
        if (!DarkRecomp::completeDump(gameDir))
            throw std::runtime_error("Select an extracted Xbox 360 game folder containing default.xex, Content and System.");
        if (!installedProfile) userDataDirectory = selection.profileFor(gameDir);
        const auto layout = installedProfile ? ProfileLayout::Installed : ProfileLayout::Automatic;
        const auto dataPaths = resolveUserDataPaths(std::filesystem::absolute(gameDir), userDataDirectory, layout);
        if (dataPaths.isolated) {
            prepareUserDataDirectory(dataPaths);
            Storage::SetSaveRootOverride(dataPaths.saves);
            DarkRecomp::ShaderBytecodeCache::setDefaultDirectoryOverride(dataPaths.shaderCache);
            std::printf("[UserData] root=%ls settings=%ls saves=%ls cache=%ls\n", dataPaths.root.c_str(),
                dataPaths.settings.c_str(), dataPaths.saves.c_str(), dataPaths.guestCache.c_str());
        }
        const auto& settingsPath = dataPaths.settings;
        initializeGameLanguageSetting(loadGameLanguage(settingsPath));
        setMovementStyle(loadMovementStyle(settingsPath));
        if (overrideLanguage) overrideGameLanguageForRun(commandLineLanguage);
        setFieldOfViewSetting(overrideFov ? commandLineFov : DarkRecomp::loadFieldOfView(settingsPath));
        setDrawDistanceSetting(overrideDrawDistance ? commandLineDrawDistance : DarkRecomp::loadDrawDistance(settingsPath));
        if (drawDistanceSetting())
            std::printf("[DrawDistance] objects beyond %u world units are not drawn (characters, pickups and engine paths unchanged)\n",
                        drawDistanceSetting());
        auto activeGraphics = DarkRecomp::loadGraphicsSettings(settingsPath);
        if (overrideFps) activeGraphics.frameRateLimit = targetFps;
        if (overrideFullscreen) activeGraphics.fullscreen = fullscreen;
        if (overrideRenderHeight) activeGraphics.renderHeight = renderHeight;
        if (overrideVsync) activeGraphics.verticalSync = verticalSync;
        if (overrideShowFps) activeGraphics.showFps = showFps;
        if (bloom) activeGraphics.bloom = *bloom;
        if (motionBlur) activeGraphics.motionBlur = *motionBlur;
        if (reduceLightFlicker) activeGraphics.reduceLightFlicker = *reduceLightFlicker;
        if (brightness) activeGraphics.brightnessPercent = *brightness;
        if (subtitleScale) activeGraphics.subtitleScalePercent = *subtitleScale;
        if (anisotropy) activeGraphics.anisotropyLevels = *anisotropy;
        if (antialiasing) activeGraphics.antialiasing = *antialiasing;
        if (aspect) activeGraphics.aspectMode = *aspect;
        const auto launchAspect = activeGraphics.aspectMode;
        const bool stretchToFill = launchAspect == DarkRecomp::Native::DisplayAspectMode::Stretch4x3;
        setGraphicsSettings(activeGraphics);
        std::printf("[GraphicsSettings] bloom=%u motionBlur=%u anisotropy=%u antialiasing=%u\n",
            unsigned(activeGraphics.bloom),unsigned(activeGraphics.motionBlur),activeGraphics.anisotropyLevels,
            unsigned(activeGraphics.antialiasing));
        initializeVideoSettingsMenu();
        initializeMenuPointer();
        nativeInput().setKeyboardBindings(DarkRecomp::loadKeyboardBindings(settingsPath));
        nativeInput().setMouseSensitivity(overrideMouseSensitivity ? commandLineMouseSensitivity
                                                                 : DarkRecomp::loadMouseSensitivity(settingsPath));
        std::printf("[MouseSettings] Sensitivity=%.6g source=%s\n", double(nativeInput().mouseSensitivity()),
                    overrideMouseSensitivity ? "command-line" : "saved");
        initializeDeveloperTools();
        targetFps = activeGraphics.frameRateLimit;
        fullscreen = activeGraphics.fullscreen;
        renderHeight = activeGraphics.renderHeight;
        if (!AudioRenderDriver::instance().setMuted(muted))
            throw std::runtime_error("Cannot configure native audio output volume");
        if(manualShadowCapture)configureShadowCapture(rendererTrace);
        else configureRenderTrace(rendererTrace);
        if (enginePreview) enableEnginePreview();
        if (!previewFrame.empty() && std::filesystem::exists(previewFrame))
            throw std::runtime_error("Preview frame path already exists");
        if (!testQuitPath.empty() && std::filesystem::exists(testQuitPath))
            throw std::runtime_error("Diagnostic quit file must not exist at startup");
        Memory addressSpace;
        memory = &addressSpace;
        addressSpace.load(gameDir, userDataDirectory, layout);
        if (setup) DarkRecomp::rememberDump(selection.locationFile(), gameDir);
        PPCContext ctx{};
        addressSpace.initThread(ctx);
        initializeKernel();
        if (!rendererSmoke) {
            RecompLauncher::start(testStart || testSkipIntros || !testInputPath.empty() ||
                                  startInvincible || startInfiniteAmmo);
            // Queue through the F5 controls so the player can turn either off
            // and an assist selected before loading follows the active player.
            if (startInvincible) requestDeveloperInvincibility(true);
            if (startInfiniteAmmo) requestDeveloperInfiniteAmmo(true);
        }
        if (timeout) std::thread([timeout, &ctx] {
            Sleep(timeout);
            fputs("[TIMEOUT] Guest execution exceeded the diagnostic deadline.\n", stderr);
            auto audio = AudioRenderDriver::instance().counters();
            fprintf(stderr, "[Audio] deadline counters: callbacks=%llu submitted=%llu completed=%llu errors=%llu ready=%u worker=%u\n",
                    audio.callbacks, audio.framesSubmitted, audio.buffersCompleted, audio.deviceErrors,
                    unsigned(audio.deviceReady), unsigned(audio.workerRunning));
            printAudioHealth();
            auto input = nativeInput().counters();
            fprintf(stderr, "[Input] deadline counters: polls=%llu connected=%llu nonneutral=%llu changes=%llu\n",
                    input.polls, input.connected, input.nonneutral, input.changes);
            fprintf(stderr, "[Input] native mouse events=%llu\n", input.mouseEvents);
            printPreviewCounters();
            printContext(ctx);
            finishAudioEvidence();
            StallProfiler::shutdown();
            fflush(nullptr);
            terminateNativeProcess(5);
        }).detach();

        SetProcessDPIAware();
        NativeDisplaySize requestedSize{windowWidth ? windowWidth : 1280, windowHeight ? windowHeight : 720};
        if (fullscreen && !windowWidth) {
            MONITORINFO monitor{sizeof(MONITORINFO)};
            if (!GetMonitorInfoW(MonitorFromPoint(POINT{0,0}, MONITOR_DEFAULTTOPRIMARY), &monitor))
                throw std::runtime_error("Cannot determine display resolution");
            requestedSize = {uint32_t(monitor.rcMonitor.right - monitor.rcMonitor.left),
                             uint32_t(monitor.rcMonitor.bottom - monitor.rcMonitor.top)};
        }
        WNDCLASSEXW windowClass{sizeof(windowClass)};
        windowClass.lpfnWndProc = NativeWindowProc;
        windowClass.hInstance = GetModuleHandleW(nullptr);
        windowClass.hIcon = static_cast<HICON>(LoadImageW(windowClass.hInstance,
            MAKEINTRESOURCEW(IDI_DARKRECOMP), IMAGE_ICON,
            GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_SHARED));
        windowClass.hIconSm = static_cast<HICON>(LoadImageW(windowClass.hInstance,
            MAKEINTRESOURCEW(IDI_DARKRECOMP), IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
        windowClass.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        windowClass.lpszClassName = L"DarkRecompNativeWindow";
        RegisterClassExW(&windowClass);
        NativeDisplaySize restoredSize = requestedSize;
        if (fullscreen) {
            const float scale = (std::min)({1.f, 1280.f / requestedSize.width, 720.f / requestedSize.height});
            restoredSize = {uint32_t(requestedSize.width * scale), uint32_t(requestedSize.height * scale)};
        }
        RECT client{0, 0, LONG(restoredSize.width), LONG(restoredSize.height)};
        AdjustWindowRect(&client, WS_OVERLAPPEDWINDOW, FALSE);
        StartupTrace::mark("window-create.begin");
        HWND window = CreateWindowW(windowClass.lpszClassName, L"The Darkness - DarkRecomp",
            WS_OVERLAPPEDWINDOW | WS_VISIBLE | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT,
            client.right - client.left, client.bottom - client.top, nullptr, nullptr,
            windowClass.hInstance, nullptr);
        if (!window) throw std::runtime_error("Cannot create native display window");
        StartupTrace::mark("window-create.end");
        NativeStartupMessagePump startupPump(window);
        startupPump.pump();
        NativeDisplayWindow displayWindow(window);
        if (fullscreen) displayWindow.toggleFullscreen();
        nativeInput().attachWindow(window);
        nativeInput().windowMessage(window, WM_ACTIVATEAPP, GetForegroundWindow() == window, 0);
        struct ClearMouseWindow { ~ClearMouseWindow() { mouseWindow = nullptr; developerToolsWindow = nullptr; achievementsWindow = nullptr; } };
        NativeMouseWindow mouse(window); mouseWindow = &mouse;
        NativeResolutionStatus resolutionStatus(window);
        if (!mouse.registered()) throw std::runtime_error("Cannot register native raw mouse input");
        DeveloperToolsWindow developerTools(window, mouse, [](bool enabled) {
            resolutionShortcut.setEnabled(enabled);
        }); developerToolsWindow = &developerTools;
        AchievementsWindow achievements(window, mouse); achievementsWindow = &achievements;
        ClearMouseWindow clearMouseWindow;
        puts("[Input] Native Win32 keyboard/raw mouse ready. Keyboard/mouse gameplay captures automatically after menus; click to recapture after manual release/Alt-Tab. Esc releases, F1 controls, F5 developer tools; optional F6 720p/1440p shortcut starts disabled. WASD=move; E=use; R=reload; captured Space=jump; menu Space=confirm/skip.");
        if (!testInputPath.empty())
            puts("[InputTest] Opt-in script active: '<key> [<holdMs 1..10000>]' (bare menu 250ms, I/J/K/L 2000ms; 116=F5 panel,117=gated F6), 'mouse <dx> <dy>', 'capture', '0' inspect; 'dev open|close|status|defaults', 'dev mission <ID>', 'dev speed <preset>', 'dev invincible|noclip|ammo|ignore|lights|resolution on|off', 'dev darkness unlock|max', 'dev weapons unlock', 'dev capture <absolute BMP path>'; an invalid line blocks later commands until fixed; release lines report poll/nonneutral/change deltas.");

        DarkRecomp::CDisplayContextD3D11 display(true, gpuPreference);
        RECT actualClient{}; GetClientRect(window, &actualClient);
        // Windows may place the new window on a different monitor. Derive
        // automatic fullscreen aspect from the monitor it actually occupies.
        if (fullscreen && !windowWidth)
            requestedSize = {uint32_t(actualClient.right), uint32_t(actualClient.bottom)};
        const auto renderSize = renderSizeForDisplay(requestedSize, renderHeight, activeGraphics.aspectMode);
        const auto resolutionScale = nativeResolutionScale(renderSize);
        mouse.setRenderHeight(renderSize.height);
        if (!setNativeVideoMode(renderSize.width / resolutionScale, renderSize.height / resolutionScale))
            throw std::runtime_error("Requested render aspect or size is unsupported");
        StartupTrace::mark("display-init.begin");
        startupPump.pump();
        display.Init(window, uint32_t(actualClient.right), uint32_t(actualClient.bottom));
        startupPump.pump();
        StartupTrace::mark("display-init.end");
        setMenuPointerDisplay(renderSize.width, renderSize.height, uint32_t(actualClient.right),
                              uint32_t(actualClient.bottom), stretchToFill);
        displayResizePending = false;
        std::printf("[Display] output=%ldx%ld render=%ux%u aspect=%.6f fullscreen=%u scale=%u guest=%ux%u\n",
                    actualClient.right, actualClient.bottom, renderSize.width, renderSize.height,
                    double(renderSize.width) / renderSize.height, unsigned(fullscreen), resolutionScale,
                    renderSize.width / resolutionScale, renderSize.height / resolutionScale);
        setNativeDisplayContext(&display);
        if (rendererSmoke) {
            display.Clear(DarkRecomp::CDisplayContextD3D11::ClearAll,
                          0.2f, 0.5f, 0.9f, 1.0f, 1.0f);
            uint32_t pixel = 0;
            if (!display.ReadbackCenterPixel(pixel)) {
                fputs("[Frame] D3D11 readback failed.\n", stderr);
                return 6;
            }
            // Verify requested color before Present discards the back buffer.
            const int expected[] = {51, 128, 230, 255};
            for (unsigned channel = 0; channel < 4; ++channel) {
                const int actual = (pixel >> (channel * 8)) & 255;
                if (actual < expected[channel] - 1 || actual > expected[channel] + 1) {
                    fprintf(stderr, "[Frame] Incorrect native clear color: 0x%08X\n", pixel);
                    return 7;
                }
            }
            const HRESULT presentStatus = display.Present();
            if (FAILED(presentStatus)) {
                fprintf(stderr, "[Frame] D3D11 Present failed: 0x%08X\n", unsigned(presentStatus));
                return 6;
            }
            printf("[Frame] Native diagnostic clear verified; center RGBA=0x%08X; Present status=0x%08X\n",
                   pixel, unsigned(presentStatus));
            display.Destroy();
            return 0;
        }
        puts("[Boot] Native D3D11 display initialized; calling original game entry at 0x828AA3E8");
        std::unique_ptr<DarkRecomp::EnginePreviewD3D11> preview;
        if (enginePreview) {
            StartupTrace::mark("engine-preview.begin");
            preview = std::make_unique<DarkRecomp::EnginePreviewD3D11>(display.GetDevice(), display.GetContext(), display.GetSwapChain(),
                                                                    renderSize.width, renderSize.height, resolutionScale,true,
                                                                    stretchToFill, [&] { startupPump.pump(); }, shaderWorkers);
            StartupTrace::mark("engine-preview.end");
            preview->setDiagnostics(!rendererTrace.empty() && !manualShadowCapture);
            if(!texturePackPath.empty() || !textureDumpPath.empty()) {
                DarkRecomp::TextureMods::Config textures;
                textures.packDirectory=texturePackPath; textures.dumpDirectory=textureDumpPath;
                preview->configureTextureMods(textures);
            }
            setPreviewTextureBudget(preview->textureBudget());
            setPreviewFrameBackpressure(true,true,frameQueue);
            if (frameQueue == PreviewFrameQueue::Paced)
                puts("[EnginePreview] Paced frame queue enabled (experimental).");
            puts("[EnginePreview] Experimental original text, YUV video and BC1/BC3 color rendering; unsupported materials are skipped.");
        }
        bool savedPreview = false;
        unsigned shadowCaptureCount=0,shadowCaptureActive=0;
        bool shadowCapturePending=false;
        if(manualShadowCapture)
            puts("[ShadowCapture] Press F8 once with the shadow visible, then once where it disappears. Two captures maximum; keep still until each capture finishes.");
        unsigned videoCaptureCount = 0;
        unsigned colorCaptureCount = 0, worldCaptureCount = 0;
        const auto inputTestEpoch=GetTickCount64();
        // Anchor opt-in input dispatch to the same clock as the frame timeline.
        LARGE_INTEGER inputTestFrequency{};
        if (!testInputPath.empty() || testStart || testSkipIntros)
            QueryPerformanceFrequency(&inputTestFrequency);
        ULONGLONG nextIntroSkip=inputTestEpoch+3000,worldInputStart=0,keyRelease=0;
        unsigned testKey=0;bool startSent=false, testSummon=false, testRedirect=false;
        ULONGLONG testKeyHoldMs=kTestInputMenuHoldMs;
        InputCounters testKeyBase{};
        unsigned testInputInvalidLogs=0;
        size_t liveInputCount=0,captureInputCount=0,testWaitLine=0;
        ULONGLONG testWaitUntil=0;
        ULONGLONG inputCaptureAt=0,nextInputRead=0;bool liveKey=false;
        NativeTestInputFileReader testInputReader(testInputPath,
            [](const std::filesystem::path& path, HANDLE stop) {
                StallProfiler::Scope read(StallProfiler::Section::FileIO, "native diagnostic script background read");
                return NativeTestInputFileReader::readFile(path, stop);
            });
        if (!testInputPath.empty())
            std::puts("[InputTest] script reads run on an owned worker; complete newline commands publish after two matching reads (250ms polling plus 250ms dispatch, normally about 750ms total latency).");
        NativeTestInputFileReader testQuitReader(testQuitPath, NativeTestInputFileReader::readQuitFile);
        if (!testQuitPath.empty())
            std::puts("[InputTest] Opt-in quit-file worker active; create the new file with one complete 'quit' line to request normal window shutdown.");
        bool testMouse=false;LONG testMouseX=0,testMouseY=0;
        std::jthread mouseSamples;
        bool testRing=false;
        InputCounters testMouseBase{};
        ULONGLONG testMouseUntil=0,nextMouseSample=0;
        ULONGLONG nextWorldCapture = 0;
        ULONGLONG nextColorCapture = 0;
        std::shared_ptr<const DarkRecomp::VideoFrame> lastCapturedVideo;
        std::vector<DarkRecomp::SimpleMesh> previewMeshes;
        double pendingFrameRenderMs=0;
        size_t pendingFrameMeshes=0,pendingSimpleSubmissions=0;
        bool pendingFrameColor=false;
        uint32_t pendingFirstColor=0;
        std::shared_ptr<const DarkRecomp::VideoFrame> pendingFrameVideo;

        int guestStatus = 0;
        NativeTimerResolution timerResolution;
        NativeFramePacer framePacer(targetFps);
        // Present/input thread above normal: level loads saturate cores with
        // engine workers and previously starved presentation for seconds.
        configureGameThread("display",THREAD_PRIORITY_ABOVE_NORMAL);
        StallWatch::initializeFromEnvironment(addressSpace.base());
        struct StallWatchLifetime {
            ~StallWatchLifetime() { StallWatch::shutdown(); }
        } stallWatchLifetime;
        StallWatch::registerThread(nullptr, "display");
        struct StartupSceneWorkers {
            SceneWorkPool* pool = nullptr;
            ~StartupSceneWorkers() { if (pool) pool->stopForStartupCancellation(); }
        } startupWorkers;
        initializeSceneWorkers(sceneWorkers);
        startupWorkers.pool = &sceneWorkPool();
        startupPump.finish(); // Final poll covers worker initialization, before guest creation.
        displayResizePending = displayResizePending || startupPump.resizePending();
        // Reattach clears host key/button/mouse history, then refresh actual
        // focus. Inputs ignored during loading cannot replay into the guest.
        nativeInput().attachWindow(window);
        nativeInput().windowMessage(window, WM_ACTIVATEAPP, GetForegroundWindow() == window, 0);
        // Opt-in frame timeline. Producer timing, file-read counters and the
        // stall-report threshold must all be configured before guest entry.
        std::unique_ptr<DarkRecomp::FrameTimeline::Recorder> frameTimeline;
        DarkRecomp::GpuFrameTimer gpuTimer;
        if (!frameTimelinePath.empty()) {
            frameTimeline = std::make_unique<DarkRecomp::FrameTimeline::Recorder>(frameTimelinePath);
            setPreviewFrameTimelineEnabled(true);
            FrameIoCounters::enabled = true;
            const bool gpuTiming = gpuTimer.init(display.GetDevice(), display.GetContext());
            const double slowMs = DarkRecomp::FrameTimeline::slowThresholdMs(targetFps);
            // Report only frames that are actually late; ranked contributors
            // of each slow frame replace the per-call wait lines.
            StallProfiler::configureFrameReports(slowMs, false);
            char text[512];
            std::snprintf(text, sizeof(text), "darkrecomp_frame_timeline=1 target_fps=%u vsync=%u budget_ms=%.3f slow_threshold_ms=%.3f frame_queue=%s",
                targetFps, unsigned(activeGraphics.verticalSync), DarkRecomp::FrameTimeline::budgetMs(targetFps), slowMs,
                frameQueue == PreviewFrameQueue::Paced ? "paced" : "buffered");
            frameTimeline->comment(text);
            std::snprintf(text, sizeof(text), "output=%ldx%ld render=%ux%u scale=%u fullscreen=%u antialiasing=%u",
                actualClient.right, actualClient.bottom, renderSize.width, renderSize.height, resolutionScale,
                unsigned(fullscreen), unsigned(activeGraphics.antialiasing));
            frameTimeline->comment(text);
            std::snprintf(text, sizeof(text), "origin_qpc=%llu qpc_frequency=%llu origin_steady_ns=%lld stall_profiler=%u gpu_timing=%u",
                frameTimeline->originQpc(), frameTimeline->qpcFrequency(), (long long)frameTimeline->originSteadyNs(),
                unsigned(StallProfiler::enabled()), unsigned(gpuTiming));
            frameTimeline->comment(text);
            std::printf("[FrameTimeline] enabled csv=%s targetFps=%u slowThresholdMs=%.3f gpuTiming=%u stallProfiler=%u markerKey=F9\n",
                reinterpret_cast<const char*>(frameTimelinePath.u8string().c_str()), targetFps, slowMs,
                unsigned(gpuTiming), unsigned(StallProfiler::enabled()));
        }
        StartupTrace::mark("guest-thread-create.begin");
        std::thread guest([&] {
            StartupTrace::mark("guest-thread.enter");
            configureGameThread("engine");
            FrameIoCounters::engineThreadId.store(GetCurrentThreadId(), std::memory_order_relaxed);
            // The guest context is thread-local for diagnostics and APC delivery.
            currentContext = &ctx;
            StallWatch::registerThread(&ctx, "engine");
            guestStatus = runGuest(ctx, addressSpace.base());
            StallWatch::unregisterThread();
            fprintf(stderr, "[STOP] Guest execution ended with status %d.\n", guestStatus);
            // Worker threads still own guest memory. A failed main entry must
            // use process teardown before the address space destructor runs.
            if (guestStatus) { StallProfiler::shutdown(); fflush(nullptr); terminateNativeProcess(guestStatus); }
            PostMessageW(window, WM_CLOSE, 0, 0);
        });
        startupWorkers.pool = nullptr; // Guest creation succeeded: retain normal pool lifetime.
        StartupTrace::mark("guest-thread-create.end");

        NativeCpuSampler sampler(guest.native_handle(),sampleEngine,sampleWorkers,sampleRendererCpu);
        MSG message{};
        FrameMetrics performance;
        FpsCounter fpsCounter;
        fpsCounter.reset();
        if (activeGraphics.showFps && preview) preview->setFpsOverlayText(fpsCounter.text());
        uint64_t unchangedDisplaySkips = 0;
        uint64_t texturePreloadPrepared=0,texturePreloadBytes=0,texturePreloadFailures=0;
        double texturePreloadMs=0,texturePreloadMaxMs=0;
        FrameOutlierTrace outlier;
        // Stage-boundary clocks work independently of per-draw profiling and
        // instruction sampling, so normal launches can diagnose slow frames.
        const bool outlierOn = traceFrameHitches || profileEngineCpu || frameTimeline;
        outlier.reset(outlierOn ? FrameMetrics::now() : FrameMetrics::Clock::time_point{});
        outlier.setEnabled(outlierOn);
        // Frame-timeline state: display-thread only. Cumulative samples are
        // differenced at each accepted frame, so every row covers one interval.
        uint64_t timelineGpuSerial = 0, timelineGpuId = 0, timelineStallSerial = 1;
        unsigned timelineMarkers = 0;
        bool timelineReportPending = false, timelineHaveBaseline = false;
        std::optional<PreviewFrameDiagnostics> timelineProducer;
        DarkRecomp::FrameTimeline::HostSample timelineHost;
        FrameIoCounters::Totals timelineIo;
        DarkRecomp::RenderWorkCounters previousWork;
        auto closeFrameTimeline = [&]() noexcept { if (frameTimeline) frameTimeline->close(); };
        std::printf("[FrameHitchTrace] enabled=%u thresholdMs=%.1f minLogGapMs=%.0f maxLines=%u profileEngine=%u sampleEngine=%u sampleWorkers=%u sampleRenderer=%u automaticCaptures=%u\n",
            unsigned(outlierOn), FrameOutlierTrace::kThresholdMs, FrameOutlierTrace::kMinEmitGapMs,
            FrameOutlierTrace::kMaxLines, unsigned(profileEngineCpu), unsigned(sampleEngine),
            unsigned(sampleWorkers), unsigned(sampleRendererCpu), unsigned(!previewFrame.empty()));
        std::printf("[Performance] Native frame target=%u; engine frames are counted independently of presentation.\n", targetFps);
        std::puts("[PerformanceDefinition] version=3 frameTimestamp=Present-return frameCount=new-engine-frame-and-S_OK worldCount=accepted-world-frame presents=all-calls-presentOk-presentOccluded-presentFailed-presentOther rendered=all-rendered-frames renderedFPS=rendered-per-second renderCPUms=accepted-render-only intervals=completed-accepted-frame-returns-not-scanout lastAcceptedAgeMs=since-last-accepted-or-since-start intervalSamples=completed-interval-count haveAcceptedFrame=any-accepted-yet historicalFrameTimestamp=render-completion");
        // Keep one root scope for the display run so message/input work and
        // other loop logic appear in frame totals between the child scopes.
        StallProfiler::Scope stallDisplay(StallProfiler::Section::Other, "native display loop");
        StallProfiler::frameBoundary("display");
        // Called only between frames. Preview migrates its resources and the
        // world targets together, leaving the old raster usable on failure.
        auto applyRaster = [&](NativeDisplaySize target, uint32_t scale, bool shortcut) {
            const char* tag = shortcut ? "ResolutionHotkey" : "ResolutionMenu";
            const auto started = FrameMetrics::now();
            displayReuse.invalidate();
            try {
                StallProfiler::Scope resize(StallProfiler::Section::Rendering, "native render target resize");
                preview->resizeRenderTarget(target.width, target.height, scale);
            } catch (const std::exception& error) {
                resolutionStatus.show(L"Resolution switch failed. Keeping the current image size.");
                std::fprintf(stderr, "[%s] failed: %s\n", tag, error.what());
                return false;
            }
            mouse.setRenderHeight(target.height);
            RECT client{};
            GetClientRect(window, &client);
            setMenuPointerDisplay(target.width, target.height, uint32_t(client.right),
                                  uint32_t(client.bottom), stretchToFill);
            resolutionStatus.show(L"Render resolution: " + std::to_wstring(target.width) + L" x " +
                std::to_wstring(target.height) + (shortcut ? L" (F6 to switch)" : L""));
            std::printf("[%s] applied render=%ux%u scale=%u guest=%ux%u elapsedMs=%.3f\n",
                tag, target.width, target.height, scale, target.width / scale, target.height / scale,
                FrameMetrics::ms(started));
            return true;
        };
        std::optional<ULONGLONG> pendingMenuResize;
        bool firstMessagePump = true;
        StartupTrace::mark("display-loop-pump.first.begin");
        while (message.message != WM_QUIT) {
            FrameMetrics::Clock::time_point loopTop{}, afterPump{}, takeEnd{}, renderEnd{}, postEnd{}, pacerEnd{};
            if (outlierOn) {
                loopTop = FrameMetrics::now();
                outlier.onLoopTop(loopTop);
            }
            {
            StallProfiler::Scope drain(StallProfiler::Section::Other, "native message drain");
            while (takeProfiledNativeMessage(message)) {
                StallProfiler::Scope dispatch(StallProfiler::Section::Other, "native message handling",
                    0, 0, message.message, "win32-message");
                // F9 marks "I just saw a drop" in the timeline. The key is
                // still dispatched normally, so a user binding keeps working.
                if (frameTimeline && message.message == WM_KEYDOWN && message.wParam == VK_F9 &&
                    !(message.lParam & (LPARAM(1) << 30))) {
                    ++timelineMarkers;
                    std::fprintf(stderr, "[FrameTimeline] marker=%u tMs=%.3f\n", timelineMarkers,
                        FrameMetrics::ms(frameTimeline->origin(), FrameMetrics::now()));
                }
                if (keyboardMenuInputBlocked() && message.hwnd == window &&
                    (message.message == WM_KEYDOWN || message.message == WM_KEYUP ||
                     message.message == WM_SYSKEYDOWN || message.message == WM_SYSKEYUP)) {
                    DispatchMessageW(&message);
                    continue;
                }
                if (achievements.isOpen() && message.message == WM_KEYDOWN && message.wParam == VK_F5) {
                    if (!(message.lParam & (LPARAM(1) << 30))) {
                        achievements.close();
                        developerTools.toggle();
                    }
                    continue;
                }
                if (achievements.handleMessage(message)) continue;
                if (developerTools.handleMessage(message)) continue;
                if (message.hwnd == window && message.message == WM_KEYDOWN && message.wParam == VK_F3 &&
                    !(message.lParam & (LPARAM(1) << 30))) {
                    auto toggled = graphicsSettings();
                    toggled.showFps = !toggled.showFps;
                    setGraphicsSettings(toggled);
                    const bool saved = DarkRecomp::saveShowFps(settingsPath, toggled.showFps);
                    reportDisplaySettingsSave(saved);
                    if (!saved) std::fputs("[Settings] Could not save the FPS counter preference.\n", stderr);
                    std::printf("[FpsCounter] showFps=%u\n", unsigned(toggled.showFps));
                }
                if(manualShadowCapture && message.hwnd==window && message.message==WM_KEYDOWN &&
                   message.wParam==VK_F8 && !(message.lParam&(LPARAM(1)<<30))) {
                    if(preview && !shadowCapturePending && !shadowCaptureActive && shadowCaptureCount<2) {
                        shadowCapturePending=true;
                        std::printf("[ShadowCapture] requested=%u; waiting for a complete render-frame boundary.\n",shadowCaptureCount+1);
                    }
                    continue;
                }
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
            }
            if (firstMessagePump) {
                StartupTrace::mark("display-loop-pump.first.end");
                firstMessagePump = false;
            }
            if (message.message == WM_QUIT) break;
            if (!testQuitPath.empty()) {
                const auto quit = testQuitReader.latest();
                if (quit && quit->size() == 1 && quit->front() == "quit") {
                    std::puts("[InputTest] quit-file requested; closing native display normally.");
                    PostMessageW(window, WM_CLOSE, 0, 0);
                    continue;
                }
            }
            {
                StallProfiler::Scope update(StallProfiler::Section::Other, "native achievements update");
                if (!developerTools.isOpen() && !keyboardMenuInputBlocked()) achievements.update();
            }
            {
                StallProfiler::Scope capture(StallProfiler::Section::Other, "native mouse capture update");
                mouse.updateGameplayCapture(!developerTools.isOpen() && !achievements.isOpen());
            }
            KeyboardMenuSaveRequest keyboardSave;
            {
            StallProfiler::Scope requests(StallProfiler::Section::Other, "native input settings requests");
            if (takeMovementStyleSaveRequest()) {
                const auto style = movementStyle();
                const bool saved = saveMovementStyle(settingsPath, style);
                reportMovementStyleSave(saved);
                std::printf("[MovementSettings] Style=%.*s save=%u\n", int(movementStyleName(style).size()),
                    movementStyleName(style).data(), unsigned(saved));
            }
            if (takeMouseSensitivitySaveRequest()) {
                StallProfiler::Scope save(StallProfiler::Section::FileIO, "native mouse sensitivity save");
                const auto value = nativeInput().mouseSensitivity();
                const bool saved = DarkRecomp::saveMouseSensitivity(settingsPath, value);
                reportMouseSensitivitySave(saved);
                std::printf("[MouseSettings] Sensitivity=%.6g save=%u\n", double(value), unsigned(saved));
            }
            if (takeKeyboardMenuSaveRequest(keyboardSave)) {
                StallProfiler::Scope save(StallProfiler::Section::FileIO, "native keyboard bindings save");
                const bool saved = DarkRecomp::saveKeyboardBindings(settingsPath, keyboardSave.bindings) &&
                                   nativeInput().setKeyboardBindings(keyboardSave.bindings);
                reportKeyboardMenuSave(keyboardSave.id, saved);
                std::printf("[KeyboardMenu] Save id=%llu success=%u\n", keyboardSave.id, unsigned(saved));
            }
            }
            if (takeExitGameRequest()) {
                std::puts("[Menu] Exit Game confirmed; closing native display.");
                PostMessageW(window, WM_CLOSE, 0, 0);
                continue;
            }
            {
                StallProfiler::Scope status(StallProfiler::Section::Other, "native resolution status update");
                resolutionStatus.update();
            }
            try {
                StallProfiler::Scope settings(StallProfiler::Section::Other, "native display settings and resize");
                const bool frameOpen=preview && preview->frameInProgress();
                if (!frameOpen) {
                    if (resolutionShortcut.takeToggle()) {
                        const auto guestMode = nativeVideoMode();
                        const auto scale = preview ? resolutionShortcutScale(
                            {guestMode.width, guestMode.height}, preview->renderHeight()) : 0u;
                        if (!scale) {
                            resolutionStatus.show(L"F6 is unavailable at this launch resolution/aspect.");
                            std::printf("[ResolutionHotkey] unavailable guest=%ux%u; requires a 720-high guest up to 2048 wide.\n",
                                guestMode.width, guestMode.height);
                        } else {
                            const NativeDisplaySize next{guestMode.width * scale, guestMode.height * scale};
                            if (applyRaster(next, scale, true)) {
                                pendingMenuResize.reset();
                                auto updated = graphicsSettings();
                                updated.renderHeight = activeGraphics.renderHeight = next.height;
                                setGraphicsSettings(updated);
                                requestDisplaySettingsSave();
                            }
                        }
                    }
                    if (fullscreenTogglePending) {
                        fullscreenTogglePending = false;
                        auto selected = graphicsSettings();
                        selected.fullscreen = !displayWindow.fullscreen();
                        setGraphicsSettings(selected);
                        requestDisplaySettingsSave();
                    }
                    if (takeDisplaySettingsSaveRequest()) {
                        StallProfiler::Scope save(StallProfiler::Section::FileIO, "native display settings save");
                        displayReuse.invalidate();
                        const bool saved = DarkRecomp::saveDisplaySettings(settingsPath, fieldOfViewSetting(), graphicsSettings(),
                                                                          gameLanguageSetting());
                        reportDisplaySettingsSave(saved);
                        if (!saved) std::fputs("[Settings] Could not save display/language settings.\n", stderr);
                    }
                    const auto selected = graphicsSettings();
                    if (selected != activeGraphics) displayReuse.invalidate();
                    if (selected.showFps != activeGraphics.showFps) {
                        if (selected.showFps) {
                            fpsCounter.reset();
                            if (preview) preview->setFpsOverlayText(fpsCounter.text());
                        } else if (preview) {
                            preview->setFpsOverlayText({});
                        }
                    }
                    if (selected.frameRateLimit != activeGraphics.frameRateLimit)
                        framePacer.setFrameRate(selected.frameRateLimit);
                    if (selected.fullscreen != displayWindow.fullscreen()) {
                        StallProfiler::Scope fullscreen(StallProfiler::Section::Other, "native fullscreen toggle");
                        mouse.suspend(); displayWindow.toggleFullscreen();
                    }
                    // Wait for arrow-key repeats to settle before allocating
                    // large targets. An aspect change always needs a restart.
                    if (selected.renderHeight != activeGraphics.renderHeight ||
                        selected.aspectMode != activeGraphics.aspectMode)
                        pendingMenuResize = GetTickCount64() + 300;
                    if (pendingMenuResize && GetTickCount64() >= *pendingMenuResize) {
                        pendingMenuResize.reset();
                        const auto guest = nativeVideoMode();
                        const auto next = menuResolutionTarget(requestedSize, {guest.width, guest.height},
                                                               selected.renderHeight, selected.aspectMode, launchAspect);
                        if (preview && next.liveScale) {
                            applyRaster(next.raster, next.liveScale, false);
                        } else {
                            resolutionStatus.show(L"Restart the game to apply this resolution or aspect.");
                            std::printf("[ResolutionMenu] restart required render=%ux%u guest=%ux%u\n",
                                next.raster.width, next.raster.height, guest.width, guest.height);
                        }
                    }
                    activeGraphics = selected;
                }
                if (displayResizePending && !frameOpen && !IsIconic(window)) {
                    StallProfiler::Scope resize(StallProfiler::Section::Rendering, "native display target resize");
                    displayResizePending = false;
                    displayReuse.invalidate();
                    RECT size{}; GetClientRect(window, &size);
                    if (size.right > 0 && size.bottom > 0) {
                        if (preview) preview->releaseDisplayTarget();
                        display.Resize(uint32_t(size.right), uint32_t(size.bottom));
                        setMenuPointerDisplay(preview ? preview->renderWidth() : renderSize.width,
                            preview ? preview->renderHeight() : renderSize.height, uint32_t(size.right),
                            uint32_t(size.bottom), stretchToFill);
                    }
                }
            } catch (const std::exception& resizeError) {
                std::fprintf(stderr, "[Display] Resize failed: %s\n", resizeError.what());
                closeFrameTimeline();
                StallProfiler::shutdown();
                fflush(nullptr);
                terminateNativeProcess(6); // Guest threads still own the address space.
            }
            // Opt-in integration input enters the same native input adapter
            // exercised by InputContract. It sends no input to another process.
            const auto inputNow=GetTickCount64();
            {
            StallProfiler::Scope diagnostic(StallProfiler::Section::Other, "native diagnostic input");
            if (testSummon && !testRedirect && inputNow + 250 >= keyRelease) {
                nativeInput().windowMessage(window, WM_KEYDOWN, 'F', 0);
                testRedirect = true;
            }
            if(testKey && inputNow>=keyRelease) {
                if (testRedirect) {
                    nativeInput().windowMessage(window, WM_KEYUP, 'F', 0);
                    testRedirect = testSummon = false;
                }
                MSG keyMessage{window, WM_KEYUP, WPARAM(testKey), 0};
                if (!nativeInput().windowMessage(window,WM_KEYUP,testKey,0) &&
                    !resolutionShortcut.handle(WM_KEYUP, testKey, 0)) developerTools.handleMessage(keyMessage);
                LARGE_INTEGER releasedAt{};
                QueryPerformanceCounter(&releasedAt);
                nativeInput().windowMessage(window,WM_ACTIVATEAPP,GetForegroundWindow()==window,0);
                const auto released=nativeInput().counters();
                std::printf("[InputTest] released key=%u elapsed=%llu polls=+%llu nonneutral=+%llu changes=+%llu qpc=%llu hz=%llu\n",
                    testKey, inputNow-inputTestEpoch, released.polls-testKeyBase.polls,
                    released.nonneutral-testKeyBase.nonneutral, released.changes-testKeyBase.changes,
                    static_cast<unsigned long long>(releasedAt.QuadPart),
                    static_cast<unsigned long long>(inputTestFrequency.QuadPart));
                testKey=0;
                if(liveKey){inputCaptureAt=inputNow+1000;captureInputCount=liveInputCount;liveKey=false;}
            }
            if(!worldInputStart && previewWorldActive())worldInputStart=inputNow;
            if(!testKey && !testMouse && testStart && worldInputStart && !startSent && inputNow>=worldInputStart+4000) {
                testKey=VK_RETURN;testKeyHoldMs=kTestInputMenuHoldMs;startSent=true;
            } else if(!testKey && !testMouse && testSkipIntros && !worldInputStart && inputNow>=nextIntroSkip) {
                testKey=VK_SPACE;testKeyHoldMs=kTestInputMenuHoldMs;nextIntroSkip=inputNow+5000;
            }
            if(!testKey && !testMouse && !testInputPath.empty() && inputNow>=nextInputRead) {
                StallProfiler::Scope commands(StallProfiler::Section::Other, "native diagnostic command snapshot and dispatch");
                nextInputRead=inputNow+250;
                const auto commandsSnapshot = testInputReader.latest();
                size_t count=0;
                if (commandsSnapshot) for (const auto& command : *commandsSnapshot) {
                    ++count;
                    if(count<=liveInputCount)continue;
                    // Explicit diagnostic commands take over from automatic
                    // intro skipping, so synthetic Space cannot activate a
                    // menu while a live test is navigating it.
                    // A recording's waits and comments leave that skipping
                    // on: they sit ahead of its first real command.
                    const bool waiting = command.starts_with("wait ");
                    if (!command.empty() && !waiting && command.front() != '#') testSkipIntros = false;
                    std::istringstream fields(command);
                    if(!command.empty() && command.front()=='#') {liveInputCount=count;continue;}
                    if(waiting) {
                        TestInputWait waitKind=TestInputWait::Milliseconds;ULONGLONG waitMs=0;
                        if(parseTestInputWaitLine(command,waitKind,waitMs)) {
                            bool elapsed=false;
                            if(waitKind==TestInputWait::Milliseconds) {
                                if(testWaitLine!=count) {testWaitLine=count;testWaitUntil=inputNow+waitMs;}
                                elapsed=inputNow>=testWaitUntil;
                            } else if(waitKind==TestInputWait::World) elapsed=worldInputStart!=0;
                            else {
                                const auto developer=developerSnapshot();
                                elapsed=waitKind==TestInputWait::Menu?developer.canLoadMission:developer.hasActivePlayer;
                            }
                            if(!elapsed)break;
                            liveInputCount=count;
                            std::printf("[InputTest] wait %zu done elapsed=%llu\n",count,inputNow-inputTestEpoch);
                            continue;
                        }
                    }
                    if(command=="quit") {
                        liveInputCount=count;
                        std::puts("[InputTest] script quit; closing native display normally.");
                        PostMessageW(window, WM_CLOSE, 0, 0);
                        break;
                    }
                    if (command == "summon") {
                        testKey = 'Q'; testKeyHoldMs = 750; liveInputCount = count;
                        liveKey = testSummon = true;
                        break;
                    }
                    if(command.starts_with("ring ")) {
                        std::string token, direction, extra;
                        if (!(fields >> token >> direction) || (fields >> extra)) break;
                        const int dx = direction == "right" ? 80 : direction == "left" ? -80 : 0;
                        const int dy = direction == "down" ? 80 : direction == "up" ? -80 : 0;
                        if (!dx && !dy && direction != "center") break;
                        nativeInput().windowMessage(window, WM_SETFOCUS, 0, 0);
                        nativeInput().setMouseLookEnabled(true);
                        nativeInput().windowMessage(window, WM_KEYDOWN, 'V', 0);
                        nativeInput().mouseMotion(dx, dy);
                        testRing = testMouse = true;
                        testMouseUntil = inputNow + 1500;
                        testMouseBase = nativeInput().counters();
                        liveInputCount = count;
                        break;
                    }
                    if(command.starts_with("mouse ") || command.starts_with("mouse125 ")) {
                        const auto motion = parseTestMouseMotion(command);
                        if (!motion) break;
                        const auto [dx, dy, fixedRate] = *motion;
                        nativeInput().windowMessage(window,WM_SETFOCUS,0,0);
                        nativeInput().setMouseLookEnabled(true);
                        testMouse=true;testMouseX=dx;testMouseY=dy;testMouseUntil=inputNow+2000;nextMouseSample=inputNow;
                        testMouseBase=nativeInput().counters();
                        liveInputCount=count;
                        LARGE_INTEGER time{}, hz{};
                        QueryPerformanceCounter(&time);
                        QueryPerformanceFrequency(&hz);
                        std::printf("[InputTest] native mouse dx=%ld dy=%ld elapsed=%llu qpc=%llu hz=%llu sampleHz=%u\n",
                            dx,dy,inputNow-inputTestEpoch,time.QuadPart,hz.QuadPart,fixedRate ? 125u : 0u);
                        if (fixedRate) {
                            // Feed the same accumulator as raw input without depending on
                            // presentation. Leave time to consume the last sample on release.
                            testMouseUntil += 100;
                            mouseSamples = std::jthread([dx, dy](std::stop_token stop) {
                                const auto start = std::chrono::steady_clock::now();
                                for (int i = 0; i < 250; ++i) {
                                    std::this_thread::sleep_until(start + std::chrono::milliseconds(8 * i));
                                    if (stop.stop_requested()) break;
                                    nativeInput().mouseMotion(dx, dy);
                                }
                            });
                        }
                        break;
                    }
                    if(command=="capture") {liveInputCount=count;captureInputCount=count;inputCaptureAt=inputNow;break;}
                    if(command=="0"){liveInputCount=count;captureInputCount=count;
                        if(manualShadowCapture) {
                            if(!shadowCapturePending && !shadowCaptureActive && shadowCaptureCount<2)shadowCapturePending=true;
                        } else {
                            inputCaptureAt=inputNow;inspectNextEngineFrame();if(preview)preview->inspectNextWorldFrame();
                        }
                        break;}
                    if(command.starts_with("achievements ")) {
                        std::istringstream words(command);
                        std::string prefix, action;
                        words >> prefix >> action;
                        if (action == "open") developerTools.close();
                        if (achievements.handleTestCommand(command)) {
                            liveInputCount=count;
                            continue;
                        }
                    }
                    if(command.starts_with("dev ")) {
                        std::istringstream words(command);
                        std::string prefix, action;
                        words >> prefix >> action;
                        if (action == "open") achievements.close();
                        if (developerTools.handleTestCommand(command)) {
                            liveInputCount=count;
                            continue;
                        }
                    }
                    if(command == "keyboard status") {
                        std::printf("[KeyboardMenu] capture=%u reload=%s status=%s\n", unsigned(keyboardMenuCaptureActive()),
                            keyboardMenuLabel("darkrecomp.keyboard.bind.10.0").c_str(),
                            keyboardMenuLabel("darkrecomp.keyboard.status").c_str());
                        liveInputCount=count;
                        continue;
                    }
                    if(command.starts_with("pointer ") || command.starts_with("click ")) {
                        std::string token, extra; int x=0,y=0;
                        RECT pointerClient{}; GetClientRect(window,&pointerClient);
                        if (!(fields>>token>>x>>y) || (fields>>extra) || x<0 || y<0 ||
                            x>=pointerClient.right || y>=pointerClient.bottom) break;
                        nativeInput().windowMessage(window,WM_SETFOCUS,0,0);
                        const LPARAM point=MAKELPARAM(x,y);
                        nativeInput().windowMessage(window,WM_MOUSEMOVE,0,point);
                        if(token=="click") {
                            nativeInput().windowMessage(window,WM_LBUTTONDOWN,MK_LBUTTON,point);
                            nativeInput().windowMessage(window,WM_LBUTTONUP,0,point);
                        }
                        liveInputCount=count; captureInputCount=count; inputCaptureAt=inputNow+1000;
                        std::printf("[InputTest] %s x=%d y=%d elapsed=%llu\n",token.c_str(),x,y,inputNow-inputTestEpoch);
                        break;
                    }
                    unsigned key=0;ULONGLONG hold=kTestInputMenuHoldMs;
                    if(!parseTestInputKeyLine(command,key,hold)) {
                        if(testInputInvalidLogs<8) {
                            ++testInputInvalidLogs;
                            std::fprintf(stderr,"[InputTest] blocked on invalid command %zu elapsed=%llu (later commands wait until this line is fixed)\n",count,inputNow-inputTestEpoch);
                        }
                        break;
                    }
                    testKey=key;testKeyHoldMs=hold;liveInputCount=count;liveKey=true;break;
                }
            }
            if(testMouse) {
                if (testRing && inputNow + 500 >= testMouseUntil) {
                    const auto ring = nativeInput().powerRingView();
                    std::printf("[InputTest] ring open=%u unlocked=%u current=%u hover=%u\n",
                        unsigned(ring.open), unsigned(ring.available), unsigned(ring.current), unsigned(ring.hover));
                    nativeInput().windowMessage(window, WM_KEYUP, 'V', 0);
                    testRing = false;
                    nextMouseSample = testMouseUntil;
                }
                if(inputNow>=testMouseUntil) {
                    mouseSamples = {};
                    nativeInput().setMouseLookEnabled(false);
                    nativeInput().windowMessage(window,WM_ACTIVATEAPP,GetForegroundWindow()==window,0);
                    testMouse=false;inputCaptureAt=inputNow+1000;captureInputCount=liveInputCount;
                    const auto mouseReleased=nativeInput().counters();
                    std::printf("[InputTest] released native mouse elapsed=%llu polls=+%llu nonneutral=+%llu changes=+%llu\n",inputNow-inputTestEpoch,
                        mouseReleased.polls-testMouseBase.polls,mouseReleased.nonneutral-testMouseBase.nonneutral,mouseReleased.changes-testMouseBase.changes);
                } else if(!testRing && !mouseSamples.joinable() && inputNow>=nextMouseSample) {
                    nativeInput().mouseMotion(testMouseX,testMouseY);nextMouseSample=inputNow+16;
                }
            }
            if(testKey && inputNow>=keyRelease) {
                if (testKey == VK_F5 && achievements.isOpen()) achievements.close();
                if (testKey != VK_F5) nativeInput().windowMessage(window,WM_SETFOCUS,0,0);
                MSG keyMessage{window, WM_KEYDOWN, WPARAM(testKey), 0};
                if (!nativeInput().windowMessage(window,WM_KEYDOWN,testKey,0) &&
                    !resolutionShortcut.handle(WM_KEYDOWN, testKey, 0)) developerTools.handleMessage(keyMessage);
                LARGE_INTEGER pressedAt{};
                QueryPerformanceCounter(&pressedAt);
                testKeyBase=nativeInput().counters();
                keyRelease=inputNow+testKeyHoldMs;
                std::printf("[InputTest] pressed key=%u hold=%llums elapsed=%llu qpc=%llu hz=%llu\n",
                    testKey, testKeyHoldMs, inputNow-inputTestEpoch,
                    static_cast<unsigned long long>(pressedAt.QuadPart),
                    static_cast<unsigned long long>(inputTestFrequency.QuadPart));
            }
            }
            if (outlierOn) {
                afterPump = FrameMetrics::now();
                takeEnd = renderEnd = postEnd = pacerEnd = afterPump;
            }
            bool frameRendered=false;
            bool frameWorld=false;
            bool displayCopied=false;
            double frameRenderMs=0;
            if (preview) {
                try {
                    PreviewFramePart part;
                    if (takePreviewFrame(previewMeshes,8,&part)) {
                        displayReuse.invalidate();
                        if(part.first) {
                            if(shadowCapturePending) {
                                shadowCapturePending=false;shadowCaptureActive=++shadowCaptureCount;
                                // Arm the renderer before this first chunk. The
                                // producer may already be building a later frame;
                                // its boundary trace cannot identify this image.
                                preview->inspectNextWorldFrame();
                                std::printf("[ShadowCapture] begin=%u\n",shadowCaptureActive);
                            }
                            pendingFrameRenderMs=0;pendingFrameMeshes=pendingSimpleSubmissions=0;
                            pendingFrameColor=false;pendingFirstColor=0;pendingFrameVideo.reset();
                        }
                        if (outlierOn) takeEnd = FrameMetrics::now();
                        if (frameTimeline) {
                            if (part.first && !gpuTimer.open()) {
                                gpuTimer.begin(++timelineGpuSerial);
                                timelineGpuId = gpuTimer.open() ? timelineGpuSerial : 0;
                            }
                            if (part.last) timelineProducer = part.diagnostics;
                        }
                        const auto renderStart = FrameMetrics::now();
                        setRenderSamplePhase(RenderSamplePhase::other);sampler.beginRender();
                        preview->render(previewMeshes,part);
                        sampler.endRender();
                        if (outlierOn) renderEnd = FrameMetrics::now();
                        pendingFrameRenderMs+=FrameMetrics::ms(renderStart);
                        pendingFrameMeshes+=previewMeshes.size();
                        for(const auto& mesh:previewMeshes) {
                            pendingSimpleSubmissions+=!mesh.vertices.empty();
                            if(mesh.video && !pendingFrameVideo)pendingFrameVideo=mesh.video;
                            if(mesh.colorTexture && !pendingFrameColor) {
                                pendingFrameColor=true;pendingFirstColor=mesh.textureId;
                            }
                        }
                        frameRendered=part.last;
                        frameRenderMs=pendingFrameRenderMs;
                        frameWorld=preview->worldPresented();
                        if(frameRendered) {
                        if(shadowCaptureActive) {
                            const auto completedCapture=shadowCaptureActive;
                            shadowCaptureActive=0;
                            const auto path=rendererTrace/(L"inspection-"+std::to_wstring(completedCapture)+L".bmp");
                            const bool saved=preview->trySaveShadowCapture(path);
                            std::printf("[ShadowCapture] %s=%u worldPresented=%u screenshot=%s\n",
                                saved?"saved":"failed",completedCapture,unsigned(preview->worldPresented()),path.string().c_str());
                            const auto title=L"The Darkness - Shadow capture "+std::to_wstring(completedCapture)+
                                (saved?L"/2 saved":L"/2 screenshot failed; see log");
                            SetWindowTextW(window,title.c_str());
                        }
                        if(preview->worldPresented() && !previewFrame.empty() && worldCaptureCount<4 && GetTickCount64()>=nextWorldCapture) {
                            ++worldCaptureCount;nextWorldCapture=GetTickCount64()+5000;
                            const auto path=previewFrame.parent_path()/(previewFrame.stem().wstring()+L"-world-"+std::to_wstring(worldCaptureCount)+L".bmp");
                            if(std::filesystem::exists(path))throw std::runtime_error("World capture path already exists");
                            preview->saveBmp(path);
                            std::printf("[EngineWorldPresent] Captured resolved original frontbuffer %u.\n",worldCaptureCount);
                        }
                        recordPreviewRender(pendingSimpleSubmissions);
                        if (pendingSimpleSubmissions && !savedPreview && !previewFrame.empty()) {
                            preview->saveBmp(previewFrame); savedPreview = true;
                            printf("[EnginePreview] Captured native frame containing %zu original mesh submissions.\n", pendingFrameMeshes);
                        }
                        if (pendingFrameVideo && pendingFrameVideo != lastCapturedVideo) {
                            lastCapturedVideo = pendingFrameVideo;
                            ++videoCaptureCount;
                            if (!previewFrame.empty() && (videoCaptureCount == 30 || videoCaptureCount == 90)) {
                                auto path = previewFrame.parent_path() / (previewFrame.stem().wstring() +
                                            L"-video-" + std::to_wstring(videoCaptureCount) + L".bmp");
                                if (std::filesystem::exists(path)) throw std::runtime_error("Video capture path already exists");
                                preview->saveBmp(path);
                                printf("[EnginePreview] Captured native video frame %u at original timestamp %.9f seconds.\n",
                                       videoCaptureCount, pendingFrameVideo->timestampSeconds);
                            }
                        }
                        if (pendingFrameColor && !previewFrame.empty() && colorCaptureCount < 4 && GetTickCount64() >= nextColorCapture) {
                            ++colorCaptureCount; nextColorCapture = GetTickCount64() + 5000;
                            auto path = previewFrame.parent_path() / (previewFrame.stem().wstring() +
                                        L"-color-" + std::to_wstring(colorCaptureCount) + L".bmp");
                            if (std::filesystem::exists(path)) throw std::runtime_error("Color capture path already exists");
                            preview->saveBmp(path);
                            printf("[EnginePreview] Captured native color frame %u containing %zu original meshes; first color texture=%u.\n",
                                   colorCaptureCount, pendingFrameMeshes, pendingFirstColor);
                        }
                        }
                    } else if (outlierOn) {
                        takeEnd = renderEnd = FrameMetrics::now();
                    }
                    if(!preview->frameInProgress() && inputCaptureAt && inputNow>=inputCaptureAt && !previewFrame.empty()) {
                        const auto path=previewFrame.parent_path()/(previewFrame.stem().wstring()+L"-input-"+std::to_wstring(captureInputCount)+L".bmp");
                        if(std::filesystem::exists(path))throw std::runtime_error("Input capture path already exists");
                        preview->saveBmp(path);inputCaptureAt=0;
                        std::printf("[InputTest] captured native frame after command %zu\n",captureInputCount);
                    }
                    if (preview->setPowerRing(nativeInput().powerRingView())) displayReuse.invalidate();
                    if(displayReuse.shouldCopy(preview->frameInProgress())) {
                        preview->copyToDisplay();displayCopied=true;
                    }
                    // End GPU timing before pacing: a timestamp issued after
                    // the frame-limiter sleep would count GPU idle time.
                    if (frameTimeline && gpuTimer.open() && !preview->frameInProgress()) gpuTimer.end();
                    if (outlierOn) postEnd = FrameMetrics::now();
                } catch (const std::exception& error) {
                    fprintf(stderr, "[EnginePreview] %s\n", error.what());
                    closeFrameTimeline();
                    StallProfiler::shutdown();
                    fflush(nullptr);
                    terminateNativeProcess(6);
                }
            }
            // Missing an engine frame must not consume another capped frame
            // slot. The bounded queue wait above already sleeps until ready.
            // Pace after render/capture/copy, immediately before submission.
            if(!preview || frameRendered) {
                try {
                    framePacer.wait();
                } catch (const std::exception& timerError) {
                    fprintf(stderr, "[Frame] Native frame timer failed: %s\n", timerError.what());
                    closeFrameTimeline();
                    StallProfiler::shutdown();
                    fflush(nullptr);
                    terminateNativeProcess(6);
                }
            }
            if (outlierOn) pacerEnd = FrameMetrics::now();
            if (frameRendered) performance.rendered();
            const auto presentStart = outlierOn ? pacerEnd : FrameMetrics::now();
            const bool shouldPresent=!preview || displayCopied;
            const HRESULT presentStatus = shouldPresent ? display.Present(activeGraphics.verticalSync ? 1 : 0) : S_FALSE;
            // Occlusion and other statuses keep the regular retry path active.
            // Only an accepted copy can arm the unchanged-image fast path.
            if(shouldPresent)displayReuse.presented(presentStatus);
            else if(preview && !preview->frameInProgress())++unchangedDisplaySkips;
            const auto presentEnd = FrameMetrics::now();
            // A logical frame may span multiple queue polls and streamed parts.
            // Include all of that time, pacing and the existing Present call.
            if (frameRendered || !preview) { StallProfiler::frameBoundary("display"); ++timelineStallSerial; }
            if(shouldPresent)
                performance.present(presentStatus, std::chrono::duration<double,std::milli>(presentEnd-presentStart).count());
            const bool isAccepted = shouldPresent && frameRendered && presentStatus == S_OK;
            if(isAccepted) {
                RecompLauncher::framePresented();
                performance.frame(frameWorld,frameRenderMs,presentEnd);
            }
            if (activeGraphics.showFps && preview) {
                const bool updated = isAccepted ? fpsCounter.onFrame(presentEnd) : fpsCounter.onTick(presentEnd);
                if (updated) {
                    preview->setFpsOverlayText(fpsCounter.text());
                    displayReuse.invalidate();
                }
            }
            if (outlierOn) {
                FrameOutlierTrace::LoopStages stages;
                stages.pump = FrameMetrics::ms(loopTop, afterPump);
                stages.take = FrameMetrics::ms(afterPump, takeEnd);
                stages.render = FrameMetrics::ms(takeEnd, renderEnd);
                stages.post = FrameMetrics::ms(renderEnd, postEnd);
                stages.pacer = FrameMetrics::ms(postEnd, pacerEnd);
                stages.present = shouldPresent ? FrameMetrics::ms(presentStart, presentEnd) : 0;
                FrameOutlierTrace::Report outlierReport;
                if(shouldPresent)outlierReport=outlier.onPresent(presentEnd, presentStatus, stages, isAccepted, frameWorld);
                else outlier.onUnpresentedLoop(presentEnd,stages);
                // Match the outlier's accepted-Present boundaries. A rejected
                // Present or a loop without one contributes to the next gap.
                DarkRecomp::RenderWorkCounters frameWork;
                if (isAccepted && preview) {
                    const auto current = preview->workCounters();
                    if (outlierReport.shouldLog || frameTimeline)
                        frameWork = current.since(previousWork);
                    previousWork = current;
                }
                if (outlierReport.shouldLog) {
                    std::fprintf(stderr, "[FrameOutlier] elapsedMs=%.3f serial=%u intervalMs=%.3f loops=%u miss=%u world=%u presentOk=%u occluded=%u failed=%u other=%u pumpSum=%.3f pumpMax=%.3f takeSum=%.3f takeMax=%.3f renderSum=%.3f renderMax=%.3f postSum=%.3f postMax=%.3f pacerSum=%.3f pacerMax=%.3f presentSum=%.3f presentMax=%.3f tailSum=%.3f tailMax=%.3f residualMs=%.3f emitted=%u suppressed=%u elapsedNotCpu=1\n",
                        outlierReport.runElapsedMs, outlierReport.serial, outlierReport.intervalMs, outlierReport.loops, outlierReport.miss, outlierReport.world ? 1u : 0u,
                        outlierReport.presentOk, outlierReport.presentOccluded, outlierReport.presentFailed, outlierReport.presentOther,
                        outlierReport.sum[FrameOutlierTrace::Pump], outlierReport.max[FrameOutlierTrace::Pump],
                        outlierReport.sum[FrameOutlierTrace::Take], outlierReport.max[FrameOutlierTrace::Take],
                        outlierReport.sum[FrameOutlierTrace::Render], outlierReport.max[FrameOutlierTrace::Render],
                        outlierReport.sum[FrameOutlierTrace::Post], outlierReport.max[FrameOutlierTrace::Post],
                        outlierReport.sum[FrameOutlierTrace::Pacer], outlierReport.max[FrameOutlierTrace::Pacer],
                        outlierReport.sum[FrameOutlierTrace::Present], outlierReport.max[FrameOutlierTrace::Present],
                        outlierReport.sum[FrameOutlierTrace::Tail], outlierReport.max[FrameOutlierTrace::Tail],
                        outlierReport.residualMs, outlierReport.emitted, outlierReport.suppressed);
                    if (preview) {
                        const auto& w = frameWork;
                        std::fprintf(stderr, "[FrameRenderWork] serial=%u draws=%llu imageUploads=%llu imageMs=%.3f "
                            "preloadUploads=%llu preloadMs=%.3f geometryMs=%.3f transientMs=%.3f surfaceMs=%.3f decodeMs=%.3f "
                            "newVS=%llu vsCreateMs=%.3f vsCompiles=%llu vsCompileMs=%.3f\n",
                            outlierReport.serial, (unsigned long long)w.draws, (unsigned long long)w.imageUploads, w.imageUploadMs,
                            (unsigned long long)w.preloadUploads, w.preloadMs, w.geometryUploadMs, w.transientUploadMs,
                            w.surfaceMs, w.decodeMs, (unsigned long long)w.vertexShaders, w.vertexShaderCreateMs,
                            (unsigned long long)w.vertexShaderCompiles, w.vertexShaderCompileMs);
                    }
                }
                if (frameTimeline && isAccepted && preview) {
                    const auto host = DarkRecomp::FrameTimeline::HostSample::take();
                    const auto io = FrameIoCounters::snapshot();
                    if (timelineHaveBaseline && outlierReport.serial > 1) {
                        using O = FrameOutlierTrace;
                        DarkRecomp::FrameTimeline::Row row;
                        row.frame = outlierReport.serial;
                        row.gpuId = timelineGpuId;
                        row.stallSerial = StallProfiler::enabled() ? timelineStallSerial : 0;
                        row.tMs = FrameMetrics::ms(frameTimeline->origin(), presentEnd);
                        row.intervalMs = outlierReport.intervalMs;
                        row.targetFps = activeGraphics.frameRateLimit;
                        row.vsync = activeGraphics.verticalSync;
                        row.world = frameWorld;
                        row.report = timelineReportPending;
                        row.loops = outlierReport.loops;
                        row.presentNotOk = outlierReport.presentOccluded + outlierReport.presentFailed + outlierReport.presentOther;
                        row.markers = timelineMarkers;
                        row.pumpMs = outlierReport.sum[O::Pump]; row.takeMs = outlierReport.sum[O::Take];
                        row.takeMaxMs = outlierReport.max[O::Take];
                        row.renderMs = outlierReport.sum[O::Render]; row.postMs = outlierReport.sum[O::Post];
                        row.pacerMs = outlierReport.sum[O::Pacer]; row.presentMs = outlierReport.sum[O::Present];
                        row.tailMs = outlierReport.sum[O::Tail]; row.residualMs = outlierReport.residualMs;
                        if (host.valid && timelineHost.valid) {
                            row.displayCpuMs = double(host.displayCpu100ns - timelineHost.displayCpu100ns) / 1e4;
                            row.processCpuMs = double(host.processCpu100ns - timelineHost.processCpu100ns) / 1e4;
                            row.pageFaults = uint32_t(uint32_t(host.pageFaults) - uint32_t(timelineHost.pageFaults));
                        }
                        if (timelineProducer) {
                            const auto& p = *timelineProducer;
                            const int64_t presentNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                presentEnd.time_since_epoch()).count();
                            row.engineFrame = int64_t(p.logicalFrame);
                            row.engineWallMs = p.producerWallNs >= 0 ? double(p.producerWallNs) / 1e6 : -1;
                            row.engineCpuMs = p.producerCpuNs >= 0 ? double(p.producerCpuNs) / 1e6 : -1;
                            row.enginePublishWaitMs = double(p.publishWaitNs) / 1e6;
                            if (!p.mixedProducerThreads && p.producerReadyNs >= frameTimeline->originSteadyNs())
                                row.engineReadyMs = double(p.producerReadyNs - frameTimeline->originSteadyNs()) / 1e6;
                            row.engineBoundaryMs = double(p.producerBoundaryNs - frameTimeline->originSteadyNs()) / 1e6;
                            row.engineLatencyMs = double(presentNs - p.producerBoundaryNs) / 1e6;
                            row.engineParts = p.parts; row.engineCommands = p.commands; row.engineWorldDraws = p.worldCommands();
                        }
                        row.ioReads = io.reads - timelineIo.reads; row.ioBytes = io.bytes - timelineIo.bytes;
                        row.ioMs = double(io.nanoseconds - timelineIo.nanoseconds) / 1e6;
                        row.engineIoMs = double(io.engineNanoseconds - timelineIo.engineNanoseconds) / 1e6;
                        row.work = frameWork;
                        frameTimeline->append(std::move(row));
                        timelineMarkers = 0; timelineReportPending = false;
                    }
                    timelineHost = host; timelineIo = io; timelineHaveBaseline = true;
                    timelineProducer.reset(); timelineGpuId = 0;
                }
            }
            if (frameTimeline)
                gpuTimer.poll([&](const DarkRecomp::GpuFrameTimer::Result& result) {
                    frameTimeline->gpuResult(result.id, result.gpuMs, result.idleBeforeMs);
                });
            double measuredFps = 0;
            if (performance.report(measuredFps)) {
                StallProfiler::Scope stallReport(StallProfiler::Section::Other, "native performance report");
                timelineReportPending = true;
                // A live 150s run showed a metronomic ~73ms tail hitch on the
                // first accepted frame after each 5s report. Time each step
                // and log only hitch-sized totals; steady runs stay quiet.
                // Clock reads are gated on the hitch trace (normal launchers).
                const auto reportStart = outlierOn ? FrameMetrics::now() : FrameMetrics::Clock::time_point{};
                mouse.setFrameRate(measuredFps);
                const auto afterFps = outlierOn ? FrameMetrics::now() : FrameMetrics::Clock::time_point{};
                if(preview)preview->printPerformance();
                if(preview)std::printf("[DisplayReuse] unchangedSkips=%llu\n",unchangedDisplaySkips);
                if(preview) {
                    const auto preloads=previewTexturePreloadCounters();
                    std::printf("[TexturePreload] queued=%llu taken=%llu expired=%llu overflow=%llu pending=%zu prepared=%llu sourceMiB=%.2f elapsedMs=%.3f maxLoopMs=%.3f failures=%llu budgetMiB=4 stopAfterMs=1 maxCandidates=64\n",
                        preloads.queued,preloads.taken,preloads.expired,preloads.overflow,preloads.pending,
                        texturePreloadPrepared,double(texturePreloadBytes)/(1024*1024),texturePreloadMs,
                        texturePreloadMaxMs,texturePreloadFailures);
                    texturePreloadMs=texturePreloadMaxMs=0;
                }
                const auto afterPreview = outlierOn ? FrameMetrics::now() : FrameMetrics::Clock::time_point{};
                printEngineCpuPerformance();
                const auto afterEngine = outlierOn ? FrameMetrics::now() : FrameMetrics::Clock::time_point{};
                printSceneWorkCounters();
                const auto afterScene = outlierOn ? FrameMetrics::now() : FrameMetrics::Clock::time_point{};
                performance.threadCpu(guest.native_handle());
                const auto afterThread = outlierOn ? FrameMetrics::now() : FrameMetrics::Clock::time_point{};
                printAudioHealth();
                const auto afterAudio = outlierOn ? FrameMetrics::now() : FrameMetrics::Clock::time_point{};
                sampler.report();
                // Flush the 64KB log buffers here so no hot thread ever pays
                // disk latency per write; steady-state logging stays memcpy.
                fflush(nullptr);
                if (outlierOn) {
                    const double totalMs = FrameMetrics::ms(reportStart, FrameMetrics::now());
                    if (totalMs > 10.0)
                        std::fprintf(stderr, "[ReportCost] totalMs=%.3f fps=%.3f preview=%.3f engine=%.3f scene=%.3f threadCpu=%.3f audio=%.3f\n",
                            totalMs, FrameMetrics::ms(reportStart, afterFps), FrameMetrics::ms(afterFps, afterPreview),
                            FrameMetrics::ms(afterPreview, afterEngine), FrameMetrics::ms(afterEngine, afterScene),
                            FrameMetrics::ms(afterScene, afterThread), FrameMetrics::ms(afterThread, afterAudio));
                }
            }
            if (FAILED(presentStatus)) {
                fprintf(stderr, "[Frame] Native Present failed: 0x%08X\n", unsigned(presentStatus));
                // The guest still owns live threads. Match the diagnostic
                // deadline's process teardown rather than unwinding past them.
                closeFrameTimeline();
                StallProfiler::shutdown();
                fflush(nullptr);
                terminateNativeProcess(6);
            }
            if(preview && !preview->frameInProgress()) {
                // Upload immutable authored images while the engine is still
                // loading/showing its prior frame. This optional work never
                // refuses a draw or consumes guest memory. Stop after 4 MiB or
                // 1 ms and inspect at most 64 weak entries. The first image may
                // exceed either limit: a device call cannot be preempted, and
                // large textures must still make progress. Existing hitch
                // tracing accounts for this work in the loop's tail stage.
                const auto preloadStart=FrameMetrics::now();
                size_t preloadBytes=0;bool attempted=false;
                for(unsigned candidate=0;candidate<64;++candidate) {
                    std::shared_ptr<const DarkRecomp::ColorImage> image;
                    if(!takePreviewTexturePreload(image))break;
                    if(image) {
                        attempted=true;
                        size_t prepared = 0;
                        try {
                            prepared = preview->preloadImage(image);
                            if(prepared) {
                                ++texturePreloadPrepared;texturePreloadBytes+=prepared;
                            }
                        } catch(const std::exception& preloadError) {
                            if(++texturePreloadFailures<=4)
                                std::fprintf(stderr,"[TexturePreload] optional upload failed: %s\n",preloadError.what());
                        }
                        // Failed attempts still count. A device may reject
                        // the compact format and accept a larger RGBA upload.
                        preloadBytes += prepared ? prepared : image->bytes();
                    }
                    if(preloadBytes>=4*1024*1024 || FrameMetrics::ms(preloadStart)>=1.0)break;
                }
                if(attempted) {
                    const auto elapsed=FrameMetrics::ms(preloadStart);
                    texturePreloadMs+=elapsed;texturePreloadMaxMs=(std::max)(texturePreloadMaxMs,elapsed);
                }
            }
        }
        setPreviewFrameBackpressure(false);
        if(preview)preview->stopTextureMods();
        timerResolution.stop();
        testQuitReader.stop();
        testInputReader.stop();
        if (!testQuitPath.empty())
            std::puts("[InputTest] diagnostic file workers stopped and joined.");
        sampler.stop();
        developerTools.close();
        achievements.close();
        endKeyboardMenu();
        mouse.release();
        nativeInput().attachWindow(nullptr);
        RecompLauncher::stop();
        nativeInput().shutdownControllers();
        printAudioHealth();
        closeFrameTimeline();
        // The original game workers still own the address space. Closing the
        // native window must also end an interactive run with no deadline,
        // without waiting forever for the original main loop to return.
        finishAudioEvidence();
        StallProfiler::shutdown();
        fflush(nullptr);
        terminateNativeProcess(0);
    } catch (const NativeStartupCanceled& canceled) {
        setNativeDisplayContext(nullptr);
        nativeInput().attachWindow(nullptr);
        std::fprintf(stderr,"[Startup] canceled before guest execution; renderer resources/window released; reason=%s exit=%d.\n",
            canceled.reason, canceled.exitCode);
        StallProfiler::shutdown();
        fflush(nullptr);
        return canceled.exitCode;
    } catch (const std::exception& error) {
        fprintf(stderr, "[ERROR] %s\n", error.what());
        if (argc == 1 || (argc == 2 && setup)) MessageBoxA(nullptr, error.what(), "DarkRecomp", MB_OK | MB_ICONERROR);
        StallProfiler::shutdown();
        return 1;
    }
}
