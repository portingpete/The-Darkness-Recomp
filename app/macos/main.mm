#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#include "runtime/native/runtime.h"
#include "runtime/native/recomp_launcher.h"
#include "runtime/native/frame_integrity.h"
#include "runtime/native/render_frame_witness.h"
#include "runtime/native/observer_cpu_diagnostic.h"
#include "runtime/native/main_world_cpu_diagnostic.h"
#include "runtime/native/guest_thread_dispatch_trace.h"
#include "runtime/native/application_thread_qos.h"
#include "runtime/native/input.h"
#include "runtime/native/audio_driver.h"
#include "runtime/native/developer_tools.h"
#include "runtime/native/display_mode.h"
#include "runtime/native/draw_distance.h"
#include "runtime/native/fov_settings.h"
#include "runtime/native/keyboard_menu.h"
#include "runtime/native/menu_pointer.h"
#include "runtime/native/movement_settings.h"
#include "runtime/native/storage.h"
#include "runtime/native/video_settings_menu.h"
#include "renderer/engine/render_trace.h"
#include "renderer/engine/scene_work.h"
#include "renderer/engine/engine_performance.h"
#include "renderer/engine/world_mesh.h"
#include "renderer/metal/engine_preview_metal.h"
#include "renderer/metal/presentation_layout.h"
#include "platform/macos/main_thread_policy.h"
#include "display_options.h"
#include "app/windows/display_settings.h"
#include "app/windows/keyboard_settings.h"
#include "app/windows/mouse_settings.h"
#include "app/windows/mouse_capture_policy.h"
#include <atomic>
#include <algorithm>
#include <charconv>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <strings.h>
#include <thread>
#include <unistd.h>
#include "frame_metrics.h"

#if DARK_PGO_BUILD_INSTRUMENTED
// The controller stays uninstrumented; its ordinary _Exit shutdown skips
// LLVM's atexit writer. Forward declaration is part of the profiling runtime ABI.
extern "C" int __llvm_profile_write_file(void);
#endif

using namespace DarkRecomp;
using namespace DarkRecomp::Native;
namespace {
std::atomic<bool> quitRequested{false};
std::atomic<bool> captureRequested{false};
bool captured = false;
bool applicationFocused = false;
HWND inputWindow = nullptr;
NativeMouseCapturePolicy capturePolicy;
double mouseRemainderX = 0, mouseRemainderY = 0;

bool mouseProbeEnabled() {
    static const bool enabled = [] {
        const char *value = std::getenv("DARK_MAC_MOUSE_PROBE");
        return value && value[0] == '1' && value[1] == '\0';
    }();
    return enabled;
}
bool mouseMotionEvent(NSEventType type) {
    return type == NSEventTypeMouseMoved || type == NSEventTypeLeftMouseDragged ||
           type == NSEventTypeRightMouseDragged || type == NSEventTypeOtherMouseDragged;
}
void probeMouseEvent(NSEvent *event, bool routed) {
    if (!mouseProbeEnabled())
        return;
    const auto type = event.type;
    if (!mouseMotionEvent(type) && type != NSEventTypeLeftMouseDown && type != NSEventTypeLeftMouseUp &&
        type != NSEventTypeRightMouseDown && type != NSEventTypeRightMouseUp &&
        type != NSEventTypeOtherMouseDown && type != NSEventTypeOtherMouseUp &&
        type != NSEventTypeScrollWheel)
        return;
    static uint64_t incoming = 0, routedEvents = 0, nextReport = 0;
    ++incoming;
    if (routed)
        ++routedEvents;
    const auto now = GetTickCount64();
    if (incoming > 160 && now < nextReport)
        return;
    nextReport = now + 1000;
    const bool deltaEvent = mouseMotionEvent(type) || type == NSEventTypeScrollWheel;
    CGEventRef cg = event.CGEvent;
    const auto location = cg ? CGEventGetLocation(cg) : CGPointZero;
    const auto counters = nativeInput().counters();
    std::printf("[MacMouseProbe] incoming=%llu routed=%llu accepted=%llu type=%lu ownWindow=%u "
                "nilWindow=%u route=%u captured=%u focused=%u mouseLook=%u "
                "delta=%.4f,%.4f cgDelta=%lld,%lld cgPosition=%.2f,%.2f remainder=%.4f,%.4f\n",
                static_cast<unsigned long long>(incoming), static_cast<unsigned long long>(routedEvents),
                static_cast<unsigned long long>(counters.mouseEvents), static_cast<unsigned long>(type),
                unsigned((__bridge void *)event.window == inputWindow), unsigned(event.window == nil),
                unsigned(routed), unsigned(captured), unsigned(applicationFocused),
                unsigned(nativeInput().mouseLookEnabled()), deltaEvent ? event.deltaX : 0.0,
                deltaEvent ? event.deltaY : 0.0,
                static_cast<long long>(cg ? CGEventGetIntegerValueField(cg, kCGMouseEventDeltaX) : 0),
                static_cast<long long>(cg ? CGEventGetIntegerValueField(cg, kCGMouseEventDeltaY) : 0),
                location.x, location.y, mouseRemainderX, mouseRemainderY);
    std::fflush(stdout);
}

void releaseMouse() {
    if (!captured)
        return;
    CGAssociateMouseAndMouseCursorPosition(true);
    [NSCursor unhide];
    captured = false;
    nativeInput().setMouseLookEnabled(false);
    mouseRemainderX = mouseRemainderY = 0;
}
bool captureMouse(bool waitForClient = false) {
    if (!applicationFocused || guestMenuPointerActive())
        return false;
    if (!captured) {
        if (CGAssociateMouseAndMouseCursorPosition(false) != kCGErrorSuccess)
            return false;
        [NSCursor hide];
        captured = true;
    }
    capturePolicy.cancel();
    nativeInput().setMouseLookEnabled(!waitForClient, waitForClient);
    mouseRemainderX = mouseRemainderY = 0;
    std::printf("[MouseCapture] captured=1 waitingForClient=%u\n", unsigned(waitForClient));
    return true;
}
void synchronizeCapture() {
    const bool loadAccepted = nativeInput().takeGameplayMouseCaptureRequest();
    const bool keyboardMouse = nativeInput().promptSource() == PromptInputSource::KeyboardMouse;
    const bool alreadyCaptured = captured;
    const auto action =
        capturePolicy.update(guestMenuPointerActive(), !nativeInput().guestMenuAllowsPointer(),
                             applicationFocused, keyboardMouse, loadAccepted);
    if (action == NativeMouseCapturePolicy::Action::Release)
        releaseMouse();
    else if (action == NativeMouseCapturePolicy::Action::Capture && !captured)
        captureMouse(loadAccepted);
    if (loadAccepted && alreadyCaptured && captured && applicationFocused && keyboardMouse)
        nativeInput().setMouseLookEnabled(false, true);
}
void focus(bool focused) {
    applicationFocused = focused;
    nativeInput().windowMessage(inputWindow, WM_ACTIVATEAPP, focused, 0);
    nativeInput().windowMessage(inputWindow, focused ? WM_SETFOCUS : WM_KILLFOCUS, 0, 0);
    if (!focused) {
        capturePolicy.suspend();
        releaseMouse();
    }
}
unsigned virtualKey(NSEvent *event) {
    switch (event.keyCode) {
    case 36:
    case 76:
        return VK_RETURN;
    case 48:
        return VK_TAB;
    case 49:
        return VK_SPACE;
    case 51:
        return VK_BACK;
    case 53:
        return VK_ESCAPE;
    case 115:
        return VK_HOME;
    case 119:
        return VK_END;
    case 116:
        return VK_PRIOR;
    case 121:
        return VK_NEXT;
    case 117:
        return VK_DELETE;
    case 123:
        return VK_LEFT;
    case 124:
        return VK_RIGHT;
    case 125:
        return VK_DOWN;
    case 126:
        return VK_UP;
    case 122:
        return VK_F1;
    case 120:
        return VK_F2;
    case 99:
        return VK_F1 + 2;
    case 118:
        return VK_F4;
    case 96:
        return VK_F5;
    case 97:
        return VK_F6;
    case 98:
        return VK_F1 + 6;
    case 100:
        return VK_F8;
    case 101:
        return VK_F1 + 8;
    case 109:
        return VK_F1 + 9;
    case 103:
        return VK_F1 + 10;
    case 111:
        return VK_F1 + 11;
    case 24:
        return 0xbb; // OEM plus
    case 27:
        return 0xbd;
    case 33:
        return 0xdb;
    case 30:
        return 0xdd;
    case 42:
        return 0xdc;
    case 41:
        return 0xba;
    case 39:
        return 0xde;
    case 43:
        return 0xbc;
    case 47:
        return 0xbe;
    case 44:
        return 0xbf;
    case 50:
        return 0xc0;
    default:
        break;
    }
    NSString *text = event.charactersIgnoringModifiers.uppercaseString;
    if (text.length == 1) {
        const unichar c = [text characterAtIndex:0];
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
            return c;
    }
    return 0;
}
void inputEvent(NSEvent *event, NSView *view) {
    const auto type = event.type;
    if (type == NSEventTypeKeyDown || type == NSEventTypeKeyUp) {
        // AppKit owns Command shortcuts, including Command-Q and fullscreen.
        if (type == NSEventTypeKeyDown && (event.modifierFlags & NSEventModifierFlagCommand))
            return;
        const unsigned key = virtualKey(event);
        if (key == VK_F8 && type == NSEventTypeKeyDown && !event.isARepeat) {
            captureRequested = true;
            return;
        }
        if (key == VK_F2 && type == NSEventTypeKeyDown && !event.isARepeat) {
            capturePolicy.cancel();
            if (captured)
                releaseMouse();
            else
                captureMouse();
            return;
        }
        if (key)
            nativeInput().windowMessage(inputWindow, type == NSEventTypeKeyDown ? WM_KEYDOWN : WM_KEYUP, key,
                                        (event.isARepeat ? (LPARAM(1) << 30) : 0));
        if (key == VK_ESCAPE && type == NSEventTypeKeyDown && !event.isARepeat && captured) {
            capturePolicy.cancel();
            releaseMouse();
        }
    } else if (type == NSEventTypeFlagsChanged) {
        const struct {
            NSEventModifierFlags flag;
            unsigned key;
        } modifiers[]{{NSEventModifierFlagShift, VK_SHIFT},
                      {NSEventModifierFlagControl, VK_CONTROL},
                      {NSEventModifierFlagOption, VK_MENU}};
        for (const auto &modifier : modifiers)
            nativeInput().windowMessage(
                inputWindow, event.modifierFlags & modifier.flag ? WM_KEYDOWN : WM_KEYUP, modifier.key, 0);
    } else if (type == NSEventTypeMouseMoved || type == NSEventTypeLeftMouseDragged ||
               type == NSEventTypeRightMouseDragged || type == NSEventTypeOtherMouseDragged ||
               type == NSEventTypeLeftMouseDown || type == NSEventTypeLeftMouseUp ||
               type == NSEventTypeRightMouseDown || type == NSEventTypeRightMouseUp ||
               type == NSEventTypeOtherMouseDown || type == NSEventTypeOtherMouseUp) {
        if (captured && applicationFocused && mouseMotionEvent(type)) {
            mouseRemainderX += event.deltaX;
            mouseRemainderY += event.deltaY;
            const LONG dx = LONG(std::trunc(mouseRemainderX)), dy = LONG(std::trunc(mouseRemainderY));
            mouseRemainderX -= dx;
            mouseRemainderY -= dy;
            nativeInput().mouseMotion(dx, dy);
        }
        // Cocoa can deliver captured relative motion without an associated
        // window. Its location is then in screen coordinates, so only the
        // relative delta belongs to the game; it is not a menu cursor update.
        if (event.window != view.window)
            return;
        NSPoint point = [view convertPoint:event.locationInWindow fromView:nil];
        const auto bounds = view.bounds;
        point.x -= NSMinX(bounds);
        point.y = view.isFlipped ? point.y - NSMinY(bounds) : NSMaxY(bounds) - point.y;
        const auto backing = [view convertSizeToBacking:NSMakeSize(point.x, point.y)];
        const LPARAM position =
            LPARAM(uint16_t(int(backing.width))) | (LPARAM(uint16_t(int(backing.height))) << 16);
        nativeInput().windowMessage(inputWindow, WM_MOUSEMOVE, 0, position);
        if (type == NSEventTypeLeftMouseDown && !captured && !guestMenuPointerActive() && captureMouse())
            return; // Acquiring the mouse must not fire a weapon.
        unsigned message = 0;
        WPARAM detail = 0;
        switch (type) {
        case NSEventTypeLeftMouseDown:
            message = WM_LBUTTONDOWN;
            break;
        case NSEventTypeLeftMouseUp:
            message = WM_LBUTTONUP;
            break;
        case NSEventTypeRightMouseDown:
            message = WM_RBUTTONDOWN;
            break;
        case NSEventTypeRightMouseUp:
            message = WM_RBUTTONUP;
            break;
        case NSEventTypeOtherMouseDown:
        case NSEventTypeOtherMouseUp:
            if (event.buttonNumber == 2)
                message = type == NSEventTypeOtherMouseDown ? WM_MBUTTONDOWN : WM_MBUTTONUP;
            else {
                message = type == NSEventTypeOtherMouseDown ? WM_XBUTTONDOWN : WM_XBUTTONUP;
                detail = WPARAM(event.buttonNumber == 3 ? 1 : 2) << 16;
            }
            break;
        default:
            break;
        }
        if (message)
            nativeInput().windowMessage(inputWindow, message, detail, position);
    } else if (type == NSEventTypeScrollWheel) {
        const double scale = event.hasPreciseScrollingDeltas ? 12.0 : 120.0;
        const int delta = std::clamp(int(std::lround(event.scrollingDeltaY * scale)), -32768, 32767);
        nativeInput().windowMessage(inputWindow, WM_MOUSEWHEEL, WPARAM(uint16_t(delta)) << 16, 0);
    }
}
void pump(NSView *view) {
    for (unsigned count = 0; count < 256; ++count) {
        NSEvent *event = [NSApp nextEventMatchingMask:NSEventMaskAny
                                            untilDate:[NSDate distantPast]
                                               inMode:NSDefaultRunLoopMode
                                              dequeue:YES];
        if (!event)
            break;
        const bool capturedMotion = captured && applicationFocused && event.window == nil &&
                                    mouseMotionEvent(event.type);
        const bool routed = view && (event.window == view.window || capturedMotion);
        if (routed)
            inputEvent(event, view);
        probeMouseEvent(event, routed);
        // Native input already owns ordinary Escape for the game window.
        // AppKit's default cancel action would also leave native fullscreen.
        const bool gameEscape = routed && event.window && event.window == view.window &&
                                (event.type == NSEventTypeKeyDown || event.type == NSEventTypeKeyUp) &&
                                !(event.modifierFlags & NSEventModifierFlagCommand) &&
                                virtualKey(event) == VK_ESCAPE;
        if (!gameEscape)
            [NSApp sendEvent:event];
    }
    [NSApp updateWindows];
}

struct Options {
    std::filesystem::path game, userData, screenshot, trace, performanceLog;
    std::string testMission;
    unsigned timeout = 0, width = 1280, height = 720, renderHeight = 720, fps = 60;
    unsigned anisotropy = 0; // No override; retain the loaded graphics setting.
    bool smoke = false, mute = false, fullscreen = false, testStart = false, skipIntros = false;
    bool fpsOverride = false, renderHeightOverride = false, fullscreenOverride = false;
    bool dimensionsOverride = false;
    bool profileCpu = false;
};
unsigned unsignedArgument(const char *text, unsigned maximum = 16384) {
    unsigned value = 0;
    const auto end = text + std::strlen(text);
    const auto parsed = std::from_chars(text, end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end || value > maximum)
        throw std::runtime_error(std::string("Invalid numeric argument: ") + text);
    return value;
}
Options arguments(int argc, char **argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const auto value = [&]() -> const char * {
            if (++i >= argc)
                throw std::runtime_error("Missing value for " + arg);
            return argv[i];
        };
        if (arg == "--game-dir" || arg == "--game" || arg == "--rom") {
            const std::string_view input(value());
            if (input.empty() || input.starts_with("--"))
                throw std::runtime_error("Missing game path for " + arg);
            const auto path = std::filesystem::absolute(std::filesystem::path(input));
            const bool xex = ::strcasecmp(path.filename().c_str(), "default.xex") == 0;
            if (arg == "--rom" && !xex)
                throw std::runtime_error("--rom requires the extracted default.xex.");
            options.game = arg != "--game-dir" && xex ? path.parent_path() : path;
        } else if (arg == "--user-data-dir" || arg == "--build-dir") {
            const std::string_view input(value());
            if (input.empty() || input.starts_with("--"))
                throw std::runtime_error("Missing profile path for " + arg);
            options.userData = std::filesystem::path(input);
        }
        else if (arg == "--preview-frame")
            options.screenshot = value();
        else if (arg == "--trace-renderer")
            options.trace = value();
        else if (arg == "--performance-log")
            options.performanceLog = value();
        else if (arg == "--profile-engine")
            options.profileCpu = true;
        else if (arg == "--timeout-ms")
            options.timeout = unsignedArgument(value(), 3600000);
        else if (arg == "--width") {
            options.width = unsignedArgument(value());
            options.dimensionsOverride = true;
        } else if (arg == "--height") {
            options.height = unsignedArgument(value());
            options.dimensionsOverride = true;
        } else if (arg == "--render-height") {
            options.renderHeight = unsignedArgument(value(), 2160);
            options.renderHeightOverride = true;
        } else if (arg == "--fps") {
            options.fps = unsignedArgument(value(), 1000);
            options.fpsOverride = true;
        } else if (arg == "--anisotropy") {
            options.anisotropy = unsignedArgument(value(), 16);
            if (!validAnisotropyLevels(options.anisotropy))
                throw std::runtime_error("Anisotropy must be 1, 2, 4, 8 or 16; 1 preserves original filtering.");
        } else if (arg == "--renderer-smoke")
            options.smoke = true;
        else if (arg == "--mute")
            options.mute = true;
        else if (arg == "--fullscreen") {
            options.fullscreen = true;
            options.fullscreenOverride = true;
        } else if (arg == "--windowed") {
            options.fullscreen = false;
            options.fullscreenOverride = true;
        } else if (arg == "--test-start")
            options.testStart = true;
        else if (arg == "--test-mission") {
            options.testMission = value();
            if (options.testMission.empty())
                throw std::runtime_error("--test-mission requires an authored mission ID.");
        }
        else if (arg == "--test-skip-intros")
            options.skipIntros = true;
        else if (arg == "--console" || arg.starts_with("-psn_")) {
        } else if (arg == "--help") {
            std::puts("DarkRecomp (native Apple Silicon / Metal)\n"
                      "  --game-dir PATH       Original extracted Xbox 360 Darkness directory\n"
                      "  --game PATH           Extracted directory or its default.xex\n"
                      "  --rom FILE            Extracted default.xex\n"
                      "  --user-data-dir PATH  Settings, saves and application caches\n"
                      "  --build-dir PATH      Alias for --user-data-dir, overrides RECOMPLAUNCHER_DATA\n"
                      "  --windowed | --fullscreen; --width W --height H; --render-height H\n"
                      "  --fps N (0 uncapped); --mute; --timeout-ms N\n"
                      "  --anisotropy N (1 original filtering; 2, 4, 8 or 16 enhanced)\n"
                      "  --renderer-smoke; --preview-frame NEW.bmp; --trace-renderer NEW_DIR\n"
                      "  --performance-log NEW.jsonl; --profile-engine\n"
                      "  --test-start; --test-skip-intros\n"
                      "  --test-mission ID     Authored destination; requires explicit --user-data-dir\n"
                      "Command-Q quits. Control-Command-F toggles fullscreen. F8 saves a screenshot.\n");
            std::exit(0);
        } else
            throw std::runtime_error("Unknown option: " + arg + " (see --help)");
    }
    if (options.width < 320 || options.height < 180 || options.renderHeight < 180)
        throw std::runtime_error("Window must be at least 320x180 and render height 180..2160.");
    if (!options.testMission.empty()) {
        if (options.userData.empty())
            throw std::runtime_error("--test-mission requires an explicit isolated --user-data-dir.");
        if (options.testStart || options.smoke)
            throw std::runtime_error("--test-mission cannot be combined with --test-start or --renderer-smoke.");
        const auto missions = developerMissions();
        if (std::none_of(missions.begin(), missions.end(), [&](const auto &mission) {
                return mission.id == options.testMission;
            }))
            throw std::runtime_error("Unknown authored mission ID: " + options.testMission);
    }
    return options;
}

class DiagnosticMissionRequest {
public:
    explicit DiagnosticMissionRequest(std::string id) : id_(std::move(id)) {
        if (id_.empty()) return;
        // This enables the existing owned readiness snapshot without opening
        // a UI. Only the guest's original post-update boundary executes loads.
        polling_ = true;
        observing_ = true;
        setDeveloperToolsVisible(true);
        std::printf("[TestMission] waiting id=%s; isolated profile; mission loads may autosave.\n", id_.c_str());
    }
    ~DiagnosticMissionRequest() { stopPolling(); }
    void poll() {
        if (!observing_) return;
        const auto state = developerSnapshot();
        if (state.revision != lastRevision_) {
            lastRevision_ = state.revision;
            std::printf("[TestMission] id=%s canLoadMission=%u status=%s\n", id_.c_str(),
                        unsigned(state.canLoadMission), state.status.c_str());
        }
        if (!submitted_ && state.canLoadMission) {
            if (!requestDeveloperMission(id_))
                throw std::runtime_error("The authored diagnostic mission request was rejected.");
            submitted_ = true;
            // The pending request retains needsUpdate until it is consumed;
            // no persistent developer polling remains during measurements.
            stopPolling();
            std::printf("[TestMission] requested id=%s once at original engine readiness.\n", id_.c_str());
        } else if (submitted_ && state.status != "Mission load queued.") {
            observing_ = false;
        }
    }
    void finish(const char *reason) {
        if (id_.empty()) return;
        stopPolling();
        if (!submitted_)
            std::fprintf(stderr, "[TestMission] %s before mission readiness; id=%s was not submitted.\n", reason, id_.c_str());
        else if (observing_)
            std::fprintf(stderr, "[TestMission] %s while awaiting the original engine's request status; id=%s.\n", reason, id_.c_str());
    }
private:
    void stopPolling() {
        if (polling_) { setDeveloperToolsVisible(false); polling_ = false; }
    }
    std::string id_;
    bool polling_ = false, observing_ = false, submitted_ = false;
    uint64_t lastRevision_ = uint64_t(-1);
};

std::filesystem::path findGame(const Options &options, const char *executable) {
    if (!options.game.empty())
        return std::filesystem::absolute(options.game);
    for (const auto &start :
         {std::filesystem::weakly_canonical(executable).parent_path(), std::filesystem::current_path()}) {
        for (auto path = start; !path.empty();) {
            if (std::filesystem::is_regular_file(path / "Darkness/default.xex"))
                return path / "Darkness";
            const auto parent = path.parent_path();
            if (parent == path)
                break;
            path = parent;
        }
    }
    NSOpenPanel *panel = [NSOpenPanel openPanel];
    panel.canChooseDirectories = YES;
    panel.canChooseFiles = NO;
    panel.allowsMultipleSelection = NO;
    panel.message = @"Choose the extracted Darkness folder containing your original default.xex.";
    if ([panel runModal] != NSModalResponseOK)
        throw std::runtime_error("No game directory selected.");
    return panel.URL.fileSystemRepresentation;
}
SimpleMesh smokeQuad() {
    SimpleMesh mesh;
    mesh.projection = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    mesh.vertices = {{{-1, -1, 0.5f}, {0, 1}, {1, 0, 0, 1}},
                     {{1, -1, 0.5f}, {1, 1}, {1, 0, 0, 1}},
                     {{1, 1, 0.5f}, {1, 0}, {1, 0, 0, 1}},
                     {{-1, 1, 0.5f}, {0, 0}, {1, 0, 0, 1}}};
    mesh.indices = {0, 1, 2, 0, 2, 3};
    auto image = std::make_shared<AlphaImage>();
    image->width = image->height = 1;
    image->pixels = {255};
    mesh.texture = image;
    mesh.opaque = true;
    return mesh;
}
} // namespace

@interface DarkPresentationView : NSView {
    DarkRecomp::EnginePreviewMetal* _renderer;
}
- (void)attachRenderer:(DarkRecomp::EnginePreviewMetal*)renderer;
- (void)updatePresentation;
@end
@implementation DarkPresentationView
- (void)attachRenderer:(DarkRecomp::EnginePreviewMetal*)renderer {
    _renderer=renderer;
    [self updatePresentation];
}
- (void)updatePresentation {
    if(!_renderer)return;
    _renderer->layoutPresentation();
    const auto backing=[self convertSizeToBacking:self.bounds.size];
    DarkRecomp::Native::setMenuPointerDisplay(_renderer->renderWidth(),_renderer->renderHeight(),
        uint32_t(backing.width),uint32_t(backing.height),false);
}
- (void)layout {[super layout];[self updatePresentation];}
- (void)setFrameSize:(NSSize)size {[super setFrameSize:size];[self updatePresentation];}
- (void)viewDidMoveToWindow {[super viewDidMoveToWindow];[self updatePresentation];}
- (void)viewDidChangeBackingProperties {[super viewDidChangeBackingProperties];[self updatePresentation];}
@end

namespace {
class PresentationViewBinding {
    __strong DarkPresentationView* view_;
public:
    PresentationViewBinding(DarkPresentationView* view,EnginePreviewMetal& renderer):view_(view) {
        [view_ attachRenderer:&renderer];
    }
    ~PresentationViewBinding() {[view_ attachRenderer:nullptr];}
    PresentationViewBinding(const PresentationViewBinding&)=delete;
    PresentationViewBinding& operator=(const PresentationViewBinding&)=delete;
};
NSRect initialWindowContentRect(NSWindowStyleMask style,unsigned width,unsigned height) {
    NSRect requested=NSMakeRect(0,0,width,height);
    NSScreen* screen=NSScreen.mainScreen;
    if(!screen)return requested;
    const auto visible=screen.visibleFrame;
    const auto requestedFrame=[NSWindow frameRectForContentRect:requested styleMask:style];
    const auto fitted=Metal::fitWindowContentSize({double(width),double(height)},
        {visible.size.width,visible.size.height},
        {requestedFrame.size.width-width,requestedFrame.size.height-height});
    if(fitted.width<=0 || fitted.height<=0)throw std::runtime_error("No visible screen area for the game window.");
    auto frame=[NSWindow frameRectForContentRect:NSMakeRect(0,0,fitted.width,fitted.height) styleMask:style];
    frame.origin=NSMakePoint(NSMidX(visible)-frame.size.width/2,NSMidY(visible)-frame.size.height/2);
    return [NSWindow contentRectForFrameRect:frame styleMask:style];
}
} // namespace

@interface DarkApplicationDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate>
@end
@implementation DarkApplicationDelegate
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)sender {
    quitRequested = true;
    return NSTerminateCancel;
}
- (void)windowWillClose:(NSNotification *)notification {
    quitRequested = true;
}
- (void)windowDidBecomeKey:(NSNotification *)notification {
    focus(true);
}
- (void)windowDidResignKey:(NSNotification *)notification {
    focus(false);
}
- (void)applicationDidResignActive:(NSNotification *)notification {
    focus(false);
}
@end

int main(int argc, char **argv) {
    @autoreleasepool {
        const bool finderLaunch = argc == 1 && !isatty(STDOUT_FILENO);
        try {
            if (finderLaunch) {
                const auto logs = std::filesystem::path(NSHomeDirectory().fileSystemRepresentation) /
                                  "Library/Logs/DarkRecomp";
                std::filesystem::create_directories(logs);
                const auto log = logs / "runtime.log";
                std::freopen(log.c_str(), "w", stdout);
                std::freopen(log.c_str(), "a", stderr);
            }
            setvbuf(stdout, nullptr, _IOLBF, 0);
            setvbuf(stderr, nullptr, _IOLBF, 0);
            std::puts("[Build] DarkRecomp native macOS arm64 / Metal");
            Options options = arguments(argc, argv);
            // App policy only: standalone renderer fixtures keep their
            // default-off baseline. Preserve every explicit environment value.
            for (const char *policy : {"DARK_METAL_NATIVE_ALPHA_ALWAYS", "DARK_METAL_OPTIMIZE_TEXTURES",
                                       "DARK_METAL_RETAIN_DEPTH_COLOR",
                                       "DARK_MAC_BATCH_GUEST_READS", "DARK_MAC_GUEST_READ_SPAN_CACHE",
                                       "DARK_MAC_EXTRA_METADATA_LEASES", "DARK_MAC_STORED_DRAW_INTO",
                                       "DARK_MAC_FRAME_PRODUCER_QOS", "DARK_METAL_LOGICAL_BLOOM_DIRTY",
                                       "DARK_METAL_IN_ENCODER_STENCIL_CLEAR",
                                       "DARK_METAL_IN_ENCODER_PARTIAL_STENCIL_CLEAR",
                                       "DARK_MAC_CACHED_FULL_READ_WRAPPER",
                                       "DARK_METAL_COMPACT_FRAGMENT_BANK", "DARK_METAL_PRESENT_BLIT"}) {
                if (::setenv(policy, "1", 0) != 0)
                    throw std::runtime_error(std::string("Cannot set renderer default ") + policy + ": " +
                                             std::strerror(errno));
            }
            const char *contractDefault = "0";
            if (@available(macOS 15.0, *)) contractDefault = "1";
            if (::setenv("DARK_METAL_CONTRACT_OFF_HELPERS", contractDefault, 0) != 0)
                throw std::runtime_error(std::string("Cannot set renderer default DARK_METAL_CONTRACT_OFF_HELPERS: ") +
                                         std::strerror(errno));
            setFrameIntegrityCollectionEnabled(!options.performanceLog.empty());
            if (!RenderFrameWitness::configure(!options.performanceLog.empty()))
                throw std::runtime_error("Cannot configure original render frame evidence before guest startup");
            [NSApplication sharedApplication];
            [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
            DarkApplicationDelegate *delegate = [DarkApplicationDelegate new];
            NSApp.delegate = delegate;
            auto dataRoot = launcherUserDataDirectory(options.userData);
            if (dataRoot.empty())
                dataRoot = std::filesystem::path(NSHomeDirectory().fileSystemRepresentation) /
                           "Library/Application Support/DarkRecomp";
            if (!options.smoke) {
                std::filesystem::create_directories(dataRoot);
                const auto settingsPath = dataRoot / "DarkRecomp.settings.ini";
                auto settings = loadGraphicsSettings(settingsPath);
                std::error_code settingsStatusError;
                if (!std::filesystem::exists(settingsPath, settingsStatusError) && !settingsStatusError) {
                    // Mac-only fresh-profile defaults. Existing INIs and the
                    // explicit CLI overrides below remain authoritative.
                    settings.frameRateLimit = 120;
                    settings.renderHeight = 1440;
                }
                if (!options.fpsOverride)
                    options.fps = settings.frameRateLimit;
                if (!options.renderHeightOverride)
                    options.renderHeight = settings.renderHeight;
                if (!options.fullscreenOverride)
                    options.fullscreen = settings.fullscreen;
            }
            if (!options.screenshot.empty() && std::filesystem::exists(options.screenshot))
                throw std::runtime_error("Screenshot path already exists; choose a new path.");
            NSMenu *menuBar = [NSMenu new];
            NSMenuItem *appItem = [NSMenuItem new];
            [menuBar addItem:appItem];
            NSMenu *appMenu = [NSMenu new];
            [appMenu addItemWithTitle:@"Quit The Darkness Recomp"
                               action:@selector(terminate:)
                        keyEquivalent:@"q"];
            appItem.submenu = appMenu;
            NSMenuItem *viewItem = [NSMenuItem new];
            [menuBar addItem:viewItem];
            NSMenu *viewMenu = [[NSMenu alloc] initWithTitle:@"View"];
            NSMenuItem *fullscreen = [viewMenu addItemWithTitle:@"Toggle Fullscreen"
                                                         action:@selector(toggleFullScreen:)
                                                  keyEquivalent:@"f"];
            fullscreen.keyEquivalentModifierMask = NSEventModifierFlagCommand | NSEventModifierFlagControl;
            viewItem.submenu = viewMenu;
            NSApp.mainMenu = menuBar;
            const NSWindowStyleMask style=NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                          NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
            NSWindow *window = [[NSWindow alloc]
                initWithContentRect:initialWindowContentRect(style,options.width,options.height)
                          styleMask:style
                            backing:NSBackingStoreBuffered
                              defer:NO];
            window.title = @"The Darkness Recomp — Apple Silicon";
            window.minSize = NSMakeSize((std::min)(CGFloat(320),window.frame.size.width),
                                        (std::min)(CGFloat(180),window.frame.size.height));
            window.delegate = delegate;
            window.acceptsMouseMovedEvents = YES;
            window.releasedWhenClosed = NO;
            window.collectionBehavior = NSWindowCollectionBehaviorFullScreenPrimary;
            DarkPresentationView* view=[[DarkPresentationView alloc]
                initWithFrame:NSMakeRect(0,0,window.contentView.bounds.size.width,window.contentView.bounds.size.height)];
            view.autoresizingMask=NSViewWidthSizable | NSViewHeightSizable;
            window.contentView=view;
            [window makeKeyAndOrderFront:nil];
            [NSApp finishLaunching];
            [NSApp activateIgnoringOtherApps:YES];
            MacMainThreadPolicy::applyRequested();
            inputWindow = (__bridge void *)window;
            nativeInput().attachWindow(inputWindow);
            focus(true);
            if (options.fullscreen)
                [window toggleFullScreen:nil];
            // Fullscreen transitions are asynchronous. The owning screen is
            // already known, so use its full backing extent, not a transient
            // view size or visibleFrame with menu-bar/Dock space removed.
            NSScreen *screen = window.screen ?: NSScreen.mainScreen;
            const NSRect screenBacking = screen ? [screen convertRectToBacking:screen.frame] : NSZeroRect;
            const auto outputSize = MacOS::startupDisplaySize(
                {options.width, options.height}, options.fullscreen, options.dimensionsOverride,
                screenBacking.size.width, screenBacking.size.height, options.renderHeight);
            const auto renderSize = renderSizeForDisplay(outputSize, options.renderHeight);
            const uint32_t renderWidth = renderSize.width;
            options.renderHeight = renderSize.height;
            const uint32_t resolutionScale = nativeResolutionScale(renderSize);
            EnginePreviewMetal renderer((__bridge void *)view, renderWidth, options.renderHeight, resolutionScale,
                                        [&] { pump(view); }, options.smoke ? MetalDisplayPrecision::Compatibility8
                                                                          : MetalDisplayPrecision::Original10);
            PresentationViewBinding presentationBinding(view,renderer);
            if (options.smoke) {
                renderer.render({smokeQuad()});
                renderer.copyToDisplay();
                const uint32_t pixel = renderer.readPixel(renderWidth / 2, options.renderHeight / 2);
                std::printf("[MetalSmoke] centerPixel=%08x\n", pixel);
                if ((pixel & 0xff) < 200 || ((pixel >> 8) & 0xff) > 40 || ((pixel >> 16) & 0xff) > 40)
                    throw std::runtime_error("Metal smoke test expected a red center pixel.");
                if (!options.screenshot.empty())
                    renderer.saveBmp(options.screenshot);
                std::puts("[MetalSmoke] PASS: native Metal pipeline rendered and read back a red quad.");
                return 0;
            }
            const auto game = findGame(options, argv[0]);
            if (!std::filesystem::is_regular_file(game / "default.xex"))
                throw std::runtime_error("Game directory must contain original default.xex.");
            const auto paths = resolveUserDataPaths(game, std::filesystem::absolute(dataRoot));
            prepareUserDataDirectory(paths);
            Storage::SetSaveRootOverride(paths.saves);
            std::printf("[Paths] game=%s data=%s\n", game.c_str(), paths.root.c_str());
            initializeGameLanguageSetting(loadGameLanguage(paths.settings));
            setFieldOfViewSetting(loadFieldOfView(paths.settings));
            setDrawDistanceSetting(loadDrawDistance(paths.settings));
            setMovementStyle(loadMovementStyle(paths.settings));
            auto graphics = loadGraphicsSettings(paths.settings);
            graphics.frameRateLimit = options.fps;
            graphics.renderHeight = options.renderHeight;
            graphics.fullscreen = options.fullscreen;
            if (options.anisotropy)
                graphics.anisotropyLevels = options.anisotropy;
            setGraphicsSettings(graphics);
            initializeVideoSettingsMenu();
            initializeMenuPointer();
            initializeDeveloperTools();
            nativeInput().setKeyboardBindings(loadKeyboardBindings(paths.settings));
            nativeInput().setMouseSensitivity(loadMouseSensitivity(paths.settings));
            if (!setNativeVideoMode(renderWidth / resolutionScale, options.renderHeight / resolutionScale))
                throw std::runtime_error("Guest render dimensions must fit within 4096x4096.");
            std::printf("[Display] outputAspect=%ux%u fullscreenRequested=%u dimensionsOverride=%u\n",
                        outputSize.width, outputSize.height,
                        unsigned(options.fullscreen), unsigned(options.dimensionsOverride));
            std::printf("[Display] render=%ux%u scale=%u guest=%ux%u fpsLimit=%u vsync=%u\n",
                        renderWidth, options.renderHeight, resolutionScale, renderWidth / resolutionScale,
                        options.renderHeight / resolutionScale, graphics.frameRateLimit, unsigned(graphics.verticalSync));
            const char *guestThreadTraceFlag = std::getenv("DARK_MAC_TRACE_GUEST_THREAD_DISPATCH");
            const bool guestThreadTraceRequested = guestThreadTraceFlag && std::strcmp(guestThreadTraceFlag, "1") == 0;
            GuestThreadDispatchTrace::configure(guestThreadTraceRequested);
            if (guestThreadTraceRequested)
                std::fputs("[GuestThreadDispatchConfig] requested=1\n", stderr);
            const char *applicationQosFlag = std::getenv("DARK_MAC_APPLICATION_THREAD_QOS");
            const bool applicationQosRequested = applicationQosFlag && std::strcmp(applicationQosFlag, "1") == 0;
            const bool applicationQosConfigured = ApplicationThreadQos::configure(applicationQosRequested);
            uint32_t applicationQosPublications = 0, applicationQosWriteFailures = 0;
            uint32_t applicationPriorityPublications = 0, applicationPriorityWriteFailures = 0;
            const auto reportApplicationQos = [&] {
                if (!applicationQosRequested) return;
                for (uint32_t i = 0; i < ApplicationThreadQos::capacity; ++i) {
                    const auto *publication = ApplicationThreadQos::takePublication();
                    if (!publication) break;
                    ++applicationQosPublications;
                    if (!ApplicationThreadQos::writePublication(stderr, *publication))
                        ++applicationQosWriteFailures;
                }
                for (uint32_t i = 0; i < ApplicationThreadQos::capacity; ++i) {
                    const auto *publication = ApplicationThreadQos::takePriorityPublication();
                    if (!publication) break;
                    ++applicationPriorityPublications;
                    if (!ApplicationThreadQos::writePriorityPublication(stderr, *publication))
                        ++applicationPriorityWriteFailures;
                }
            };
            if (applicationQosRequested)
                std::fprintf(stderr, "[ApplicationThreadQosConfig] requested=1 configured=%u\n",
                             unsigned(applicationQosConfigured));
            const char *snapshotCpuFlag = std::getenv("DARK_MAC_PROFILE_WORLD_SNAPSHOT_CPU");
            const bool snapshotCpuRequested = snapshotCpuFlag && std::strcmp(snapshotCpuFlag, "1") == 0;
            const bool snapshotCpuConfigured = snapshotCpuRequested &&
                ObserverCpu::configure(true, 0x58c0ffee7a3d192bULL);
            bool snapshotCpuArmed = false, snapshotCpuReported = false;
            const auto reportSnapshotCpu = [&] {
                if (!snapshotCpuConfigured || snapshotCpuReported) return;
                if (const auto *publication = ObserverCpu::takePublication()) {
                    snapshotCpuReported = true;
                    // A private stream keeps concurrent audio/guest logging
                    // from interleaving with the large raw JSON document.
                    const auto reportPath = paths.root / "observer-cpu-diagnostic.json";
                    FILE *report = std::fopen(reportPath.c_str(), "wx");
                    const bool written = report && ObserverCpu::writePublication(report, *publication);
                    const bool closed = report && std::fclose(report) == 0;
                    std::fprintf(stderr, "[ObserverCPUReport] published=1 written=%u closed=%u path=%s\n",
                                 unsigned(written), unsigned(closed), reportPath.c_str());
                }
            };
            if (snapshotCpuRequested)
                std::fprintf(stderr, "[ObserverCPUConfig] requested=1 configured=%u armAfterCompletedFrame=6000 seed=%llu\n",
                             unsigned(snapshotCpuConfigured), 0x58c0ffee7a3d192bULL);
            const char *mainWorldCpuFlag = std::getenv("DARK_MAC_PROFILE_MAIN_WORLD_CPU");
            const bool mainWorldCpuRequested = mainWorldCpuFlag && std::strcmp(mainWorldCpuFlag, "1") == 0;
            const bool mainWorldCpuConfigured = mainWorldCpuRequested &&
                MetalWorldCpu::configure(true, 0x64c0ffee7a3d192bULL);
            bool mainWorldCpuArmed = false, mainWorldCpuReported = false;
            const auto reportMainWorldCpu = [&] {
                if (!mainWorldCpuConfigured || mainWorldCpuReported) return;
                if (const auto *publication = MetalWorldCpu::takePublication()) {
                    mainWorldCpuReported = true;
                    const auto reportPath = paths.root / "main-world-cpu-diagnostic.json";
                    FILE *report = std::fopen(reportPath.c_str(), "wx");
                    const bool written = report && MetalWorldCpu::writePublication(report, *publication);
                    const bool closed = report && std::fclose(report) == 0;
                    std::fprintf(stderr, "[MainWorldCPUReport] published=1 written=%u closed=%u path=%s\n",
                                 unsigned(written), unsigned(closed), reportPath.c_str());
                }
            };
            if (mainWorldCpuRequested)
                std::fprintf(stderr, "[MainWorldCPUConfig] requested=1 configured=%u armAfterCompletedFrame=6000 seed=%llu callerContract=singleMainRenderer\n",
                             unsigned(mainWorldCpuConfigured), 0x64c0ffee7a3d192bULL);
            profileEngineCpu = options.profileCpu;
            MacFrameMetrics performance(options.performanceLog, renderWidth, options.renderHeight,
                                        resolutionScale, graphics, options.profileCpu, renderer.displayPrecisionInfo(),
                                        renderer.stateLookupInfo());
            frameLifecycleSource().enable(performance.enabled());
            if (!AudioRenderDriver::instance().setMuted(options.mute))
                throw std::runtime_error("Cannot configure native audio output.");
            configureRenderTrace(options.trace);
            enableEnginePreview();
            setPreviewTextureBudget(renderer.textureBudget());
            setPreviewFrameBackpressure(true, true);
            initializeSceneWorkers(0);
            // Guest workers retain the address space for the process lifetime.
            auto *addressSpace = new Memory;
            memory = addressSpace;
            addressSpace->load(game, paths.root);
            auto *context = new PPCContext{};
            addressSpace->initThread(*context);
            initializeKernel();
            RecompLauncher::start(options.testStart || options.skipIntros || !options.testMission.empty());
            struct GuestStart {
                Memory *addressSpace;
                PPCContext *context;
            };
            auto *start = new GuestStart{addressSpace, context};
            // macOS std::thread defaults to a 512 KiB stack. The translated
            // engine needs the same 64 MiB native stack as its Windows host.
            HANDLE guest = CreateThread(
                nullptr, 64 * 1024 * 1024,
                +[](void *raw) -> DWORD {
                    const auto entry = std::unique_ptr<GuestStart>(static_cast<GuestStart *>(raw));
                    currentContext = entry->context;
                    const int status = runGuest(*entry->context, entry->addressSpace->base());
                    std::fprintf(stderr, "[STOP] Guest execution ended: %d\n", status);
                    std::fflush(nullptr);
                    std::_Exit(status ? status : 4);
                },
                start, 0, nullptr);
            if (!guest) {
                delete start;
                throw std::runtime_error("Cannot create the native engine thread.");
            }
            CloseHandle(guest);
            DiagnosticMissionRequest testMission(options.testMission);
            std::vector<SimpleMesh> meshes;
            const auto epoch = std::chrono::steady_clock::now();
            auto nextFrame = epoch, nextReport = epoch + std::chrono::seconds(5);
            auto nextSkip = epoch + std::chrono::seconds(3);
            auto releaseTestKey = epoch;
            unsigned heldTestKey = 0, skipCount = 0;
            bool started = false, saved = false, deadlineReached = false;
            bool captureCloseRequested = false, captureCloseFailed = false;
            auto captureCloseDeadline = epoch;
            bool frameWorld = false;
            FrameLifecycleReceipt frameLifecycle;
            FrameIntegrityReceipt frameIntegrity;
            RenderFrameWitness::SourceReceipt renderFrameWitness;
            double framePumpMs = 0, frameQueueMs = 0, frameRenderMs = 0;
            uint64_t frames = 0;
            std::vector<MetalFrameTimings> completedTimings;
            completedTimings.reserve(8);
            while (!quitRequested || performance.enabled()) {
                @autoreleasepool {
                    const auto pumpStart = MacFrameMetrics::Clock::now();
                    pump(view);
                    synchronizeCapture();
                    if (performance.enabled())
                        framePumpMs += MacFrameMetrics::milliseconds(pumpStart);
                    const auto now = std::chrono::steady_clock::now();
                    if (!deadlineReached && options.timeout &&
                        now - epoch >= std::chrono::milliseconds(options.timeout)) {
                        std::puts("[TIMEOUT] Diagnostic deadline reached.");
                        deadlineReached = true;
                    }
                    if (quitRequested || takeExitGameRequest() || deadlineReached) {
                        if (!performance.enabled())
                            break;
                        if (!captureCloseRequested) {
                            captureCloseRequested = true;
                            captureCloseDeadline = now + std::chrono::seconds(5);
                            if (!requestPreviewCaptureClose()) {
                                std::puts("[CaptureClose] failed=1 reason=request-unsupported");
                                captureCloseFailed = true;
                                break;
                            }
                            std::puts("[CaptureClose] requested=1");
                        }
                    }
                    if (!captureCloseRequested)
                        testMission.poll();
                    if (heldTestKey && now >= releaseTestKey) {
                        nativeInput().windowMessage(inputWindow, WM_KEYUP, heldTestKey, 0);
                        heldTestKey = 0;
                    }
                    if (!captureCloseRequested && options.skipIntros && now >= nextSkip && skipCount < 8 && !previewWorldActive()) {
                        heldTestKey = VK_SPACE;
                        nativeInput().windowMessage(inputWindow, WM_KEYDOWN, heldTestKey, 0);
                        releaseTestKey = now + std::chrono::milliseconds(250);
                        nextSkip = now + std::chrono::seconds(3);
                        ++skipCount;
                    }
                    if (!captureCloseRequested && options.testStart && !started && now - epoch > std::chrono::seconds(15)) {
                        heldTestKey = VK_RETURN;
                        nativeInput().windowMessage(inputWindow, WM_KEYDOWN, heldTestKey, 0);
                        releaseTestKey = now + std::chrono::milliseconds(250);
                        started = true;
                    }
                    const auto backing = [view convertSizeToBacking:view.bounds.size];
                    setMenuPointerDisplay(renderer.renderWidth(), renderer.renderHeight(),
                                          uint32_t(backing.width), uint32_t(backing.height));
                    PreviewFramePart part;
                    const auto queueStart = MacFrameMetrics::Clock::now();
                    const bool haveFrame = takePreviewFrame(meshes, 2, &part);
                    if (performance.enabled())
                        frameQueueMs += MacFrameMetrics::milliseconds(queueStart);
                    if (haveFrame) {
                        frameLifecycle.accept(part.lifecycle, part.first, part.last);
                        if (integrityCollectionEpoch()) frameIntegrity.accept(part.integrity, part.first, part.last);
                        if (performance.enabled()) renderFrameWitness.accept(part.renderWitness, part.first, part.last, part.integrity);
                        if (part.first)
                            frameWorld = false;
                        for (const auto &mesh : meshes)
                            frameWorld |= bool(mesh.world);
                        const auto renderStart = MacFrameMetrics::Clock::now();
                        renderer.render(meshes, part);
                        if (performance.enabled())
                            frameRenderMs += MacFrameMetrics::milliseconds(renderStart);
                        if (part.last) {
                            const auto presentStart = MacFrameMetrics::Clock::now();
                            renderer.copyToDisplay();
                            RecompLauncher::framePresented();
                            ++frames;
                            const bool guiActive = guestMenuPointerActive();
                            const auto lifecycle = frameLifecycle.snapshot();
                            const auto sourceIntegrity = frameIntegrity.snapshot();
                            const auto encodeIntegrity = renderer.frameIntegrity();
                            const bool nativeUiSafe = frameWorld && !guiActive && !nativeInput().guestMenuAllowsPointer();
                            const bool lifecycleEligible = nativeUiSafe &&
                                                           lifecycle.frameId == frames && lifecycle.ready();
                            const bool gameplay = lifecycleEligible && frameIntegrityCompleteForWorld(
                                sourceIntegrity, encodeIntegrity, integrityCollectionEpoch(), frames);
                            performance.frame(frames, frameWorld, guiActive, gameplay, framePumpMs, frameQueueMs,
                                              frameRenderMs, MacFrameMetrics::milliseconds(presentStart),
                                              renderer.timings(), lifecycle, sourceIntegrity, encodeIntegrity, lifecycleEligible, nativeUiSafe,
                                              renderFrameWitness, renderer);
                            if (snapshotCpuConfigured && !snapshotCpuArmed && frames >= 6000) {
                                // Arming is a host threshold, not a per-draw frame association.
                                std::fprintf(stderr, "[ObserverCPUArm] completedFrame=%llu\n", frames);
                                ObserverCpu::arm();
                                snapshotCpuArmed = true;
                            }
                            if (mainWorldCpuConfigured && !mainWorldCpuArmed && frames >= 6000) {
                                std::fprintf(stderr, "[MainWorldCPUArm] completedFrame=%llu\n", frames);
                                MetalWorldCpu::arm();
                                mainWorldCpuArmed = true;
                            }
                            framePumpMs = frameQueueMs = frameRenderMs = 0;
                            if (captureRequested.exchange(false)) {
                                const auto directory = paths.root / "captures";
                                std::filesystem::create_directories(directory);
                                const auto elapsed =
                                    std::chrono::duration_cast<std::chrono::milliseconds>(now - epoch)
                                        .count();
                                const auto capture =
                                    directory / ("DarkRecomp-" + std::to_string(elapsed) + ".bmp");
                                if (!std::filesystem::exists(capture)) {
                                    renderer.saveBmp(capture);
                                    if (const char *inspect = std::getenv("DARK_METAL_INSPECT");
                                        inspect && std::strcmp(inspect, "1") == 0)
                                        renderer.inspectNextWorldFrame();
                                    std::printf("[Capture] %s\n", capture.c_str());
                                }
                            }
                            if (!options.screenshot.empty() && (!saved || renderer.worldPresented())) {
                                auto capture = options.screenshot;
                                if (saved)
                                    capture =
                                        capture.parent_path() / (capture.stem().string() + "-world.bmp");
                                if (!std::filesystem::exists(capture))
                                    renderer.saveBmp(capture);
                                saved = true;
                            }
                        }
                    }
                    if (performance.enabled()) {
                        renderer.takeCompletedTimings(completedTimings);
                        for (const auto &timing : completedTimings)
                            performance.gpu(timing);
                        while (const auto* receipt = RenderFrameWitness::takeBodyReceipt())
                            performance.renderSwapReceipt(*receipt);
                    }
                    if (captureCloseRequested) {
                        const auto close = previewCaptureCloseStatus();
                        const bool sdkBoundary = close.boundaryKind == PreviewCaptureBoundaryKind::originalSdk;
                        const bool boundaryKnown = sdkBoundary ||
                            close.boundaryKind == PreviewCaptureBoundaryKind::outerPageFlip;
                        const bool validCut = close.requested && close.supported && close.closed &&
                            boundaryKnown &&
                            close.finalEpoch == integrityCollectionEpoch() && close.finalFrameId &&
                            !close.sourceScopes && !close.videoScopes && !close.boundaryScopes &&
                            !close.failureReasons && (sdkBoundary ?
                                close.finalSwapOccurrence && close.finalBodyPublished :
                                !close.finalSwapOccurrence && !close.finalBodyPublished);
                        if (validCut && frames == close.finalFrameId && !renderer.frameInProgress()) {
                            std::printf("[CaptureClose] closed=1 kind=%u epoch=%llu frame=%llu swap=%llu "
                                        "body=%u source=%llu video=%llu boundary=%llu reasons=%llu\n",
                                unsigned(close.boundaryKind), static_cast<unsigned long long>(close.finalEpoch),
                                static_cast<unsigned long long>(close.finalFrameId),
                                static_cast<unsigned long long>(close.finalSwapOccurrence),
                                unsigned(close.finalBodyPublished), static_cast<unsigned long long>(close.sourceScopes),
                                static_cast<unsigned long long>(close.videoScopes),
                                static_cast<unsigned long long>(close.boundaryScopes),
                                static_cast<unsigned long long>(close.failureReasons));
                            break;
                        }
                        if (close.failureReasons || (close.closed && (!validCut || frames > close.finalFrameId)) ||
                            std::chrono::steady_clock::now() >= captureCloseDeadline) {
                            std::printf("[CaptureClose] failed=1 reason=invalid-or-timeout closed=%u kind=%u "
                                        "epoch=%llu frame=%llu consumed=%llu source=%llu video=%llu boundary=%llu reasons=%llu\n",
                                unsigned(close.closed), unsigned(close.boundaryKind),
                                static_cast<unsigned long long>(close.finalEpoch),
                                static_cast<unsigned long long>(close.finalFrameId),
                                static_cast<unsigned long long>(frames), static_cast<unsigned long long>(close.sourceScopes),
                                static_cast<unsigned long long>(close.videoScopes),
                                static_cast<unsigned long long>(close.boundaryScopes),
                                static_cast<unsigned long long>(close.failureReasons));
                            captureCloseFailed = true;
                            break;
                        }
                    }
                    if (takeDisplaySettingsSaveRequest())
                        reportDisplaySettingsSave(saveDisplaySettings(
                            paths.settings, fieldOfViewSetting(), graphicsSettings(), gameLanguageSetting()));
                    if (takeMouseSensitivitySaveRequest())
                        reportMouseSensitivitySave(
                            saveMouseSensitivity(paths.settings, nativeInput().mouseSensitivity()));
                    if (takeMovementStyleSaveRequest())
                        reportMovementStyleSave(saveMovementStyle(paths.settings, movementStyle()));
                    KeyboardMenuSaveRequest keyboard;
                    if (takeKeyboardMenuSaveRequest(keyboard)) {
                        const bool success = saveKeyboardBindings(paths.settings, keyboard.bindings);
                        if (success)
                            nativeInput().setKeyboardBindings(keyboard.bindings);
                        reportKeyboardMenuSave(keyboard.id, success);
                    }
                    reportSnapshotCpu();
                    reportMainWorldCpu();
                    if (now >= nextReport) {
                        reportApplicationQos();
                        std::printf("[Host] completedFrames=%llu world=%u\n", frames,
                                    unsigned(renderer.worldPresented()));
                        renderer.printPerformance();
                        performance.report();
                        printEngineCpuPerformance();
                        printPreviewCounters();
                        printImmediateGeometryCachePerformance();
                        std::fflush(nullptr);
                        nextReport = now + std::chrono::seconds(5);
                    }
                    const auto fps = graphicsSettings().frameRateLimit;
                    if (fps && !renderer.frameInProgress()) {
                        nextFrame += std::chrono::nanoseconds(1000000000 / fps);
                        if (nextFrame < now)
                            nextFrame = now;
                        std::this_thread::sleep_until(nextFrame);
                    }
                }
            }
            std::puts("[Shutdown] beginning native shutdown.");
            if (guestThreadTraceRequested) GuestThreadDispatchTrace::printSummary(stderr);
            reportApplicationQos();
            if (applicationQosRequested)
                std::fprintf(stderr, "[ApplicationThreadQosReport] requested=1 publications=%u writeFailures=%u pending=%u configured=%u priorityPublications=%u priorityWriteFailures=%u priorityDropped=%u\n",
                             applicationQosPublications, applicationQosWriteFailures,
                             unsigned(applicationQosPublications == 0), unsigned(applicationQosConfigured),
                             applicationPriorityPublications, applicationPriorityWriteFailures,
                             ApplicationThreadQos::priorityPublicationsDropped());
            reportSnapshotCpu();
            reportMainWorldCpu();
            if (mainWorldCpuRequested && !mainWorldCpuReported)
                std::fprintf(stderr, "[MainWorldCPUReport] requested=1 published=0 incomplete=1 configured=%u\n",
                             unsigned(mainWorldCpuConfigured));
            if (snapshotCpuRequested && !snapshotCpuReported)
                std::fprintf(stderr, "[ObserverCPUReport] requested=1 published=0 incomplete=1 configured=%u\n",
                             unsigned(snapshotCpuConfigured));
            testMission.finish(deadlineReached ? "Diagnostic deadline reached" : "Host exit");
            setFrameIntegrityCollectionEnabled(false);
            releaseMouse();
            RecompLauncher::stop();
            nativeInput().shutdownControllers();
            setPreviewFrameBackpressure(false);
            std::puts("[Shutdown] waiting for submitted GPU work.");
            renderer.waitForGpu();
            std::puts("[Shutdown] submitted GPU work completed.");
            if (performance.enabled()) {
                renderer.takeCompletedTimings(completedTimings);
                for (const auto &timing : completedTimings)
                    performance.gpu(timing);
                while (const auto* receipt = RenderFrameWitness::takeBodyReceipt())
                    performance.renderSwapReceipt(*receipt);
            }
            AudioRenderDriver::instance().shutdown();
            std::puts("[Shutdown] audio stopped.");
            renderer.printPerformance();
            performance.report();
            performance.finish();
            printEngineCpuPerformance();
            printPreviewCounters();
            printImmediateGeometryCachePerformance();
            std::fflush(nullptr);
            int exitCode = captureCloseFailed ? 7 : (deadlineReached ? 5 : 0);
#if DARK_PGO_BUILD_INSTRUMENTED
            // Whole-run training, including startup. Do not reset counters or
            // claim a clean region boundary: guest workers remain alive until
            // process teardown. This is the sole explicit profile write.
            const int profileWriteResult = __llvm_profile_write_file();
            std::printf("[PGO] profileWriteCalls=1 profileWriteResult=%d startupIncluded=1 resetUsed=0\n",
                        profileWriteResult);
            std::fflush(nullptr);
            if (profileWriteResult != 0)
                exitCode = 6;
#endif
            // Guest worker threads own translated stacks until process teardown.
            std::_Exit(exitCode);
        } catch (const std::exception &error) {
            setFrameIntegrityCollectionEnabled(false);
            releaseMouse();
            setPreviewFrameBackpressure(false);
            std::fprintf(stderr, "[Fatal] %s\n", error.what());
            std::fflush(nullptr);
            if (finderLaunch) {
                NSAlert *alert = [NSAlert new];
                alert.messageText = @"The Darkness Recomp could not start";
                alert.informativeText = [NSString
                    stringWithFormat:@"%s\n\nLog: ~/Library/Logs/DarkRecomp/runtime.log", error.what()];
                [alert runModal];
            }
            std::_Exit(1);
        }
    }
}
