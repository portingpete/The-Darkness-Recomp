#include "input.h"
#include "dualsense_controller.h"
#include "keyboard_menu.h"
#include "movement_settings.h"
#include "runtime.h"
#include "stall_profiler.h"
#include "stall_profiler_lock.h"
#include "renderer/engine/prompt_bindings.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>

namespace DarkRecomp::Native {
struct MouseRemainder { int64_t x, y; bool active; };
static_assert(sizeof(MouseSample) == 24 && MouseHistory{}.size() == 321);
extern "C" void dark_mouse_report_us(MouseSample* history, uint64_t now, int32_t dx, int32_t dy);
extern "C" MouseRemainder dark_mouse_remainder_us(const MouseSample* history, uint64_t now);
namespace {
bool smoothMouse() {
    static const bool enabled = [] {
        const char* value = std::getenv("DARK_MOUSE_SMOOTHING");
        return value && value[0] == '1' && !value[1];
    }();
    return enabled;
}
uint64_t mouseTimestamp() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}
unsigned mouseMessageKey(UINT message, WPARAM parameter) {
    switch (message) {
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: return VK_LBUTTON;
    case WM_RBUTTONDOWN: case WM_RBUTTONUP: return VK_RBUTTON;
    case WM_MBUTTONDOWN: case WM_MBUTTONUP: return VK_MBUTTON;
    case WM_XBUTTONDOWN: case WM_XBUTTONUP:
        switch (GET_XBUTTON_WPARAM(parameter)) {
        case XBUTTON1: return VK_XBUTTON1;
        case XBUTTON2: return VK_XBUTTON2;
        default: return 0;
        }
    default: return 0;
    }
}
bool guestSpan(Memory& owner, uint32_t address, uint32_t length, bool writable) {
    if (!address || uint64_t(address) + length > 0x100000000ull) return false;
    uint64_t cursor = address, end = cursor + length;
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION info{};
        const auto* pointer = PPCGuestPointer(owner.base(), uint32_t(cursor));
        SIZE_T queried;
        {
            StallProfiler::Scope query(StallProfiler::Section::Other, "input guest-buffer VirtualQuery",
                0, 0, cursor, "guest input buffer");
            queried = VirtualQuery(pointer, &info, sizeof(info));
        }
        if (!queried || info.State != MEM_COMMIT ||
            (info.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
        DWORD protection = info.Protect & 0xff;
        bool canWrite = protection == PAGE_READWRITE || protection == PAGE_WRITECOPY ||
                        protection == PAGE_EXECUTE_READWRITE || protection == PAGE_EXECUTE_WRITECOPY;
        if (writable ? !canWrite : !(canWrite || protection == PAGE_READONLY || protection == PAGE_EXECUTE_READ))
            return false;
        uint64_t next = cursor + (static_cast<const uint8_t*>(info.BaseAddress) + info.RegionSize - PPCGuestPointer(owner.base(), uint32_t(cursor)));
        if (next <= cursor) return false;
        cursor = (std::min)(next, end);
    }
    return true;
}
void write16(uint8_t* output, uint16_t value) {
    output[0] = uint8_t(value >> 8);
    output[1] = uint8_t(value);
}
uint16_t read16(const uint8_t* input) {
    return uint16_t((uint16_t(input[0]) << 8) | input[1]);
}
void writeGamepad(uint8_t* output, const XINPUT_GAMEPAD& value) {
    write16(output, value.wButtons);
    output[2] = value.bLeftTrigger;
    output[3] = value.bRightTrigger;
    write16(output + 4, uint16_t(value.sThumbLX));
    write16(output + 6, uint16_t(value.sThumbLY));
    write16(output + 8, uint16_t(value.sThumbRX));
    write16(output + 10, uint16_t(value.sThumbRY));
}
void mergeKeyboard(XINPUT_GAMEPAD& result, const XINPUT_GAMEPAD& keyboard) {
    result.wButtons |= keyboard.wButtons;
    result.bLeftTrigger = (std::max)(result.bLeftTrigger, keyboard.bLeftTrigger);
    result.bRightTrigger = (std::max)(result.bRightTrigger, keyboard.bRightTrigger);
    if (keyboard.sThumbLX) result.sThumbLX = keyboard.sThumbLX;
    if (keyboard.sThumbLY) result.sThumbLY = keyboard.sThumbLY;
    if (keyboard.sThumbRX) result.sThumbRX = keyboard.sThumbRX;
    if (keyboard.sThumbRY) result.sThumbRY = keyboard.sThumbRY;
}
} // namespace

bool NativeInput::controllerEdgeLocked(const XINPUT_GAMEPAD& current, const XINPUT_GAMEPAD& previous, bool haveBaseline) {
    auto stickOutside = [](SHORT x, SHORT y, int deadzone) {
        const int64_t dx = x, dy = y, dead = deadzone;
        return dx * dx + dy * dy > dead * dead;
    };
    auto stickDelta2 = [](SHORT ax, SHORT ay, SHORT bx, SHORT by) {
        const int64_t dx = int64_t(ax) - int64_t(bx), dy = int64_t(ay) - int64_t(by);
        return dx * dx + dy * dy;
    };
    constexpr int64_t kStickReselect2 = int64_t(6000) * 6000;
    constexpr int kTriggerReselect = 30;
    const bool leftNow = stickOutside(current.sThumbLX, current.sThumbLY, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE);
    const bool rightNow = stickOutside(current.sThumbRX, current.sThumbRY, XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE);
    const bool leftTriggerNow = current.bLeftTrigger > XINPUT_GAMEPAD_TRIGGER_THRESHOLD;
    const bool rightTriggerNow = current.bRightTrigger > XINPUT_GAMEPAD_TRIGGER_THRESHOLD;
    if (!haveBaseline)
        return current.wButtons || leftTriggerNow || rightTriggerNow || leftNow || rightNow;
    if (current.wButtons & ~previous.wButtons) return true;
    if (leftTriggerNow) {
        if (previous.bLeftTrigger <= XINPUT_GAMEPAD_TRIGGER_THRESHOLD) return true;
        const int delta = current.bLeftTrigger > previous.bLeftTrigger ?
            current.bLeftTrigger - previous.bLeftTrigger : previous.bLeftTrigger - current.bLeftTrigger;
        if (delta >= kTriggerReselect) return true;
    }
    if (rightTriggerNow) {
        if (previous.bRightTrigger <= XINPUT_GAMEPAD_TRIGGER_THRESHOLD) return true;
        const int delta = current.bRightTrigger > previous.bRightTrigger ?
            current.bRightTrigger - previous.bRightTrigger : previous.bRightTrigger - current.bRightTrigger;
        if (delta >= kTriggerReselect) return true;
    }
    if (leftNow) {
        if (!stickOutside(previous.sThumbLX, previous.sThumbLY, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE)) return true;
        if (stickDelta2(current.sThumbLX, current.sThumbLY, previous.sThumbLX, previous.sThumbLY) > kStickReselect2)
            return true;
    }
    if (rightNow) {
        if (!stickOutside(previous.sThumbRX, previous.sThumbRY, XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE)) return true;
        if (stickDelta2(current.sThumbRX, current.sThumbRY, previous.sThumbRX, previous.sThumbRY) > kStickReselect2)
            return true;
    }
    return false;
}
void NativeInput::resetPromptLocked() {
    promptSource_.store(PromptInputSource::KeyboardMouse, std::memory_order_release);
    lastPhysical_ = {};
    physicalBaseline_.fill(false);
    for (auto& anchor : analogAnchor_) anchor.valid = false;
    selectingSlot_ = -1;
}
void NativeInput::noteKeyboardActivityLocked(bool active) {
    if (active) promptSource_.store(PromptInputSource::KeyboardMouse, std::memory_order_release);
}
void NativeInput::updatePromptSourceLocked(uint32_t user, const XINPUT_GAMEPAD& physical, bool connected, bool keyboardMouseActive,
                                           bool playStation) {
    // Primary-only classification: only slot 0 feeds the title's prompt
    // choice. Secondary slots never steal nor clear, so idle/disconnected
    // polls from another device cannot undo the primary decision.
    if (user >= lastPhysical_.size()) return;
    if (user != 0) {
        if (!connected) { lastPhysical_[user] = {}; physicalBaseline_[user] = false; }
        else { lastPhysical_[user] = physical; physicalBaseline_[user] = true; }
        return;
    }
    if (!connected) {
        lastPhysical_[0] = {};
        physicalBaseline_[0] = false;
        analogAnchor_[0].valid = false;
        selectingSlot_ = -1;
        promptSource_.store(PromptInputSource::KeyboardMouse, std::memory_order_release);
        return;
    }
    auto outside = [](SHORT x, SHORT y, int deadzone) {
        const int64_t dx = x, dy = y, dead = deadzone;
        return dx * dx + dy * dy > dead * dead;
    };
    constexpr int64_t kStickReselect2 = int64_t(6000) * 6000;
    constexpr int kTriggerReselect = 30;
    const bool leftNow = outside(physical.sThumbLX, physical.sThumbLY, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE);
    const bool rightNow = outside(physical.sThumbRX, physical.sThumbRY, XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE);
    const bool ltNow = physical.bLeftTrigger > XINPUT_GAMEPAD_TRIGGER_THRESHOLD;
    const bool rtNow = physical.bRightTrigger > XINPUT_GAMEPAD_TRIGGER_THRESHOLD;
    const bool hadBaseline = physicalBaseline_[0];
    const bool buttonEdge = hadBaseline ?
        ((physical.wButtons & ~lastPhysical_[0].wButtons) != 0) : (physical.wButtons != 0);
    bool analogEdge = false;
    auto& anchor = analogAnchor_[0];
    auto setAnchor = [&] {
        anchor.lx = physical.sThumbLX; anchor.ly = physical.sThumbLY;
        anchor.rx = physical.sThumbRX; anchor.ry = physical.sThumbRY;
        anchor.lt = physical.bLeftTrigger; anchor.rt = physical.bRightTrigger;
        anchor.valid = true;
    };
    if (!hadBaseline || !anchor.valid) {
        analogEdge = leftNow || rightNow || ltNow || rtNow;
        setAnchor();
    } else {
        const bool anchorLeftOut = outside(anchor.lx, anchor.ly, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE);
        const bool anchorRightOut = outside(anchor.rx, anchor.ry, XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE);
        const bool anchorLt = anchor.lt > XINPUT_GAMEPAD_TRIGGER_THRESHOLD;
        const bool anchorRt = anchor.rt > XINPUT_GAMEPAD_TRIGGER_THRESHOLD;
        if (leftNow) {
            if (!anchorLeftOut) analogEdge = true;
            else {
                const int64_t dx = int64_t(physical.sThumbLX) - anchor.lx;
                const int64_t dy = int64_t(physical.sThumbLY) - anchor.ly;
                if (dx * dx + dy * dy > kStickReselect2) analogEdge = true;
            }
        }
        if (!analogEdge && rightNow) {
            if (!anchorRightOut) analogEdge = true;
            else {
                const int64_t dx = int64_t(physical.sThumbRX) - anchor.rx;
                const int64_t dy = int64_t(physical.sThumbRY) - anchor.ry;
                if (dx * dx + dy * dy > kStickReselect2) analogEdge = true;
            }
        }
        if (!analogEdge && ltNow) {
            if (!anchorLt) analogEdge = true;
            else {
                const int d = physical.bLeftTrigger > anchor.lt ?
                    physical.bLeftTrigger - anchor.lt : anchor.lt - physical.bLeftTrigger;
                if (d >= kTriggerReselect) analogEdge = true;
            }
        }
        if (!analogEdge && rtNow) {
            if (!anchorRt) analogEdge = true;
            else {
                const int d = physical.bRightTrigger > anchor.rt ?
                    physical.bRightTrigger - anchor.rt : anchor.rt - physical.bRightTrigger;
                if (d >= kTriggerReselect) analogEdge = true;
            }
        }
        if (analogEdge) setAnchor();
        else if (!leftNow && !rightNow && !ltNow && !rtNow) setAnchor();
    }
    const bool edge = buttonEdge || analogEdge;
    lastPhysical_[0] = physical;
    physicalBaseline_[0] = true;
    if (keyboardMouseActive) {
        promptSource_.store(PromptInputSource::KeyboardMouse, std::memory_order_release);
        selectingSlot_ = -1;
        setAnchor();
    } else if (edge) {
        promptSource_.store(playStation ? PromptInputSource::PlayStation : PromptInputSource::Controller, std::memory_order_release);
        selectingSlot_ = 0;
        setAnchor();
    }
}

NativeInput& nativeInput() {
    static NativeInput input(productionControllerApi(), true);
    return input;
}
NativeInput::NativeInput(ControllerApi api, bool backgroundController)
    : api_(api), backgroundController_(backgroundController) {
    api_.hostCount=std::clamp(api_.hostCount,1u,kMaxHostControllers);
    if (backgroundController_) {
        try { controllerThread_ = std::thread(&NativeInput::controllerWorker, this); }
        catch (...) {
            std::fprintf(stderr, "[Input] Controller worker unavailable; physical controllers disabled, keyboard/mouse active.\n");
        }
    }
}
NativeInput::~NativeInput() {
    shutdownControllers();
}
void NativeInput::shutdownControllers() {
    {
        std::lock_guard lock(mutex_);
        stopVibrationLocked();
    }
    stopControllerWorker();
}
void NativeInput::stopControllerWorker() {
    {
        std::lock_guard lock(controllerMutex_);
        controllerStop_ = true;
    }
    controllerChanged_.notify_one();
    if (controllerThread_.joinable()) controllerThread_.join();
}
DWORD NativeInput::physicalState(uint32_t user, XINPUT_STATE& state, uint64_t& generation,
                                 uint64_t& disconnectGeneration) {
    if (!backgroundController_) {
        generation = UINT64_MAX;
        disconnectGeneration = 0;
        return api_.state(user, &state);
    }
    auto lock = StallProfiler::lock(controllerMutex_, "NativeInput::physicalState cache mutex");
    const auto& slot = physicalSlots_[user];
    state = slot.state;
    generation = slot.generation;
    disconnectGeneration = slot.disconnectGeneration;
    return slot.status;
}
DWORD NativeInput::primaryStateLocked(XINPUT_STATE& state, uint64_t& generation, uint32_t& hostUser) {
    // Host device indices are not profile identities. Only guest user 0 has
    // local sign-in, saves and achievements; exposing host slots 1-3 as guest
    // users sends the original frontend into the Xbox sign-in UI.
    // The first connected device can be an idle virtual slot. Keep its
    // capabilities available, but let the player claim any pad by using it.
    const auto active = [&](uint32_t host, const XINPUT_STATE& sample, uint64_t sampleGeneration) {
        if ((window_ && !focused_) || settingsOpen_ || captureWasBlocked_ ||
            sampleGeneration < controllerFreshAfter_[host]) return false;
        const bool engaged = controllerEdgeLocked(sample.Gamepad, {}, false);
        if (!engaged) waitForControllerRelease_[host] = false;
        return engaged && !waitForControllerRelease_[host];
    };
    const int previous = primaryController_;
    if (previous >= 0) {
        hostUser = uint32_t(previous);
        uint64_t disconnectGeneration = 0;
        const DWORD status = physicalState(hostUser, state, generation, disconnectGeneration);
        if (status == ERROR_SUCCESS) {
            // An unplug and reconnect can both reach the worker between guest
            // polls. The replacement must claim input like any new device.
            if (disconnectGeneration != primaryDisconnectGeneration_) {
                primaryDisconnectGeneration_ = disconnectGeneration;
                controllerClaimed_ = false;
                hostRumbling_[hostUser] = false;
                slots_[0].connected = false;
                resetPromptLocked();
            }
            if (controllerClaimed_ || active(hostUser, state, generation)) {
                controllerClaimed_ = true;
                return status;
            }
        } else if (status == ERROR_DEVICE_NOT_CONNECTED) {
            primaryController_ = -1;
            controllerClaimed_ = false;
        } else return status;
    }
    DWORD fallback = ERROR_DEVICE_NOT_CONNECTED;
    for (uint32_t host = 0; host < api_.hostCount; ++host) {
        if (int(host) == previous) continue;
        XINPUT_STATE candidate{};
        uint64_t candidateGeneration = 0, disconnectGeneration = 0;
        const DWORD status = physicalState(host, candidate, candidateGeneration, disconnectGeneration);
        if (host == 0 && primaryController_ < 0) {
            fallback = status;
            state = candidate;
            generation = candidateGeneration;
        }
        if (status != ERROR_SUCCESS) continue;
        const bool claimed = active(host, candidate, candidateGeneration);
        if (primaryController_ >= 0 && !claimed) continue;
        primaryController_ = int(host);
        primaryDisconnectGeneration_ = disconnectGeneration;
        controllerClaimed_ = claimed;
        hostUser = host;
        state = candidate;
        generation = candidateGeneration;
        if (claimed) break;
    }
    if (previous != primaryController_) {
        if (previous >= 0 && hostRumbling_[previous]) {
            physicalVibration(uint32_t(previous), {});
            hostRumbling_[previous] = false;
        }
        slots_[0].connected = false;
        resetPromptLocked();
        if (primaryController_ >= 0)
            std::fprintf(stderr, "[Input] host controller=%u -> local user=0\n", hostUser);
    }
    if (primaryController_ >= 0) return ERROR_SUCCESS;
    hostUser = 0;
    return fallback;
}
DWORD NativeInput::physicalCapabilities(uint32_t user, uint32_t flags, XINPUT_CAPABILITIES& caps) {
    if (!backgroundController_) return api_.capabilities(user, flags, &caps);
    auto lock = StallProfiler::lock(controllerMutex_, "NativeInput::physicalCapabilities cache mutex");
    const auto& physical = physicalSlots_[user];
    caps = physical.caps;
    // XINPUT_FLAG_GAMEPAD only filters Type; capability bytes are otherwise
    // the same snapshot obtained by the unrestricted host query.
    if (physical.capsStatus == ERROR_SUCCESS && flags == XINPUT_FLAG_GAMEPAD &&
        caps.Type != XINPUT_DEVTYPE_GAMEPAD) return ERROR_DEVICE_NOT_CONNECTED;
    return physical.capsStatus;
}
DWORD NativeInput::physicalVibration(uint32_t user, XINPUT_VIBRATION vibration) {
    if (!backgroundController_) return api_.vibration(user, &vibration);
    DWORD status;
    {
        auto lock = StallProfiler::lock(controllerMutex_, "NativeInput::physicalVibration cache mutex");
        auto& physical = physicalSlots_[user];
        status = physical.status;
        if (status != ERROR_SUCCESS && (vibration.wLeftMotorSpeed || vibration.wRightMotorSpeed))
            return status; // Never replay a rejected request on a later hotplug.
        // Latest command wins, including a focus-loss zero replacing an
        // unsent rumble request while a device probe is blocked in Windows.
        physical.vibration = vibration;
        ++physical.vibrationVersion;
        controllerCommand_ = true;
    }
    controllerChanged_.notify_one();
    return status;
}
void NativeInput::controllerWorker() {
    using Clock = std::chrono::steady_clock;
    constexpr auto connectedInterval = std::chrono::milliseconds(2);
    constexpr auto discoveryInterval = std::chrono::milliseconds(500);
    constexpr auto hidInterval = std::chrono::milliseconds(32);
    const uint32_t hidSlots = (std::min)(api_.hidSlotCount, api_.hostCount);
    std::array<uint64_t, kMaxHostControllers> sent{};
    std::array<XINPUT_VIBRATION, kMaxHostControllers> lastSent{};
    std::array<Clock::time_point, kMaxHostControllers> nextCaps{};
    auto nextDiscovery = Clock::time_point{};
    auto nextHid = Clock::time_point{};
    uint32_t discoverySlot = 0, hidSlot = 0;
    const auto stopped = [&] {
        std::lock_guard lock(controllerMutex_);
        return controllerStop_;
    };
    std::array<DWORD, kMaxHostControllers> motorErrors{};
    const auto drainMotors = [&] {
        for (uint32_t user = 0; user < api_.hostCount && !stopped(); ++user) {
            // A newer zero that arrived inside SetState is delivered directly
            // afterward, before any other potentially blocking device probe.
            for (unsigned attempt = 0; attempt < 2; ++attempt) {
                XINPUT_VIBRATION vibration{};
                uint64_t version;
                {
                    std::lock_guard lock(controllerMutex_);
                    const auto& physical = physicalSlots_[user];
                    version = physical.vibrationVersion;
                    if (version == sent[user]) break;
                    vibration = physical.vibration;
                    if (attempt && (vibration.wLeftMotorSpeed || vibration.wRightMotorSpeed)) break;
                }
                DWORD result;
                {
                    StallProfiler::Scope profile(StallProfiler::Section::Other,
                        api_.playStation && api_.playStation(user) ? "DualSenseSetState(background)" : "XInputSetState(background)",
                        0, 0, user, "controller-user");
                    result = api_.vibration(user, &vibration);
                }
                if (result == ERROR_SUCCESS) lastSent[user] = vibration;
                else if (result != ERROR_DEVICE_NOT_CONNECTED && motorErrors[user] != result)
                    std::fprintf(stderr, "[Input] Background vibration user=%u status=%u\n", user, unsigned(result));
                motorErrors[user] = result;
                sent[user] = version;
            }
        }
    };
    const auto refresh = [&](uint32_t user) {
        if (stopped()) return;
        XINPUT_STATE state{};
        DWORD status;
        uint64_t generation;
        {
            std::lock_guard lock(controllerMutex_);
            generation = ++physicalSlots_[user].startedGeneration;
        }
        {
            StallProfiler::Scope profile(StallProfiler::Section::Other,
                api_.playStation && api_.playStation(user) ? "DualSenseGetState(background)" : "XInputGetState(background)",
                0, 0, user, "controller-user");
            status = api_.state(user, &state);
        }
        bool needsCaps;
        {
            std::lock_guard lock(controllerMutex_);
            auto& physical = physicalSlots_[user];
            const bool newlyConnected = physical.status != ERROR_SUCCESS && status == ERROR_SUCCESS;
            if (status == ERROR_DEVICE_NOT_CONNECTED && physical.status != status)
                physical.disconnectGeneration = generation;
            physical.status = status;
            physical.generation = generation;
            physical.state = status == ERROR_SUCCESS ? state : XINPUT_STATE{};
            if (status != ERROR_SUCCESS) {
                physical.caps = {};
                physical.capsStatus = status;
                // A pending command belongs to the device that accepted it,
                // never a replacement pad plugged into the same user slot.
                physical.vibration = {};
                sent[user] = physical.vibrationVersion;
            }
            needsCaps = status == ERROR_SUCCESS &&
                (newlyConnected || (physical.capsStatus != ERROR_SUCCESS && Clock::now() >= nextCaps[user]));
        }
        drainMotors();
        if (needsCaps && !stopped()) {
            XINPUT_CAPABILITIES caps{};
            DWORD capsStatus;
            {
                StallProfiler::Scope profile(StallProfiler::Section::Other,
                    api_.playStation && api_.playStation(user) ? "DualSenseGetCapabilities(background)" : "XInputGetCapabilities(background)",
                    0, 0, user, "controller-user");
                capsStatus = api_.capabilities(user, 0, &caps);
            }
            std::lock_guard lock(controllerMutex_);
            physicalSlots_[user].caps = capsStatus == ERROR_SUCCESS ? caps : XINPUT_CAPABILITIES{};
            physicalSlots_[user].capsStatus = capsStatus;
            nextCaps[user] = Clock::now() + std::chrono::seconds(1);
        }
        drainMotors();
    };
    while (!stopped()) {
        std::array<bool, kMaxHostControllers> connected{};
        {
            std::lock_guard lock(controllerMutex_);
            controllerCommand_ = false;
            for (uint32_t user = 0; user < connected.size(); ++user)
                connected[user] = physicalSlots_[user].status == ERROR_SUCCESS;
        }
        drainMotors();
        // Refresh live pads before one absent-slot probe. Do not issue a
        // burst of four potentially slow Windows device-enumeration calls.
        for (uint32_t user = 0; user < connected.size(); ++user)
            if (connected[user]) refresh(user);
        // HID discovery uses the Rust worker's path snapshots. A newly
        // opened handle may have no report on its very first poll. Revisit it
        // without waiting behind four potentially slow XInput probes, and let
        // Steam Input's first slot run on the next tick after Sony slot zero.
        const auto probe = [&](uint32_t first, uint32_t count, uint32_t& cursor) {
            for (uint32_t i = 0; i < count; ++i) {
                if (cursor >= count) cursor = 0;
                const uint32_t user = first + cursor++;
                if (!connected[user]) { refresh(user); break; }
            }
        };
        // Only one absent-slot probe per tick. Serve the older deadline
        // first so neither provider can starve if a device call runs long.
        const auto now = Clock::now();
        if (hidSlots && now >= nextHid && (hidSlots == api_.hostCount || nextHid <= nextDiscovery)) {
            probe(0, hidSlots, hidSlot);
            nextHid = Clock::now() + hidInterval;
        } else if (hidSlots < api_.hostCount && now >= nextDiscovery) {
            probe(hidSlots, api_.hostCount - hidSlots, discoverySlot);
            const auto finished = Clock::now();
            // With no pad yet, give Steam Input the same discovery rate as
            // XInput-only mode. Once a controller is live, restore the mixed
            // sweep's lower XInput rate and back off after a slow probe.
            auto interval = discoveryInterval;
            if (hidSlots && std::find(connected.begin(), connected.end(), true) != connected.end()) {
                interval += discoveryInterval;
                if (finished - now >= hidInterval) interval += discoveryInterval;
            }
            nextDiscovery = finished + interval;
        }
        drainMotors();
        std::unique_lock lock(controllerMutex_);
        controllerChanged_.wait_for(lock, connectedInterval, [&] { return controllerStop_ || controllerCommand_; });
    }
    for (uint32_t user = 0; user < api_.hostCount; ++user)
        if (lastSent[user].wLeftMotorSpeed || lastSent[user].wRightMotorSpeed) {
            XINPUT_VIBRATION stop{};
            StallProfiler::Scope profile(StallProfiler::Section::Other,
                api_.playStation && api_.playStation(user) ? "DualSenseSetState(shutdown)" : "XInputSetState(shutdown)",
                0, 0, user, "controller-user");
            api_.vibration(user, &stop);
        }
}
void NativeInput::clearKeysLocked() {
    movementModifiers_.store(0, std::memory_order_release);
    ++menuEpoch_;
    keys_.fill(false);
    capturedKeys_.fill(false);
    heldKeys_ = 0;
    keyboardMouseEvent_ = false;
    haveMenuPos_ = false;
    escapePauses_ = false;
    mouseLook_ = false;
    gameplayCapturePrepared_ = gameplayCaptureRequested_ = loadingCapture_ = false;
    clearMouseLocked();
}
void NativeInput::clearMouseLocked() {
    cancelPowerRingLocked();
    ++mouseEpoch_;
    for (const unsigned key : {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2}) {
        if (keys_[key] && heldKeys_) --heldKeys_;
        keys_[key] = false;
        capturedKeys_[key] = false;
        // Capture can be lost before Windows delivers the release in this
        // window. The binding editor must not wait on that stale held button.
        keyboardMenuKeyEvent(key, false);
    }
    mouseX_ = mouseY_ = 0;
    mouseHistory_ = {};
    mousePending_ = false;
    wheelPending_ = wheelRemainder_ = 0; wheelKey_ = 0; wheelNext_ = 0;
}
void NativeInput::setMouseLookEnabled(bool enabled, bool waitForClient) {
    std::lock_guard lock(mutex_);
    ++menuEpoch_;
    mouseLook_ = enabled && window_ && focused_ && !settingsOpen_;
    loadingCapture_ = !enabled && waitForClient && window_ && focused_ && !settingsOpen_;
    if (!enabled && !waitForClient) gameplayCapturePrepared_ = gameplayCaptureRequested_ = false;
    clearMouseLocked();
    if (keys_[VK_SPACE]) {
        keys_[VK_SPACE] = false;
        if (heldKeys_) --heldKeys_;
    }
}
bool NativeInput::mouseLookEnabled() {
    std::lock_guard lock(mutex_);
    return mouseLook_;
}
void NativeInput::requestGameplayMouseCapture() {
    std::lock_guard lock(mutex_);
    gameplayCaptureRequested_ = false;
    gameplayCapturePrepared_ = false;
    if (window_ && focused_ && !settingsOpen_ && !keyboardMenuInputBlocked() &&
        promptSource_.load(std::memory_order_acquire) == PromptInputSource::KeyboardMouse)
        gameplayCapturePrepared_ = true;
}
void NativeInput::publishGameplayMouseCaptureRequest() {
    std::lock_guard lock(mutex_);
    if (gameplayCapturePrepared_ && window_ && focused_ && !settingsOpen_ && !keyboardMenuInputBlocked() &&
        promptSource_.load(std::memory_order_acquire) == PromptInputSource::KeyboardMouse)
        gameplayCaptureRequested_ = true;
    gameplayCapturePrepared_ = false;
}
bool NativeInput::takeGameplayMouseCaptureRequest() {
    std::lock_guard lock(mutex_);
    const bool requested = gameplayCaptureRequested_;
    gameplayCaptureRequested_ = false;
    return requested;
}
void NativeInput::cancelGameplayMouseCaptureRequest() {
    std::lock_guard lock(mutex_);
    gameplayCapturePrepared_ = gameplayCaptureRequested_ = false;
}
bool NativeInput::completeLoadingMouseCapture() {
    std::lock_guard lock(mutex_);
    if (!loadingCapture_) return false;
    loadingCapture_ = false;
    ++menuEpoch_;
    mouseLook_ = window_ && focused_ && !settingsOpen_;
    clearMouseLocked();
    if (keys_[VK_SPACE]) {
        keys_[VK_SPACE] = false;
        if (heldKeys_) --heldKeys_;
    }
    return mouseLook_;
}
void NativeInput::setGuestMenuActive(bool active, bool dialogueChoicesActive) {
    std::lock_guard lock(mutex_);
    if (guestMenuContextKnown_ && guestMenuActive_ == active &&
        dialogueChoicesActive_ == dialogueChoicesActive) return;
    const bool dialogueChanged = (dialogueChoicesActive_ && !guestMenuActive_) != (dialogueChoicesActive && !active);
    if (dialogueChanged) {
        // A held shared key must not replay as a fresh choice or gameplay
        // action when its context changes. The physical release rearms it.
        for (const auto action : {KeyboardAction::PreviousDialogueChoice, KeyboardAction::NextDialogueChoice})
            for (const auto key : bindings_.keys[size_t(action)]) if (key && key < keys_.size() && keys_[key]) {
                capturedKeys_[key] = true; keys_[key] = false;
                if (heldKeys_) --heldKeys_;
            }
    }
    guestMenuContextKnown_ = true;
    cancelPowerRingLocked();
    guestMenuActive_ = active;
    dialogueChoicesActive_ = dialogueChoicesActive;
    if (dialogueChanged) updateBindingLabelsLocked();
    ++menuEpoch_;
    // A detent belongs to the UI/gameplay context in which it arrived. Never
    // replay a dialogue choice as a weapon switch when the dialogue closes.
    wheelPending_ = wheelRemainder_ = 0;
    wheelKey_ = 0;
    wheelNext_ = 0;
}
bool NativeInput::setMouseSensitivity(float sensitivity) {
    if (!isValidMouseSensitivity(sensitivity)) return false;
    std::lock_guard lock(mutex_);
    mouseSensitivity_ = sensitivity;
    return true;
}
float NativeInput::mouseSensitivity() {
    std::lock_guard lock(mutex_);
    return mouseSensitivity_;
}
void NativeInput::suppressMenuActivationKeysLocked() {
    cancelPowerRingLocked();
    const bool held = heldKeys_ || wheelPending_ || wheelKey_;
    for (size_t key = 0; key < keys_.size(); ++key) {
        capturedKeys_[key] = capturedKeys_[key] || keys_[key];
        keys_[key] = false;
    }
    heldKeys_ = 0;
    wheelPending_ = wheelRemainder_ = 0; wheelKey_ = 0;
    waitForControllerRelease_.fill(true);
    if (backgroundController_) {
        captureWasBlocked_ = true;
        std::lock_guard physicalLock(controllerMutex_);
        for (uint32_t user = 0; user < api_.hostCount; ++user)
            controllerFreshAfter_[user] = physicalSlots_[user].startedGeneration + 1;
    }
    if (held) ++menuEpoch_;
}
void NativeInput::suppressMenuActivationKeys() {
    std::lock_guard lock(mutex_);
    suppressMenuActivationKeysLocked();
}
KeyboardBindings NativeInput::keyboardBindings() {
    std::lock_guard lock(mutex_);
    return bindings_;
}
bool NativeInput::setKeyboardBindings(const KeyboardBindings& bindings) {
    if (!validKeyboardBindings(bindings)) return false;
    std::lock_guard lock(mutex_);
    bindings_ = bindings;
    updateBindingLabelsLocked();
    // The old held key must never keep an action active after its reassignment.
    clearKeysLocked();
    return true;
}
void NativeInput::updateBindingLabelsLocked() {
    const auto& bindings = bindings_;
    auto labels = Prompts::defaultBindingLabels();
    const auto key = [&](KeyboardAction action) {
        const auto& slots = bindings.keys[size_t(action)];
        return keyboardKeyPrompt(slots[0] ? slots[0] : slots[1]);
    };
    const auto mouseOrKey = [&](KeyboardAction action) {
        for (const auto assigned : bindings.keys[size_t(action)])
            if (isMouseBindingKey(assigned)) return keyboardKeyPrompt(assigned);
        return key(action);
    };
    const auto alternatives = [&](KeyboardAction action) {
        std::string result;
        for (const auto assigned : bindings.keys[size_t(action)]) if (assigned) {
            if (!result.empty()) result += "/";
            result += keyboardKeyPrompt(assigned);
        }
        return result.empty() ? std::string("-") : result;
    };
    const auto withMenu = [](std::string configured, const char* menu) {
        return configured == menu ? configured : configured + "/" + menu;
    };
    labels[0] = withMenu(key(KeyboardAction::Use), "E");
    labels[1] = key(KeyboardAction::Reload) + "/Esc";
    labels[2] = key(KeyboardAction::RedirectDarkling);
    labels[3] = withMenu(key(KeyboardAction::Jump), "Spc");
    labels[4] = key(KeyboardAction::ManifestDarkness);
    labels[5] = key(KeyboardAction::UseDarkness);
    labels[6] = mouseOrKey(KeyboardAction::FireLeft);
    labels[7] = mouseOrKey(KeyboardAction::FireRight);
    labels[8] = key(KeyboardAction::Crouch);
    labels[9] = alternatives(KeyboardAction::Zoom);
    labels[10] = withMenu(key(KeyboardAction::Pause), "Ent");
    labels[11] = withMenu(key(KeyboardAction::Journal), "Tab");
    labels[12] = key(KeyboardAction::PreviousPower) + "/^";
    labels[13] = key(KeyboardAction::NextPower) + "/v";
    labels[14] = key(KeyboardAction::PreviousWeapon) + "/<";
    labels[15] = key(KeyboardAction::NextWeapon) + "/>";
    labels[16] = key(KeyboardAction::PreviousPower) + "/" + key(KeyboardAction::NextPower);
    labels[17] = key(KeyboardAction::PreviousWeapon) + "/" + key(KeyboardAction::NextWeapon);
    const std::array<std::string, 4> movement{
        key(KeyboardAction::MoveForward), key(KeyboardAction::MoveLeft),
        key(KeyboardAction::MoveBackward), key(KeyboardAction::MoveRight)};
    const bool compactMovement = std::all_of(movement.begin(), movement.end(), [](const auto& value) { return value.size() == 1; });
    labels[18] = movement[0];
    for (size_t i = 1; i < movement.size(); ++i) labels[18] += (compactMovement ? "" : "/") + movement[i];
    labels[20] = compactMovement ? labels[18] + "/Mse" : labels[18];
    labels[21] = key(KeyboardAction::Crouch) + "/" + key(KeyboardAction::Zoom);
    auto gameplayLabels = labels;
    // The original HUD owns gameplay prompts. Its B icon describes the
    // configured Reload action. Keep the fixed Back/Pause alternatives in
    // the menu/Controls label snapshot.
    gameplayLabels[0] = key(KeyboardAction::Use);
    gameplayLabels[1] = key(KeyboardAction::Reload);
    gameplayLabels[3] = key(KeyboardAction::Jump);
    gameplayLabels[10] = key(KeyboardAction::Pause);
    gameplayLabels[11] = key(KeyboardAction::Journal);
    gameplayLabels[12] = key(KeyboardAction::PreviousPower);
    gameplayLabels[13] = key(KeyboardAction::NextPower);
    gameplayLabels[14] = key(KeyboardAction::PreviousWeapon);
    gameplayLabels[15] = key(KeyboardAction::NextWeapon);
    if (dialogueChoicesActive_ && !guestMenuActive_) {
        const auto previous = key(KeyboardAction::PreviousDialogueChoice);
        const auto next = key(KeyboardAction::NextDialogueChoice);
        labels[12] = gameplayLabels[12] = previous;
        labels[13] = gameplayLabels[13] = next;
        labels[16] = gameplayLabels[16] = previous + "/" + next;
    }
    Prompts::setBindingLabels(std::move(labels), std::move(gameplayLabels));
}
MenuCursorSnapshot NativeInput::menuCursor() {
    std::lock_guard lock(mutex_);
    return {lastMenuX_, lastMenuY_, window_ && focused_ && !settingsOpen_ && !keyboardMenuInputBlocked() && !mouseLook_ && !loadingCapture_ && haveMenuPos_,
            keys_[VK_LBUTTON], menuMovement_, menuPresses_, menuEpoch_};
}
bool NativeInput::guestMenuAllowsPointer() {
    std::lock_guard lock(mutex_);
    return !guestMenuContextKnown_ || guestMenuActive_;
}
PowerRingView NativeInput::powerRingView() {
    if (!ringActive_.load(std::memory_order_relaxed)) return {};
    std::lock_guard lock(mutex_);
    return powerRing_.view();
}
void NativeInput::observePowers(Memory& owner, uint32_t state) {
    if (!ringActive_.load(std::memory_order_relaxed)) return;
    std::lock_guard lock(mutex_);
    if (!powerRing_.active()) return;
    // Original 821CB398 cycles the four low bits of +7660 and stores the
    // selected index at +7657. The other two unlocks are passive abilities.
    if (!state || !guestSpan(owner, state, 7661, false)) return cancelPowerRingLocked();
    powerRing_.observe(state, *PPCGuestPointer(owner.base(), state + 7660),
                       *PPCGuestPointer(owner.base(), state + 7657));
    ringActive_.store(powerRing_.active(), std::memory_order_relaxed);
}
void NativeInput::powerKeyLocked(unsigned key, bool down) {
#ifdef _WIN32
    const auto& slots = bindings_.keys[size_t(KeyboardAction::PowerRing)];
    if (key != slots[0] && key != slots[1]) return;
    if (down) {
        if (!powerRing_.view().open && mouseLook_ && guestMenuContextKnown_ &&
            !guestMenuActive_ && !dialogueChoicesActive_ && !keyboardMenuInputBlocked()) {
            mouseX_ = mouseY_ = 0;
            mouseHistory_ = {};
            mousePending_ = false;
            powerRing_.begin();
            ringActive_.store(true, std::memory_order_relaxed);
        }
    } else if (!keys_[slots[0]] && !keys_[slots[1]]) {
        powerRing_.finish(api_.ticks());
        ringActive_.store(powerRing_.active(), std::memory_order_relaxed);
    }
#endif
}
void NativeInput::mouseMotion(LONG dx, LONG dy) {
    std::lock_guard lock(mutex_);
    if (!mouseLook_ || !focused_ || settingsOpen_ || !window_ || (!dx && !dy)) return;
    promptSource_.store(PromptInputSource::KeyboardMouse, std::memory_order_release);
    keyboardMouseEvent_ = true;
    if (powerRing_.view().open) {
        powerRing_.motion(dx, dy);
        ++counters_.mouseEvents;
        return;
    }
    // Keep even LONG_MIN and multiple maximum-sized packets exact. The very
    // large bound only protects an unconsumed accumulator from integer overflow.
    constexpr int64_t limit = int64_t(1) << 52;
    mouseX_ = std::clamp(mouseX_ + int64_t(dx), -limit, limit);
    mouseY_ = std::clamp(mouseY_ + int64_t(dy), -limit, limit);
    if (smoothMouse())
        dark_mouse_report_us(mouseHistory_.data(), mouseTimestamp(), dx, dy);
    mousePending_ = true;
    ++counters_.mouseEvents;
}
MouseLookDelta NativeInput::consumeMouseLook(bool gameplay) {
    std::lock_guard lock(mutex_);
    MouseLookDelta result{0, 0, mouseSensitivity_, mouseEpoch_};
    if (window_ && focused_ && !settingsOpen_ && mouseLook_) {
        result.x = mouseX_;
        result.y = mouseY_;
        if (smoothMouse() && mousePending_) {
            if (gameplay && !guestMenuActive_ && !dialogueChoicesActive_) {
                const auto due = dark_mouse_remainder_us(mouseHistory_.data(), mouseTimestamp());
                if (due.active) {
                    result.x -= due.x;
                    result.y -= due.y;
                    mouseX_ = due.x;
                    mouseY_ = due.y;
                    return result;
                }
            }
            mouseHistory_ = {};
        }
    }
    mouseX_ = mouseY_ = 0;
    mousePending_ = false;
    return result;
}
void NativeInput::stopVibrationLocked() {
    for (uint32_t user = 0; user < hostRumbling_.size(); ++user) {
        if (hostRumbling_[user]) {
            XINPUT_VIBRATION stop{};
            physicalVibration(user, stop);
            hostRumbling_[user] = false;
        }
    }
}
void NativeInput::attachWindow(HWND window) {
    std::lock_guard lock(mutex_);
    stopVibrationLocked();
    clearKeysLocked();
    resetPromptLocked();
    primaryController_ = -1;
    controllerClaimed_ = false;
    const bool hadDialogue = dialogueChoicesActive_ && !guestMenuActive_;
    guestMenuActive_ = guestMenuContextKnown_ = dialogueChoicesActive_ = false;
    if (hadDialogue) updateBindingLabelsLocked();
    window_ = window;
    focused_ = false;
    settingsOpen_ = false;
    captureWasBlocked_ = false;
    waitForControllerRelease_.fill(false);
}
void NativeInput::setSettingsOpen(bool open) {
    std::lock_guard lock(mutex_);
    if (settingsOpen_ == open) return;
    settingsOpen_ = open;
    clearKeysLocked();
    stopVibrationLocked();
    resetPromptLocked();
    // Save/Cancel may be pressed on any controller. Do not deliver that
    // held button to the original menu when the panel releases ownership.
    waitForControllerRelease_.fill(true);
    if (backgroundController_) {
        std::lock_guard physicalLock(controllerMutex_);
        for (uint32_t user = 0; user < api_.hostCount; ++user)
            controllerFreshAfter_[user] = physicalSlots_[user].startedGeneration + 1;
    }
}
bool NativeInput::windowMessage(HWND window, UINT message, WPARAM key, LPARAM detail) {
    std::lock_guard lock(mutex_);
    if (!window_ || window_ != window) return false;
    if (message == WM_ACTIVATEAPP || message == WM_SETFOCUS || message == WM_KILLFOCUS) {
        const bool wasFocused = focused_;
        focused_ = message == WM_SETFOCUS || (message == WM_ACTIVATEAPP && key != 0);
        if (!focused_) {
            cancelKeyboardMenuCapture();
            clearKeysLocked();
            stopVibrationLocked();
            resetPromptLocked();
            if (backgroundController_) {
                std::lock_guard physicalLock(controllerMutex_);
                for (uint32_t user = 0; user < api_.hostCount; ++user)
                    controllerFreshAfter_[user] = physicalSlots_[user].startedGeneration + 1;
            }
        } else if (!wasFocused && backgroundController_) {
            std::lock_guard physicalLock(controllerMutex_);
            for (uint32_t user = 0; user < api_.hostCount; ++user)
                controllerFreshAfter_[user] = physicalSlots_[user].startedGeneration + 1;
        }
    } else if (message == WM_NCDESTROY) {
        cancelKeyboardMenuCapture();
        clearKeysLocked();
        stopVibrationLocked();
        resetPromptLocked();
        const bool hadDialogue = dialogueChoicesActive_ && !guestMenuActive_;
        guestMenuActive_ = guestMenuContextKnown_ = dialogueChoicesActive_ = false;
        if (hadDialogue) updateBindingLabelsLocked();
        window_ = nullptr;
        focused_ = false;
    } else if (message == WM_CAPTURECHANGED) {
        mouseLook_ = false;
        gameplayCapturePrepared_ = gameplayCaptureRequested_ = loadingCapture_ = false;
        clearMouseLocked();
        resetPromptLocked();
    } else if (focused_ && !settingsOpen_) {
        const unsigned mouseKey = mouseMessageKey(message, key);
        if (mouseKey) {
            const bool down = message == WM_LBUTTONDOWN || message == WM_RBUTTONDOWN ||
                              message == WM_MBUTTONDOWN || message == WM_XBUTTONDOWN;
            // Track the slot's activation click too, so capture waits for its
            // release before assigning a new mouse button.
            const bool consumed = keyboardMenuKeyEvent(mouseKey, down);
            if (consumed || capturedKeys_[mouseKey]) {
                capturedKeys_[mouseKey] = down;
                if (keys_[mouseKey]) { keys_[mouseKey] = false; if (heldKeys_) --heldKeys_; }
                return true; // Never replay an assigned or suppressed held click.
            }
            if (mouseKey == VK_LBUTTON) {
                const int x = int(short(LOWORD(detail))), y = int(short(HIWORD(detail)));
                if (!haveMenuPos_ || x != lastMenuX_ || y != lastMenuY_) ++menuMovement_;
                lastMenuX_ = x; lastMenuY_ = y; haveMenuPos_ = true;
                if (down && !keys_[mouseKey]) ++menuPresses_;
            }
            if (down != keys_[mouseKey]) {
                keys_[mouseKey] = down;
                powerKeyLocked(mouseKey, down);
                if (down) ++heldKeys_;
                else if (heldKeys_) --heldKeys_;
            }
            if (down) {
                keyboardMouseEvent_ = true;
                promptSource_.store(PromptInputSource::KeyboardMouse, std::memory_order_release);
            }
            return message == WM_XBUTTONDOWN || message == WM_XBUTTONUP;
        }
        if (message == WM_MOUSEWHEEL && keyboardMenuWheelEvent(GET_WHEEL_DELTA_WPARAM(key))) {
            wheelPending_ = wheelRemainder_ = 0; wheelKey_ = 0;
            wheelNext_ = 0;
            return true;
        }
        if ((message == WM_KEYDOWN || message == WM_SYSKEYDOWN ||
             message == WM_KEYUP || message == WM_SYSKEYUP) && key < keys_.size())
        {
            const bool down = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
            const bool consumed = keyboardMenuKeyEvent(unsigned(key), down,
                (detail & (LPARAM(1) << 30)) != 0, (detail & (LPARAM(1) << 29)) != 0);
            if (consumed || capturedKeys_[key]) {
                capturedKeys_[key] = down;
                if (keys_[key]) { keys_[key] = false; if (heldKeys_) --heldKeys_; }
                return true; // Never replay an assigned/cancelled held key.
            }
            // Host shortcuts still own their chord. If Alt is bound, retire
            // its gameplay press until release while allowing the window
            // procedure to handle fullscreen, closing and system menus.
            if (down && (detail & (LPARAM(1) << 29)) &&
                (key == VK_RETURN || key == VK_F4 || key == VK_SPACE || key == VK_TAB)) {
                capturedKeys_[VK_MENU] = capturedKeys_[VK_MENU] || keys_[VK_MENU];
                if (keys_[VK_MENU]) { keys_[VK_MENU] = false; if (heldKeys_) --heldKeys_; }
                // The matching Alt release is suppressed. If it was the last
                // held ring binding, discard the hover without selecting it.
                const auto& ring = bindings_.keys[size_t(KeyboardAction::PowerRing)];
                if (powerRing_.view().open && !keys_[ring[0]] && !keys_[ring[1]])
                    cancelPowerRingLocked();
                return false;
            }
            if (down && !keys_[key] && (detail & (LPARAM(1) << 30))) return false;
            if (down != keys_[key]) {
                if (key == VK_ESCAPE && down) escapePauses_ = mouseLook_ && !guestMenuActive_;
                keys_[key] = down;
                powerKeyLocked(unsigned(key), down);
                if (down) heldKeys_ = (std::min)(heldKeys_ + 1, uint32_t(keys_.size()));
                else heldKeys_ = heldKeys_ ? heldKeys_ - 1 : 0;
            }
            if (down) {
                keyboardMouseEvent_ = true;
                promptSource_.store(PromptInputSource::KeyboardMouse, std::memory_order_release);
            }
            // DefWindowProc opens the host system menu on Alt release. Bound
            // Alt belongs to gameplay, so consume both of its physical edges.
            if (key == VK_MENU && std::any_of(bindings_.keys.begin(), bindings_.keys.end(),
                [](const auto& slots) { return slots[0] == VK_MENU || slots[1] == VK_MENU; })) return true;
        }
        else if (message == WM_MOUSEWHEEL &&
                 (mouseLook_ || guestMenuActive_ || dialogueChoicesActive_ || !guestMenuContextKnown_)) {
            promptSource_.store(PromptInputSource::KeyboardMouse, std::memory_order_release);
            wheelRemainder_ += GET_WHEEL_DELTA_WPARAM(key);
            wheelPending_ = std::clamp(wheelPending_ + wheelRemainder_ / WHEEL_DELTA, -16, 16);
            wheelRemainder_ %= WHEEL_DELTA;
        }
        else if (message == WM_MOUSEMOVE) {
            const int x = int(short(LOWORD(detail))), y = int(short(HIWORD(detail)));
            if (!haveMenuPos_ || x != lastMenuX_ || y != lastMenuY_) {
                haveMenuPos_ = true;
                ++menuMovement_;
                lastMenuX_ = x; lastMenuY_ = y;
                keyboardMouseEvent_ = true;
                promptSource_.store(PromptInputSource::KeyboardMouse, std::memory_order_release);
            }
        }
    }
    return false;
}
XINPUT_GAMEPAD NativeInput::keyboardLocked() {
    XINPUT_GAMEPAD pad{};
    if (!window_ || !focused_ || settingsOpen_ || keyboardMenuInputBlocked()) {
        movementModifiers_.store(0, std::memory_order_release);
        return pad;
    }
    const bool dialogueContext = dialogueChoicesActive_ && !guestMenuActive_;
    const bool menuContext = guestMenuActive_ || (!mouseLook_ && !dialogueContext);
    const auto style = movementStyle();
    const bool modifiersActive = !menuContext && !dialogueContext && style != MovementStyle::Original;
    const auto now = api_.ticks();
    if (now >= wheelNext_) {
        if (wheelKey_) { wheelKey_ = 0; wheelNext_ = now + 20; }
        else if (wheelPending_) {
            wheelKey_ = wheelPending_ > 0 ? kMouseWheelUp : kMouseWheelDown;
            wheelPending_ += wheelPending_ > 0 ? -1 : 1;
            wheelNext_ = now + 40;
        }
    }
    const auto fixedMenuKey = [](unsigned key) {
        return key == VK_UP || key == VK_DOWN || key == VK_LEFT || key == VK_RIGHT ||
               key == VK_RETURN || key == VK_TAB || key == 'E' || key == VK_SPACE ||
               key == VK_BACK || key == VK_ESCAPE;
    };
    const auto down = [&](KeyboardAction action) {
        const bool dialogueAction = isDialogueBindingAction(action);
        if (dialogueAction && !dialogueContext) return false;
        // The original game also interprets power-direction bits as dialogue
        // navigation. Retire those actions so cleared/remapped choices stick.
        if (dialogueContext && (action == KeyboardAction::PreviousPower || action == KeyboardAction::NextPower ||
            action == KeyboardAction::PreviousWeapon || action == KeyboardAction::NextWeapon)) return false;
        const auto& binding = bindings_.keys[size_t(action)];
        const auto pressed = [&](unsigned key) {
            const bool held = isWheelBindingKey(key) ? key == wheelKey_ : key && keys_[key];
            if (!held) return false;
            if (dialogueAction) return true;
            if (modifiersActive && action == KeyboardAction::Zoom) {
                for (const auto assigned : bindings_.keys[size_t(KeyboardAction::Walk)])
                    if (key == assigned) return false;
            }
            if (dialogueContext) {
                if (isWheelBindingKey(key)) return false;
                for (const auto choice : {KeyboardAction::PreviousDialogueChoice, KeyboardAction::NextDialogueChoice})
                    for (const auto assigned : bindings_.keys[size_t(choice)]) if (key == assigned) return false;
            }
            return !(menuContext && fixedMenuKey(key)) &&
                   !(isMouseBindingKey(key) && (!mouseLook_ || guestMenuActive_));
        };
        return pressed(binding[0]) || pressed(binding[1]);
    };
    // Publish once per poll: a transient neutral store would let the movement
    // thread briefly miss a held modifier between the two atomic stores.
    movementModifiers_.store(modifiersActive && down(KeyboardAction::Walk) ? 1 : 0, std::memory_order_release);
    const struct { KeyboardAction action; WORD button; } buttons[] = {
        {KeyboardAction::Pause, XINPUT_GAMEPAD_START}, {KeyboardAction::Journal, XINPUT_GAMEPAD_BACK},
        {KeyboardAction::Use, XINPUT_GAMEPAD_A}, {KeyboardAction::Reload, XINPUT_GAMEPAD_B},
        {KeyboardAction::RedirectDarkling, XINPUT_GAMEPAD_X},
        {KeyboardAction::ManifestDarkness, XINPUT_GAMEPAD_LEFT_SHOULDER},
        {KeyboardAction::UseDarkness, XINPUT_GAMEPAD_RIGHT_SHOULDER},
        {KeyboardAction::Crouch, XINPUT_GAMEPAD_LEFT_THUMB}, {KeyboardAction::Zoom, XINPUT_GAMEPAD_RIGHT_THUMB},
        {KeyboardAction::PreviousWeapon, XINPUT_GAMEPAD_DPAD_LEFT},
        {KeyboardAction::NextWeapon, XINPUT_GAMEPAD_DPAD_RIGHT},
        {KeyboardAction::PreviousPower, XINPUT_GAMEPAD_DPAD_UP},
        {KeyboardAction::NextPower, XINPUT_GAMEPAD_DPAD_DOWN},
        {KeyboardAction::PreviousDialogueChoice, XINPUT_GAMEPAD_DPAD_UP},
        {KeyboardAction::NextDialogueChoice, XINPUT_GAMEPAD_DPAD_DOWN}
    };
    for (auto binding : buttons) if (down(binding.action)) pad.wButtons |= binding.button;
    // Fixed menu navigation survives even a completely unbound gameplay set.
    // Arrows can be assigned to movement without switching weapons in play.
    if (menuContext) {
        const struct { unsigned key; WORD button; } menu[] = {
            {VK_UP, XINPUT_GAMEPAD_DPAD_UP}, {VK_DOWN, XINPUT_GAMEPAD_DPAD_DOWN},
            {VK_LEFT, XINPUT_GAMEPAD_DPAD_LEFT}, {VK_RIGHT, XINPUT_GAMEPAD_DPAD_RIGHT},
            {VK_RETURN, XINPUT_GAMEPAD_START}, {VK_TAB, XINPUT_GAMEPAD_BACK},
            {'E', XINPUT_GAMEPAD_A}, {VK_SPACE, XINPUT_GAMEPAD_A}, {VK_BACK, XINPUT_GAMEPAD_B}};
        for (auto binding : menu) if (keys_[binding.key]) pad.wButtons |= binding.button;
    } else if (down(KeyboardAction::Jump)) pad.wButtons |= XINPUT_GAMEPAD_Y;
    if (keys_[VK_ESCAPE]) pad.wButtons |= escapePauses_ ? XINPUT_GAMEPAD_START : XINPUT_GAMEPAD_B;
    auto axis = [&](KeyboardAction negative, KeyboardAction positive) -> SHORT {
        if (down(negative) == down(positive)) return 0;
        return down(negative) ? -32768 : 32767;
    };
    pad.sThumbLX = axis(KeyboardAction::MoveLeft, KeyboardAction::MoveRight);
    pad.sThumbLY = axis(KeyboardAction::MoveBackward, KeyboardAction::MoveForward);
    pad.sThumbRX = axis(KeyboardAction::LookLeft, KeyboardAction::LookRight);
    pad.sThumbRY = axis(KeyboardAction::LookDown, KeyboardAction::LookUp);
    pad.bLeftTrigger = down(KeyboardAction::FireLeft) ? 255 : 0;
    pad.bRightTrigger = down(KeyboardAction::FireRight) ? 255 : 0;
    if (menuContext && wheelKey_)
        pad.wButtons |= wheelKey_ == kMouseWheelUp ? XINPUT_GAMEPAD_DPAD_UP : XINPUT_GAMEPAD_DPAD_DOWN;
    return pad;
}
DWORD NativeInput::getState(Memory& owner, uint32_t user, uint32_t flags, uint32_t output) {
    if (user >= slots_.size() || flags != 0 || !guestSpan(owner, output, 16, true))
        return ERROR_INVALID_PARAMETER;
    auto lock = StallProfiler::lock(mutex_, "NativeInput::getState input mutex");
    ++counters_.polls;
    if (user != 0) {
        memset(PPCGuestPointer(owner.base(), output), 0, 16);
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    const bool capturingKey = keyboardMenuInputBlocked();
    if (capturingKey) suppressMenuActivationKeysLocked();
    else if (captureWasBlocked_) {
        captureWasBlocked_ = false;
        // A neutral poll started during capture cannot release suppression
        // afterward. Require a poll started after this ownership transition.
        std::lock_guard physicalLock(controllerMutex_);
        for (uint32_t slot = 0; slot < api_.hostCount; ++slot)
            controllerFreshAfter_[slot] = physicalSlots_[slot].startedGeneration + 1;
    }
    XINPUT_STATE state{};
    uint64_t physicalGeneration = 0;
    uint32_t hostUser = 0;
    DWORD status = primaryStateLocked(state, physicalGeneration, hostUser);
    // Focus requires a poll started after the ownership change, rather than
    // replaying a cached/in-flight sample. A fresh held button still reaches
    // the game as it did with synchronous XInput, including a newly hotplugged
    // pad. Neutral-release suppression remains specific to menus/settings.
    if (physicalGeneration < controllerFreshAfter_[hostUser]) state.Gamepad = {};
    bool keyboard = user == 0 && window_;
    auto& slot = slots_[user];
    if (status != ERROR_SUCCESS && !(status == ERROR_DEVICE_NOT_CONNECTED && keyboard)) {
        memset(PPCGuestPointer(owner.base(), output), 0, 16);
        if (slot.connected) fprintf(stderr, "[Input] user=%u disconnected status=%u\n", user, unsigned(status));
        slot.connected = false;
        updatePromptSourceLocked(user, XINPUT_GAMEPAD{}, false, false);
        return status;
    }
    if (status != ERROR_SUCCESS) state = {};
    if (waitForControllerRelease_[hostUser]) {
        const auto& pad = state.Gamepad;
        const bool neutral = !pad.wButtons &&
            pad.bLeftTrigger <= XINPUT_GAMEPAD_TRIGGER_THRESHOLD && pad.bRightTrigger <= XINPUT_GAMEPAD_TRIGGER_THRESHOLD &&
            std::abs(int(pad.sThumbLX)) <= XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE &&
            std::abs(int(pad.sThumbLY)) <= XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE &&
            std::abs(int(pad.sThumbRX)) <= XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE &&
            std::abs(int(pad.sThumbRY)) <= XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE;
        if (!settingsOpen_ && !capturingKey && (!window_ || focused_) && neutral &&
            physicalGeneration >= controllerFreshAfter_[hostUser]) waitForControllerRelease_[hostUser] = false;
        state.Gamepad = {};
    }
    // Classify the raw physical pad before keyboard merge: merged guest bits
    // must never read back as controller activity (virtual keyboard safety).
    // Cached held-key count keeps this O(1); no 256-key scan per guest poll.
    if (settingsOpen_ || (window_ && !focused_)) {
        resetPromptLocked();
    } else {
        bool keyboardMouseActive = false;
        if (user == 0 && window_) {
            keyboardMouseActive = heldKeys_ != 0 || keyboardMouseEvent_ || mousePending_ || wheelPending_ != 0 ||
                wheelKey_ != 0 || wheelRemainder_ != 0;
        }
        updatePromptSourceLocked(user, state.Gamepad, status == ERROR_SUCCESS, keyboardMouseActive,
            api_.playStation && api_.playStation(hostUser));
        if (user == 0) keyboardMouseEvent_ = false;
    }
    if (keyboard) mergeKeyboard(state.Gamepad, keyboardLocked());
    else movementModifiers_.store(0, std::memory_order_release);
    if (keyboard && powerRing_.active()) {
        if (state.Gamepad.wButtons & (XINPUT_GAMEPAD_DPAD_UP | XINPUT_GAMEPAD_DPAD_DOWN |
            XINPUT_GAMEPAD_START | XINPUT_GAMEPAD_BACK)) cancelPowerRingLocked();
        else if (powerRing_.next(api_.ticks())) state.Gamepad.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
        ringActive_.store(powerRing_.active(), std::memory_order_relaxed);
    }
    // Windows focus suppresses all input, including physical controllers.
    // Caps still report the attached device; returning neutral avoids inventing
    // a disconnect whenever the user switches to another application.
    if (settingsOpen_ || capturingKey || (window_ && !focused_)) state.Gamepad = {};
    bool changed = !slot.connected || memcmp(&slot.previous, &state.Gamepad, sizeof(state.Gamepad)) != 0;
    if (changed) { ++slot.packet; ++counters_.changes; }
    if (!slot.connected)
        fprintf(stderr, "[Input] user=%u connected source=%s\n", user,
                status == ERROR_SUCCESS ? (api_.playStation && api_.playStation(hostUser) ?
                    (keyboard ? "DualSense+keyboard" : "DualSense") : (keyboard ? "XInput+keyboard" : "XInput")) : "keyboard");
    slot.connected = true;
    slot.previous = state.Gamepad;
    ++counters_.connected;
    const XINPUT_GAMEPAD neutral{};
    if (memcmp(&neutral, &state.Gamepad, sizeof(neutral)) != 0) ++counters_.nonneutral;
    owner.write32(output, slot.packet);
    writeGamepad(PPCGuestPointer(owner.base(), output) + 4, state.Gamepad);
    return ERROR_SUCCESS;
}
DWORD NativeInput::getCapabilities(Memory& owner, uint32_t user, uint32_t flags, uint32_t output) {
    if (user >= slots_.size() || (flags & ~XINPUT_FLAG_GAMEPAD) || !guestSpan(owner, output, 20, true))
        return ERROR_INVALID_PARAMETER;
    auto lock = StallProfiler::lock(mutex_, "NativeInput::getCapabilities input mutex");
    if (user != 0) {
        memset(PPCGuestPointer(owner.base(), output), 0, 20);
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    XINPUT_CAPABILITIES caps{};
    XINPUT_STATE state{};
    uint64_t generation = 0;
    uint32_t hostUser = 0;
    DWORD status = primaryStateLocked(state, generation, hostUser);
    if (status == ERROR_SUCCESS) status = physicalCapabilities(hostUser, flags, caps);
    bool keyboard = user == 0 && window_;
    if (status != ERROR_SUCCESS && !(status == ERROR_DEVICE_NOT_CONNECTED && keyboard)) {
        memset(PPCGuestPointer(owner.base(), output), 0, 20);
        return status;
    }
    if (status != ERROR_SUCCESS) {
        caps = {};
        caps.Type = XINPUT_DEVTYPE_GAMEPAD;
        caps.SubType = XINPUT_DEVSUBTYPE_GAMEPAD;
    }
    if (keyboard) {
        caps.Gamepad.wButtons |= 0xf3ff;
        caps.Gamepad.bLeftTrigger = caps.Gamepad.bRightTrigger = 255;
        caps.Gamepad.sThumbLX = caps.Gamepad.sThumbLY = caps.Gamepad.sThumbRX = caps.Gamepad.sThumbRY = -1;
    }
    auto* out = PPCGuestPointer(owner.base(), output);
    out[0] = caps.Type; out[1] = caps.SubType;
    write16(out + 2, caps.Flags);
    writeGamepad(out + 4, caps.Gamepad);
    write16(out + 16, caps.Vibration.wLeftMotorSpeed);
    write16(out + 18, caps.Vibration.wRightMotorSpeed);
    return ERROR_SUCCESS;
}
DWORD NativeInput::setState(Memory& owner, uint32_t user, uint32_t flags, uint32_t input) {
    if (user >= slots_.size() || flags != 0 || !guestSpan(owner, input, 4, false))
        return ERROR_INVALID_PARAMETER;
    auto lock = StallProfiler::lock(mutex_, "NativeInput::setState input mutex");
    if (user != 0) return ERROR_DEVICE_NOT_CONNECTED;
    XINPUT_VIBRATION vibration{read16(PPCGuestPointer(owner.base(), input)), read16(PPCGuestPointer(owner.base(), input) + 2)};
    bool requested = vibration.wLeftMotorSpeed || vibration.wRightMotorSpeed;
    if (settingsOpen_ || (window_ && !focused_)) vibration = {};
    XINPUT_STATE state{};
    uint64_t generation = 0;
    uint32_t hostUser = 0;
    DWORD status = primaryStateLocked(state, generation, hostUser);
    if (status == ERROR_SUCCESS) {
        status = physicalVibration(hostUser, vibration);
        hostRumbling_[hostUser] = status == ERROR_SUCCESS && (vibration.wLeftMotorSpeed || vibration.wRightMotorSpeed);
    }
    if (status == ERROR_DEVICE_NOT_CONNECTED && user == 0 && window_)
        return requested ? ERROR_NOT_SUPPORTED : ERROR_SUCCESS;
    return status;
}
InputCounters NativeInput::counters() {
    std::lock_guard lock(mutex_);
    return counters_;
}
}
