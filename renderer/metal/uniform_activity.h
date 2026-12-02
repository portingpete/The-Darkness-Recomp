#pragma once
#include <cstdint>

#if defined(__OBJC__)
#import <Metal/Metal.h>
#include <cerrno>
#endif

namespace DarkRecomp::MetalUniformActivity {
inline constexpr unsigned helperCount = 7;
inline constexpr uint8_t allMask = 0x7f;
enum class Stage : uint8_t { vertex, fragment };
enum class BindingKind : uint8_t { buffer, other, unknown };
struct Activity {
    uint8_t known = 0, active = 0;
};
struct Prepared {
    uint8_t known = 0, active = 0, skipMask = 0;
};
constexpr Prepared prepare(const void *actualState, const void *factState, Activity activity) noexcept {
    if (!actualState || actualState != factState ||
        ((activity.known | activity.active) & ~allMask) || (activity.active & ~activity.known))
        return {};
    return {activity.known, activity.active, uint8_t(activity.known & ~activity.active)};
}
enum class Use : uint8_t { unknown, active, inactive };
constexpr Use classify(const void *actualState, const void *factState,
                       Activity activity, unsigned helper) noexcept {
    if (helper >= helperCount)
        return Use::unknown;
    const auto prepared = prepare(actualState, factState, activity);
    const auto bit = uint8_t(1u << helper);
    return !(prepared.known & bit) ? Use::unknown : (prepared.active & bit) ? Use::active : Use::inactive;
}
constexpr bool skipKnownInactive(bool requested, const void *actualState, const void *factState,
                                 Activity activity, unsigned helper) noexcept {
    return requested && classify(actualState, factState, activity, helper) == Use::inactive;
}
constexpr uint8_t stageMask(Stage stage) noexcept {
    return stage == Stage::vertex ? uint8_t{1}
         : stage == Stage::fragment ? uint8_t{0x7e} : uint8_t{0};
}
constexpr uint8_t helperMask(Stage stage, uint64_t index) noexcept {
    if (stage == Stage::vertex)
        return index == 3 ? uint8_t{1} : uint8_t{0};
    return stage == Stage::fragment && index >= 1 && index <= 6
               ? uint8_t(1u << unsigned(index)) : uint8_t{0};
}
// Complete stage arrays establish known absence. Only actual buffer entries
// occupy this namespace; textures/samplers with the same index are unrelated.
class Builder {
public:
    constexpr Builder(bool vertexKnown, bool fragmentKnown) noexcept {
        value_.known = uint8_t((vertexKnown ? 1u : 0u) | (fragmentKnown ? 0x7eu : 0u));
    }
    constexpr void observe(Stage stage, uint64_t index, BindingKind kind, bool used) noexcept {
        if (!stageMask(stage)) {
            value_ = {};
            return;
        }
        if (kind == BindingKind::other)
            return;
        if (kind != BindingKind::buffer) {
            value_.known &= uint8_t(~stageMask(stage));
            value_.active &= value_.known;
            return;
        }
        const auto bit = helperMask(stage, index);
        if (!(value_.known & bit))
            return;
        if (seen_ & bit) {
            value_.known &= uint8_t(~bit);
            value_.active &= uint8_t(~bit);
            return;
        }
        seen_ |= bit;
        if (used)
            value_.active |= bit;
    }
    constexpr Activity finish() const noexcept { return value_; }
private:
    Activity value_;
    uint8_t seen_ = 0;
};

#if defined(__OBJC__)
namespace Detail {
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
struct ObservationGuard {
    uint64_t control, status;
    int error;
    ObservationGuard() noexcept {
        asm volatile("mrs %0, fpcr\n\tmrs %1, fpsr" : "=r"(control), "=r"(status) :: "memory");
        error = errno;
    }
    ~ObservationGuard() noexcept {
        errno = error;
        asm volatile("msr fpcr, %0\n\tmsr fpsr, %1\n\tisb" :: "r"(control), "r"(status) : "memory");
    }
    ObservationGuard(const ObservationGuard &) = delete;
    ObservationGuard &operator=(const ObservationGuard &) = delete;
};
#endif
} // namespace Detail
// Called only by configured diagnostics at PSO creation. This copies scalar
// facts from the existing ArgumentInfo result; it retains no reflection data.
inline Activity fromReflection(MTLRenderPipelineReflection *reflection) noexcept {
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    Detail::ObservationGuard preserve;
#endif
    if (!reflection)
        return {};
    NSArray<id<MTLBinding>> *vertex = reflection.vertexBindings;
    NSArray<id<MTLBinding>> *fragment = reflection.fragmentBindings;
    Builder builder(vertex != nil, fragment != nil);
    const auto observe = [&](NSArray<id<MTLBinding>> *bindings, Stage stage) {
        for (id<MTLBinding> binding in bindings) {
            const auto type = binding.type;
            const auto kind = type == MTLBindingTypeBuffer ? BindingKind::buffer
                            : type == MTLBindingTypeTexture || type == MTLBindingTypeSampler
                                ? BindingKind::other : BindingKind::unknown;
            builder.observe(stage, uint64_t(binding.index), kind, binding.used);
        }
    };
    observe(vertex, Stage::vertex);
    observe(fragment, Stage::fragment);
    return builder.finish();
}
#endif
} // namespace DarkRecomp::MetalUniformActivity
