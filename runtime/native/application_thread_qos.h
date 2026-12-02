#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>

struct PPCContext;
namespace DarkRecomp::Native::ApplicationThreadQos {
inline constexpr uint32_t capacity = 16, callbackPc = 0x820DE068, targetClass = 33;
using Original = void (*)(PPCContext &, uint8_t *);
struct FpState { uint64_t control = 0, status = 0; };
struct Qos { int result = -1; uint32_t requestedClass = 0; int relative = 0; };
enum class Decline : uint32_t { none = 0, threadIdentity = 1, beforeGetter = 2 };
struct Result {
    uint32_t sequence = 0;
    uint64_t lr = 0, tableR30 = 0, objectR31 = 0, argumentR3 = 0, tid = 0;
    int threadIdResult = -1;
    Qos before, after;
    bool setAttempted = false;
    int setResult = -1;
    Decline declined = Decline::none;
    FpState hostBefore, hostAfterPolicy, hostAfterRestore;
    bool hostRestored = false;
};
struct PriorityEvent {
    uint32_t sequence=0, entry=0, argument=0, guestThreadAddress=0;
    uint64_t callerLr=0, requesterTid=0;
    int threadIdResult=-1, previous=0, priority=0;
    bool knownNonSelf=false, bypassed=false;
};
bool configure(bool requested) noexcept; // Exactly once before guest threads.
bool enabled() noexcept;
// Serializes the opt-in application's read/decision/host call/bookkeeping.
// Lock and unlock preserve the state at their OWN boundaries, so the original
// host call's legitimate FP/errno changes are not erased by unlock.
class PriorityLock {
public:
    PriorityLock();
    ~PriorityLock() noexcept;
    PriorityLock(const PriorityLock&)=delete;
    PriorityLock& operator=(const PriorityLock&)=delete;
    bool knownNonSelf(const void*,bool (*)(const void*) noexcept) const noexcept;
};
const Result *takePublication() noexcept; // Main only; immutable process-lifetime result, once each.
bool writePublication(FILE *, const Result &) noexcept; // Main only, after acquire-ready.
void invoke(PPCContext &, uint8_t *, Original); // Policy guard ends BEFORE original; exceptions propagate.
// Observe only the known application role. All nonmatching transitions retain
// the original host API; a bypass retains the original guest bookkeeping.
bool preserveNormalPriority(bool applicationRole, bool knownNonSelf, uint32_t entry,
    uint32_t argument, uint32_t guestThreadAddress, uint64_t callerLr,
    int previous, int priority) noexcept;
const PriorityEvent *takePriorityPublication() noexcept;
bool writePriorityPublication(FILE *, const PriorityEvent &) noexcept;
uint32_t priorityPublicationsDropped() noexcept;

namespace Detail {
// The known guest worker installs its canonical object before guest execution.
// The initial guest caller can still have a lazy/null canonical marker.
constexpr bool canonicalNonSelf(const void* current,const void* target) noexcept {
    return target && current!=target;
}
constexpr bool bypassNormalPriority(bool enabled, bool role, bool nonSelf,
    uint32_t entry, uint32_t argument, uint32_t guestThreadAddress,
    int previous, int priority) noexcept {
    return enabled && role && nonSelf && entry==0x821FBB00 && argument && guestThreadAddress &&
        previous==0 && priority==0;
}
class PriorityRecorder {
public:
    void record(PriorityEvent) noexcept;
    const PriorityEvent *takePublication() noexcept;
    uint32_t dropped() const noexcept { return dropped_.load(std::memory_order_relaxed); }
private:
    struct Slot { PriorityEvent result; std::atomic<bool> ready{false}; };
    std::array<Slot,capacity> slots_{};
    std::array<bool,capacity> taken_{};
    std::atomic<uint32_t> claimed_{0}, dropped_{0};
};
bool matches(const PPCContext &) noexcept;
struct LocalState { bool attempted = false; };
struct Backend {
    void *context = nullptr;
    FpState (*fp)(void *) noexcept = nullptr;
    void (*restoreFp)(void *, FpState) noexcept = nullptr;
    int (*getError)(void *) noexcept = nullptr;
    void (*setError)(void *, int) noexcept = nullptr;
    uint64_t (*threadId)(void *, int &) noexcept = nullptr;
    Qos (*getQos)(void *) noexcept = nullptr;
    int (*setInteractive)(void *) noexcept = nullptr;
};
class Recorder {
public:
    bool apply(const PPCContext &, LocalState &, const Backend &) noexcept;
    const Result *takePublication() noexcept; // One reader; never waits for unfinished writers.
private:
    struct Slot { Result result; std::atomic<bool> ready{false}; };
    std::array<Slot, capacity> slots_{};
    std::array<bool, capacity> taken_{}; // Main reader only.
    std::atomic<uint32_t> claimed_{0};
};
// This SAME dispatch skeleton is used by the production strong wrapper and
// fake-operation tests. No policy preservation scope can enclose original.
template<class Apply>
void invoke(bool requested, PPCContext &ctx, uint8_t *base, Original original, Apply &&apply) {
    if (requested && matches(ctx)) apply(ctx);
    original(ctx, base);
}
} // namespace Detail
} // namespace DarkRecomp::Native::ApplicationThreadQos
