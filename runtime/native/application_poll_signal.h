#pragma once

#include "native_timed_wait.h"
#include <atomic>

namespace DarkRecomp::Native {
// A signal published between the guest's empty check and its host wait stays
// set. Only the owning frame callback may consume it; other callers yield.
class ApplicationPollSignal {
    HANDLE event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::atomic_flag claimed_{};
public:
    ~ApplicationPollSignal() { if (event_) CloseHandle(event_); }

    bool tryClaim() { return event_ && !claimed_.test_and_set(); }
    void release() { claimed_.clear(); }
    void publish() { if (event_) SetEvent(event_); }

    DWORD wait() const {
        // Recheck other guest state even when no producer publishes.
        constexpr int64_t oneMillisecond = -10000; // Relative 100-ns ticks.
        return nativeTimedWait(event_, FALSE, &oneMillisecond, TimerFallback::returnFailure);
    }
};
}
