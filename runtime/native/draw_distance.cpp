#include "draw_distance.h"
#include "runtime.h"
#include "ppc_recomp_shared.h"

#include <atomic>
#include <bit>
#include <cmath>
#include <limits>

namespace DarkRecomp::Native {
namespace {
std::atomic<unsigned> configuredDrawDistance{0};
std::atomic<unsigned> configuredModelLodDistance{1};

constexpr bool validModelLodDistance(unsigned n) noexcept { return n == 1 || n == 2 || n == 4; }
}

unsigned drawDistanceSetting() noexcept { return configuredDrawDistance.load(std::memory_order_relaxed); }

bool setDrawDistanceSetting(unsigned units) noexcept {
    if (!validDrawDistance(units)) return false;
    configuredDrawDistance.store(units, std::memory_order_relaxed);
    return true;
}

bool setModelLodDistance(unsigned multiplier) noexcept {
    if (!validModelLodDistance(multiplier)) return false;
    configuredModelLodDistance.store(multiplier, std::memory_order_relaxed);
    return true;
}

unsigned modelLodDistance() noexcept {
    return configuredModelLodDistance.load(std::memory_order_relaxed);
}

bool extendModelLodScale(float& scale, unsigned multiplier) noexcept {
    if (multiplier == 1 || !validModelLodDistance(multiplier) || !std::isfinite(scale) || scale <= 0)
        return false;
    const float adjusted = scale / float(multiplier);
    if (adjusted <= 0) return false;
    scale = adjusted;
    return true;
}

void applyDrawDistance(uint32_t& flags, float& genericSquared, float& objectSquared, unsigned units) noexcept {
    if (!units || !validDrawDistance(units)) return;
    const float limit = float(units) * float(units);
    auto shorten = [&](uint32_t bit, float& squared) {
        if (!(flags & bit) || !(squared <= limit)) { squared = limit; flags |= bit; }
    };
    shorten(kClientRangeGeneric, genericSquared);
    shorten(kClientRangeObject, objectSquared);
    flags |= kClientRangeAny;
}

bool nearbyLargeSurface(const ClientDrawBounds& b, const std::array<float, 3>& camera,
                        unsigned units, float authoredRange, float originDistanceSquared) noexcept {
    if (!units || !validDrawDistance(units) || !std::isfinite(originDistanceSquared) ||
        !(authoredRange > 0) || !std::isfinite(authoredRange)) return false;
    // The original engine compares squared origin distance, even for a large
    // surface. Preserve that decision when the level specifies a finite limit.
    if (authoredRange != std::numeric_limits<float>::max() &&
        originDistanceSquared > authoredRange * authoredRange) return false;
    bool large = false;
    float nearestSquared = 0;
    for (unsigned i = 0; i < 3; ++i) {
        const float lo = b.minimum[i], hi = b.maximum[i], eye = camera[i];
        if (!std::isfinite(lo) || !std::isfinite(hi) || !std::isfinite(eye) ||
            !(lo <= b.origin[i] && b.origin[i] <= hi)) return false;
        large |= hi - lo >= float(units);
        const float gap = eye < lo ? lo - eye : eye > hi ? eye - hi : 0.f;
        nearestSquared += gap * gap;
    }
    return large && nearestSquared <= float(units) * float(units);
}
}

// 82498C48 fills the client render context (r3) for the current view: enable
// bits at +80 and squared OnClientRender ranges at +88 (generic), +92
// (characters), +96 (engine paths), +100 (objects) and +104 (pickups), copied
// from the view's CWObject_WorldLOD settings. The caller then renders client
// objects with this context. Only the copy is shortened, so no game or save
// state changes and the setting applies from the next frame.
extern "C" PPC_FUNC(__imp__sub_82498C48);
PPC_FUNC(sub_82498C48) {
    const uint32_t context = ctx.r3.u32;
    __imp__sub_82498C48(ctx, base);
    const unsigned units = DarkRecomp::Native::drawDistanceSetting();
    if (!units) return;
    uint32_t flags = PPC_LOAD_U32(context + 80);
    float generic = std::bit_cast<float>(PPC_LOAD_U32(context + 88));
    float object = std::bit_cast<float>(PPC_LOAD_U32(context + 100));
    DarkRecomp::Native::applyDrawDistance(flags, generic, object, units);
    PPC_STORE_U32(context + 80, flags);
    PPC_STORE_U32(context + 88, std::bit_cast<uint32_t>(generic));
    PPC_STORE_U32(context + 100, std::bit_cast<uint32_t>(object));
}

void AdjustClientDrawRangeMidAsmHook(PPCRegister& clientObject, PPCRegister& flags,
                                     PPCRegister& category, PPCRegister& context,
                                     PPCRegister& distance, PPCRegister& limit) {
    using namespace DarkRecomp::Native;
    // 82498DE8 rejects by origin at 82498F24. Pier 19's watertile2 is
    // 6656 x 11008 units and its origin can be far offshore. Only reconsider
    // our extra cap, after the original character, pickup and path branches.
    if (!(distance.f64 > limit.f64) || (category.u32 & (0x20 | 0x08))) return;
    const bool physics = (category.u32 & 0x8000) != 0;
    if (!physics && (flags.u32 & 0x10)) return;
    const unsigned units = drawDistanceSetting();
    if (!units || limit.f64 != float(units) * float(units)) return;
    auto* base = memory->base();
    const uint32_t object = clientObject.u32;
    auto scalar = [&](uint32_t address) { return std::bit_cast<float>(PPC_LOAD_U32(address)); };
    // World AABB immediately follows the three transform copies. Keep the
    // common small-prop rejection cheap and preserve the original comparison.
    ClientDrawBounds box;
    for (unsigned i = 0; i < 3; ++i) {
        box.minimum[i] = scalar(object + 240 + i * 4);
        box.maximum[i] = scalar(object + 252 + i * 4);
    }
    if (box.maximum[0] - box.minimum[0] < units &&
        box.maximum[1] - box.minimum[1] < units &&
        box.maximum[2] - box.minimum[2] < units) return;
    const auto view = PPC_LOAD_U32(context.u32 + 4);
    std::array<float, 3> camera;
    for (unsigned i = 0; i < 3; ++i) {
        box.origin[i] = scalar(object + 128 + i * 4);
        camera[i] = scalar(view + 1808 + i * 4);
    }
    // 82498C48 copied the level's two unmodified ranges from this view.
    // Adjust only the temporary comparison operand for this object.
    if (nearbyLargeSurface(box, camera, units, scalar(view + (physics ? 2148 : 2136)), float(distance.f64)))
        limit.f64 = distance.f64;
}
