#if defined(__APPLE__)
#include <intrin.h>
#endif
#include "stall_profiler.h"
#include "mouse_look.h"
#include "runtime.h"
#include "ppc_recomp_shared.h"
#include <bit>
#include <cstdio>
#include <cstdlib>

namespace {
using namespace DarkRecomp::Native;
struct MouseCommand {
    uint8_t* base;
    uint32_t client;
    MouseLookPacket packet;
    bool reached = false;
};
thread_local MouseCommand* activeMouseCommand = nullptr;
struct ScopedMouseCommand {
    MouseCommand* previous = activeMouseCommand;
    explicit ScopedMouseCommand(MouseCommand& command) { activeMouseCommand = &command; }
    ~ScopedMouseCommand() { activeMouseCommand = previous; }
};
struct MouseStream {
    uint8_t* base = nullptr;
    uint32_t client = 0;
    uint64_t epoch = 0;
    MouseLookQuantizer quantizer;
};
thread_local MouseStream stream;
bool probeEnabled() {
    static const bool enabled = [] {
        const char* setting = std::getenv("DARK_MOUSE_LOOK_PROBE");
        return setting && setting[0] == '1' && setting[1] == '\0';
    }();
    return enabled;
}
bool controllerLookCadenceEnabled() {
    static const bool enabled = [] {
        const char* setting = std::getenv("DARK_CONTROLLER_LOOK_CADENCE");
        return !(setting && setting[0] == '0' && setting[1] == '\0');
    }();
    return enabled;
}
bool mouseCameraCadenceEnabled() {
    static const bool enabled = [] {
        const char* setting = std::getenv("DARK_MOUSE_CAMERA_CADENCE");
        return setting && setting[0] == '1' && setting[1] == '\0';
    }();
    return enabled;
}
struct ScopedMathMode {
    unsigned saved = _mm_getcsr();
    ScopedMathMode() { _mm_setcsr(saved & ~(_MM_ROUND_MASK | _MM_FLUSH_ZERO_MASK | _MM_DENORMALS_ZERO_MASK)); }
    ~ScopedMathMode() { _mm_setcsr(saved); }
};
uint32_t playerDialogueState(PPCContext& ctx, uint8_t* base, uint32_t client) {
    const auto playerId = PPC_LOAD_U32(client + 536); // Original 823ED948; +540 is the camera actor.
    if (!playerId || playerId > 0xffff || (PPC_LOAD_U32(client + 516) & 0x20)) return 0;
    // Use the client's original actor lookup, including its predicted-object
    // chain. Server state and the camera actor can describe a different NPC.
    auto lookup = ctx;
    lookup.r3.u64 = client; lookup.r4.u64 = playerId;
    sub_8249D618(lookup, base); // Both supported client tables' virtual +284.
    const auto actor = lookup.r3.u32;
    if (!actor || uint64_t(actor) + 400 > PPC_MEMORY_SIZE) return 0;
    const auto state = PPC_LOAD_U32(actor + 396);
    if (!state || uint64_t(state) + 4298 > PPC_MEMORY_SIZE || PPC_LOAD_U32(state + 16) != actor) return 0;
    return state;
}
}

// The original relative-look function has already selected its camera route and
// flushed pending control flags here. Override only our scoped mouse command,
// before its zero test and original type-2 construction/enqueue. All game,
// controller and script calls retain the original sensitivity calculation.
void ApplyNativeMouseLookMidAsmHook(PPCRegister& client, PPCRegister& stack,
                                   PPCRegister& pitch, PPCRegister& yaw) {
    auto* command = activeMouseCommand;
    if (!command || command->client != client.u32 || !DarkRecomp::Native::memory ||
        command->base != DarkRecomp::Native::memory->base()) return;
    auto* base = command->base;
    pitch.f64 = command->packet.pitch;
    yaw.f64 = command->packet.yaw;
    PPC_STORE_U32(stack.u32 + 92, std::bit_cast<uint32_t>(float(pitch.f64)));
    PPC_STORE_U32(stack.u32 + 96, std::bit_cast<uint32_t>(float(yaw.f64)));
    command->reached = true;
}

extern "C" PPC_FUNC(__imp__sub_823FC650);
extern "C" PPC_FUNC(__imp__sub_823FCF68);
extern "C" double dark_controller_look_minimum(double, float);
PPC_FUNC(sub_823FC650) {
    DarkRecomp::Native::StallProfiler::Scope stallProfile(DarkRecomp::Native::StallProfiler::Section::Guest, __func__, 0x823FC650u, uint32_t(ctx.lr));
    const uint32_t client = ctx.r3.u32, caller = uint32_t(ctx.lr);
    // The camera update at 823F9B4C uses a 1/120 s minimum on the shared look
    // clock. Lower its threshold for a normal player view and leave the 50 ms
    // periodic caller at 823FC99C on the original path.
    if (caller == 0x823F9B50 && controllerLookCadenceEnabled() && memory && base == memory->base() && client &&
        uint64_t(client) + 8980 <= PPC_MEMORY_SIZE &&
        (PPC_LOAD_U32(client) == 0x820807E0 || PPC_LOAD_U32(client) == 0x82081BF0) &&
        static_cast<int32_t>(PPC_LOAD_U32(client + 8976)) < 0 &&
        !(PPC_LOAD_U8(client + 8816) & 6) && !(PPC_LOAD_U32(client + 516) & 0x60) &&
        !PPC_LOAD_U32(client + 7360))
        ctx.f1.f64 = dark_controller_look_minimum(ctx.f1.f64,
            std::bit_cast<float>(PPC_LOAD_U32(client + 424)));
    __imp__sub_823FC650(ctx, base);
    // Drain fresh physical motion before the original camera samples its pose.
    // Only the periodic call establishes the active client, menu state and
    // capture. Both callers share one accumulator and fractional remainder.
    const bool camera = caller == 0x823F9B50;
    if ((!camera && caller != 0x823FC9A0) || !DarkRecomp::Native::memory ||
        base != DarkRecomp::Native::memory->base() || !client ||
        uint64_t(client) + 8980 > PPC_MEMORY_SIZE) return;
    if (camera && (!mouseCameraCadenceEnabled() || stream.base != base || stream.client != client ||
                   !nativeInput().mouseLookPending() || static_cast<int32_t>(PPC_LOAD_U32(client + 8976)) >= 0 ||
                   PPC_LOAD_U32(client + 608) || PPC_LOAD_U32(client + 520) != 3)) return;
    const uint32_t vtable = PPC_LOAD_U32(client);
    if (vtable != 0x820807E0 && vtable != 0x82081BF0) return;
    const bool normalView = !(PPC_LOAD_U8(client + 8816) & 6) && !(PPC_LOAD_U32(client + 516) & 0x60);
    if (!camera) {
        // Original player OnMessage 821570E8 checks state+4296 (choice count) at
        // 8215B34C; +4297 is the selected choice. These HUD choices do not open
        // client+7360. Give their vertical input priority over wheel weapon binds.
        const auto dialogue = playerDialogueState(ctx, base, client);
        const auto choiceCount = dialogue ? PPC_LOAD_U8(dialogue + 4296) : 0;
        DarkRecomp::Native::nativeInput().setGuestMenuActive(PPC_LOAD_U32(client + 7360) != 0, choiceCount != 0);
        nativeInput().observePowers(*memory, normalView ? dialogue : 0);
        if (probeEnabled()) {
            const auto selected = dialogue ? PPC_LOAD_U8(dialogue + 4297) : 0;
            const auto context = (uint64_t(dialogue) << 16) | (uint64_t(choiceCount) << 8) | selected;
            static thread_local uint64_t previous = ~uint64_t(0);
            if (context != previous) {
                previous = context;
                std::fprintf(stderr, "[MouseDialogue] client=%08X state=%08X choices=%u selected=%u gui=%08X\n",
                    client, dialogue, unsigned(choiceCount), unsigned(selected), PPC_LOAD_U32(client + 7360));
            }
        }
    }
    const bool gameplay = normalView && PPC_LOAD_U32(client + 7360) == 0;
    const auto delta = nativeInput().consumeMouseLook(gameplay);
    if (stream.base != base || stream.client != client || stream.epoch != delta.epoch) {
        stream.quantizer.reset();
        stream.base = base; stream.client = client; stream.epoch = delta.epoch;
    }
    // Mode 2 routes relative look into an authored camera matrix before the
    // packet hook. Never feed placeholder arguments into that separate path.
    // The original update marks an active GUI (7360) in flag 0x40; the
    // command enqueue path rejects flag 0x20. Clear fractions even on an empty
    // tick so opening a menu cannot carry old motion into resumed gameplay.
    if (!gameplay) {
        stream.quantizer.reset();
        return;
    }
    if (!camera && nativeInput().completeLoadingMouseCapture() && probeEnabled())
        std::fprintf(stderr, "[MouseCaptureClientReady] tick=%llu client=%08X\n", GetTickCount64(), client);
    if (!delta.x && !delta.y) return;
    const ScopedMathMode mathMode;
    // The sign of the original vertical sensitivity carries the invert option;
    // its magnitude must not reintroduce controller speed scaling.
    const float vertical = std::bit_cast<float>(PPC_LOAD_U32(client + 8840));
    const auto packets = stream.quantizer.convert(delta, vertical < 0);
    unsigned submitted = 0;
    int64_t pitchUnits = 0, yawUnits = 0;
    for (unsigned i = 0; i < packets.count; ++i) {
        MouseCommand command{base, client, packets.packets[i]};
        const ScopedMouseCommand scope(command);
        // Separate context preserves the original periodic call's returned
        // registers. The guest relative-look function owns its normal stack.
        auto call = ctx;
        call.r3.u64 = client;
        call.f1.f64 = call.f2.f64 = 1;
        __imp__sub_823FCF68(call, base);
        if (!command.reached || call.r3.u32 == 0) { stream.quantizer.reset(); break; }
        ++submitted;
        pitchUnits += command.packet.pitch;
        yawUnits += command.packet.yaw;
    }
    if (probeEnabled()) {
        static std::atomic<unsigned> reports{0};
        if (reports.fetch_add(1, std::memory_order_relaxed) < 2048)
            std::fprintf(stderr, "[MouseLook] client=%08X dx=%lld dy=%lld sensitivity=%.6g invert=%u packets=%u submitted=%u rejected=%u pitchUnits=%lld yawUnits=%lld source=%s\n",
                client, static_cast<long long>(delta.x), static_cast<long long>(delta.y),
                delta.sensitivity, vertical < 0, packets.count, submitted, packets.rejected,
                static_cast<long long>(pitchUnits), static_cast<long long>(yawUnits), camera ? "camera" : "periodic");
    }
}
