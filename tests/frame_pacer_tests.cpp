#include "app/windows/frame_pacer.h"
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <type_traits>
static void require(bool ok, const char* msg) { if (!ok) throw std::runtime_error(msg); }
int main() {
    try {
        static_assert(!std::is_copy_constructible_v<NativeFramePacer>, "pacer handle must not copy");
        static_assert(!std::is_copy_assignable_v<NativeFramePacer>, "pacer handle must not copy");
        static_assert(!std::is_copy_constructible_v<NativeTimerResolution>, "timer resolution must not copy");
        using Clock = NativeFramePacer::Clock;
        const auto epoch = Clock::time_point{} + std::chrono::seconds(1000);
        const auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::milliseconds(16));
        auto ticked = epoch + std::chrono::milliseconds(100);
        require(NativeFramePacer::resolveOverrun(ticked, epoch, period) == ticked, "future deadline moved");
        require(NativeFramePacer::resolveOverrun(epoch, epoch + std::chrono::milliseconds(5), period) == epoch, "single overrun lost phase");
        require(NativeFramePacer::resolveOverrun(epoch, epoch + period, period) == epoch + period, "boundary must resync");
        require(NativeFramePacer::resolveOverrun(epoch, epoch + std::chrono::milliseconds(50), period) == epoch + std::chrono::milliseconds(50), "multi-miss must resync");
        // Sequence: small miss retains cadence, long stall recovers with exactly one period and no burst.
        auto d = epoch;
        d += period;
        const auto d1 = d;
        require(NativeFramePacer::resolveOverrun(d1, epoch + std::chrono::milliseconds(5), period) == d1, "early tick moved");
        d = d1;
        d += period;
        const auto d2 = d;
        const auto now2 = d1 + std::chrono::milliseconds(18);
        require(NativeFramePacer::resolveOverrun(d2, now2, period) == d2, "small miss must preserve slot");
        require(d2 - d1 == period, "small miss broke cadence");
        d = d2;
        d += period;
        const auto d3 = d;
        require(d3 - d2 == period, "cadence step wrong");
        d += period;
        const auto d4tick = d;
        const auto nowStall = d3 + std::chrono::seconds(5);
        const auto d4 = NativeFramePacer::resolveOverrun(d4tick, nowStall, period);
        require(d4 == nowStall, "long stall must resync to now");
        auto d5 = d4;
        d5 += period;
        require(NativeFramePacer::resolveOverrun(d5, d4 + std::chrono::milliseconds(5), period) == d5, "post-stall tick moved");
        require(d5 - d4 == period, "post-stall recovery burst");
        // Observe the actual wake time. A late wake must not make the next
        // frame present immediately just because the old target is in the past.
        const auto render = std::chrono::milliseconds(3);
        auto wakeAfter = [&](Clock::duration late) {
            bool armed = false;
            const auto deadline = NativeFramePacer::paceFrame(epoch, epoch + render, period,
                [&](Clock::duration delay) {
                    require(!armed && delay == period - render, "incorrect timer request");
                    armed = true;
                    return epoch + render + delay + late;
                });
            require(armed, "early render skipped the timer");
            return deadline;
        };
        require(wakeAfter(Clock::duration{}) == epoch + period, "on-time wake moved phase");
        require(wakeAfter(period - Clock::duration{1}) == epoch + period, "short timer miss lost phase");
        for (const auto late : {period, period + period / 2, period * 5}) {
            const auto woke = epoch + period + late;
            const auto base = wakeAfter(late);
            require(base == woke, "late timer wake retained a stale deadline");
            auto waited = Clock::duration{};
            const auto recovered = NativeFramePacer::paceFrame(base, woke + render, period,
                [&](Clock::duration delay) { waited = delay; return woke + render + delay; });
            require(waited == period - render && recovered == woke + period, "timer recovery burst");
        }
        const auto noWait = [](Clock::duration) -> Clock::time_point {
            throw std::runtime_error("unexpected timer request");
        };
        require(NativeFramePacer::paceFrame(epoch, epoch + period + render, period, noWait) == epoch + period,
                "late render lost phase");
        require(NativeFramePacer::paceFrame(epoch, epoch + 3 * period, period, noWait) == epoch + 3 * period,
                "late render failed to resync");
        require(NativeFramePacer::paceFrame(epoch, epoch + render, Clock::duration{}, noWait) == epoch + render,
                "uncapped deadline changed");
        NativeFramePacer uncapped(0);
        require(!uncapped.capped(), "fps=0 must stay uncapped");
        uncapped.wait();
        require(!uncapped.capped(), "uncapped wait must not arm timer");
        NativeFramePacer sixty(60);
        require(sixty.capped(), "fps=60 must cap");
        const double sixtyMs = std::chrono::duration<double, std::milli>(sixty.period()).count();
        require(sixtyMs > 16.6 && sixtyMs < 16.7, "60fps period wrong");
        NativeFramePacer fast(120);
        const double fastMs = std::chrono::duration<double, std::milli>(fast.period()).count();
        require(fastMs > 8.3 && fastMs < 8.4, "120fps period wrong");
        uncapped.setFrameRate(120);
        require(uncapped.capped() && uncapped.period() == fast.period(), "live cap from uncapped failed");
        fast.setFrameRate(0);
        fast.wait();
        require(!fast.capped(), "live uncapping failed");
        fast.setFrameRate(60);
        require(fast.period() == sixty.period(), "restoring previous frame cap failed");
        std::puts("FramePacerContract passed: uncapped kept; deadline sequence keeps cadence on small miss and resyncs long render stalls and timer oversleeps without a burst. Wait-failure path not exercised.");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FramePacerContract failed: %s\n", e.what());
        return 1;
    }
}
