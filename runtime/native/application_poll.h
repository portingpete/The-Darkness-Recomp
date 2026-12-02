#pragma once
#include <cstdint>
#include <string_view>

namespace DarkRecomp::Native {
// Issue #162. 825A4278 runs once per frame on the title's application system
// thread. While bit 0 of its object's [[+8]+4] word stays set, the original
// loop reads the clock, checks its own timeout, releases the object lock,
// pumps 822360B8 (two more guest locks) and reacquires the lock, with no
// delay. Its sibling loop above (lr 825A42E4) sleeps 10 ms per pass.
//
// On the console that thread owned a hardware thread. Here it is unpinned
// (thread_topology.h) and spends most of each frame in this loop: about 1.8
// million passes per second, three contended guest locks per pass, and a
// host core kept busy at any frame cap.
//
// After each pump returns at 825A4388 the thread holds none of those locks.
// In the application frame callback an empty pump can wait for the producer
// to publish work. A queued GPU fence still requires active polling.
enum class ApplicationPollMode { original, yield, notify };
inline constexpr uint32_t applicationPollPumpReturn = 0x825A4388;
inline constexpr uint32_t applicationFrameWaitReturn = 0x820DE1D4;
constexpr ApplicationPollMode applicationPollModeFrom(const char* value) {
    const std::string_view choice = value ? value : "";
    if (choice == "0") return ApplicationPollMode::original;
    if (choice == "notify") return ApplicationPollMode::notify;
    return ApplicationPollMode::yield;
}
// Only the repeated, unpaced call in 825A4278 participates in host scheduling.
constexpr bool applicationPollPass(bool insideWait, uint32_t returnAddress) {
    return insideWait && returnAddress == applicationPollPumpReturn;
}
}
