#include "application_poll.h"
#include "application_poll_signal.h"
#include "ppc_recomp_shared.h"

#include <windows.h>
#include <cstdio>
#include <cstdlib>

using namespace DarkRecomp::Native;

namespace {
const char* modeName(ApplicationPollMode mode) {
    switch (mode) {
    case ApplicationPollMode::original: return "original";
    case ApplicationPollMode::yield: return "yield";
    default: return "notify";
    }
}

ApplicationPollMode applicationPollMode() {
    static const ApplicationPollMode mode = [] {
        const auto selected = applicationPollModeFrom(std::getenv("DARK_APP_POLL"));
        std::fprintf(stderr, "[ApplicationPoll] mode=%s (DARK_APP_POLL=0 restores the original loop)\n",
            modeName(selected));
        return selected;
    }();
    return mode;
}
uint64_t qpcNow() {
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    return uint64_t(value.QuadPart);
}
uint64_t qpcFrequency() {
    static const uint64_t frequency = [] {
        LARGE_INTEGER value{};
        QueryPerformanceFrequency(&value);
        return uint64_t(value.QuadPart);
    }();
    return frequency;
}
// Per-thread state: 825A4278 normally runs only on the application system
// thread, but 820E2E50 can reach it from another thread as well.
struct PollState {
    bool insideWait = false;
    bool frameWait = false;
    bool sawFence = false;
    uint64_t parks = 0, timeouts = 0, lateWakes = 0;
    uint64_t waits = 0, passes = 0, yields = 0, reportStart = 0;
    unsigned reports = 0;
};
thread_local PollState poll;

ApplicationPollSignal& queueSignal() {
    static ApplicationPollSignal signal;
    return signal;
}

struct PollWaitScope {
    const bool previousInside = poll.insideWait;
    const bool previousFrameWait = poll.frameWait;
    const bool previousSawFence = poll.sawFence;
    const bool ownsSignal;

    explicit PollWaitScope(uint32_t caller)
        : ownsSignal(!previousInside && caller == applicationFrameWaitReturn &&
              applicationPollMode() == ApplicationPollMode::notify && queueSignal().tryClaim()) {
        poll.insideWait = true;
        poll.frameWait = ownsSignal;
    }
    ~PollWaitScope() {
        if (ownsSignal) queueSignal().release();
        poll.insideWait = previousInside;
        poll.frameWait = previousFrameWait;
        poll.sawFence = previousSawFence;
    }
};

void publish() {
    if (applicationPollMode() == ApplicationPollMode::notify) queueSignal().publish();
}

void waitForPublication() {
    const auto start = qpcNow();
    ++poll.parks;
    const DWORD result = queueSignal().wait();
    if (result == WAIT_TIMEOUT) ++poll.timeouts;
    if (result == WAIT_FAILED) poll.frameWait = false; // Yield on subsequent passes.
    if (qpcNow() - start > qpcFrequency() / 250) ++poll.lateWakes;
}

void report() {
    const auto now = qpcNow();
    if (!poll.reportStart) { poll.reportStart = now; return; }
    if (now - poll.reportStart < qpcFrequency() * 30 || poll.reports >= 32) return;
    ++poll.reports;
    std::fprintf(stderr, "[ApplicationPoll] tid=%u mode=%s seconds=%.1f waits=%llu passes=%llu yieldedToReadyThreads=%llu queueWaits=%llu queueTimeouts=%llu queueWaitsOver4ms=%llu\n",
        unsigned(GetCurrentThreadId()), modeName(applicationPollMode()),
        double(now - poll.reportStart) / double(qpcFrequency()), static_cast<unsigned long long>(poll.waits),
        static_cast<unsigned long long>(poll.passes), static_cast<unsigned long long>(poll.yields),
        static_cast<unsigned long long>(poll.parks), static_cast<unsigned long long>(poll.timeouts),
        static_cast<unsigned long long>(poll.lateWakes));
    poll.waits = poll.passes = poll.yields = poll.parks = poll.timeouts = poll.lateWakes = 0;
    poll.reportStart = now;
}
}

extern "C" PPC_FUNC(__imp__sub_825A4278);
PPC_FUNC(sub_825A4278) {
    ++poll.waits;
    report();
    PollWaitScope scope(uint32_t(ctx.lr));
    __imp__sub_825A4278(ctx, base);
}

extern "C" PPC_FUNC(__imp__sub_822360B8);
PPC_FUNC(sub_822360B8) {
    const bool pass = applicationPollPass(poll.insideWait, uint32_t(ctx.lr));
    if (pass) poll.sawFence = false;
    __imp__sub_822360B8(ctx, base);
    if (!pass) return;
    ++poll.passes;
    if (poll.frameWait && !poll.sawFence) {
        waitForPublication();
    } else if (applicationPollMode() != ApplicationPollMode::original && SwitchToThread()) {
        ++poll.yields;
    }
}

// The pump calls this guest fence query only after finding a queue entry.
// Preserve its result and keep polling while the GPU can make progress.
extern "C" PPC_FUNC(__imp__sub_8285D8E0);
PPC_FUNC(sub_8285D8E0) {
    if (ctx.lr == 0x8223612C) poll.sawFence = true;
    __imp__sub_8285D8E0(ctx, base);
}

// The submit path can link a new entry into the pump queue.
extern "C" PPC_FUNC(__imp__sub_82236248);
PPC_FUNC(sub_82236248) {
    __imp__sub_82236248(ctx, base);
    publish();
}

// 825A46A0 links a completed buffer and then signals its guest event.
extern "C" PPC_FUNC(__imp__sub_828A9F20);
PPC_FUNC(sub_828A9F20) {
    const bool returnedBuffer = ctx.lr == 0x825A478C;
    __imp__sub_828A9F20(ctx, base);
    if (returnedBuffer) publish();
}
