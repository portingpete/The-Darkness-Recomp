#pragma once
#include <atomic>
#include <cstdint>
#include <cstdio>

struct PPCContext;
extern "C" {
extern bool DarkMacGuestThreadDispatchTraceEnabled; // Configured once before guest threads.
void DarkMacTraceGuestThreadDispatch(const PPCContext *, uint32_t target) noexcept;
}

namespace DarkRecomp::Native::GuestThreadDispatchTrace {
inline constexpr uint32_t capacity = 256;
bool configure(bool requested) noexcept;
void printSummary(FILE *) noexcept; // Main only; independent atomic snapshot, not a quiescence claim.
namespace Detail {
constexpr uint8_t siteIndex(uint64_t lr) noexcept {
    return lr == 0x821FBB58 ? 0 : lr == 0x821FBB6C ? 1 : lr == 0x821FBB80 ? 2 : 255;
}
struct FpState { uint64_t control = 0, status = 0; };
struct Input { uint64_t lr = 0, object = 0, argument = 0, table = 0, result = 0; uint32_t target = 0; };
struct Record {
    Input input;
    uint32_t sequence = 0, siteOffset = 0;
    bool tableKnown = false, resultKnown = false;
    uint64_t tid = 0;
    int threadIdResult = -1, qosResult = -1;
    uint32_t requestedClass = 0;
    int relativePriority = 0;
    FpState fpBefore, fpAfterGetters;
};
struct Backend {
    void *context = nullptr;
    FpState (*fp)(void *) noexcept = nullptr;
    void (*restoreFp)(void *, FpState) noexcept = nullptr;
    int (*getError)(void *) noexcept = nullptr;
    void (*setError)(void *, int) noexcept = nullptr;
    uint64_t (*threadId)(void *, int &) noexcept = nullptr;
    int (*qos)(void *, uint32_t &, int &) noexcept = nullptr;
    bool (*emit)(void *, const Record &) noexcept = nullptr;
};
struct LocalState { uint8_t seen = 0; };
struct Summary {
    uint32_t claimed = 0;
    uint64_t emitted = 0, logFailures = 0, overflow = 0, fpChanges = 0, fpRestoreFailures = 0;
};
class Recorder {
public:
    bool capture(const Input &, LocalState &, const Backend &) noexcept;
    Summary summary() const noexcept;
private:
    std::atomic<uint32_t> claimed_{0};
    std::atomic<uint64_t> emitted_{0}, logFailures_{0}, overflow_{0}, fpChanges_{0}, fpRestoreFailures_{0};
};
bool observeContext(Recorder &, LocalState &, const PPCContext &, uint32_t, const Backend &) noexcept;
} // namespace Detail
} // namespace DarkRecomp::Native::GuestThreadDispatchTrace
