#pragma once
#include "frame_metrics.h"
#include <cmath>
#include <cstdio>
#include <string>

// Smooth rolling on-screen FPS and frametime readout for accepted engine frames.
// Updates on a fixed cadence so the readout stays legible and GPU texture
// uploads stay negligible.
class FpsCounter {
public:
    using Clock = FrameMetrics::Clock;
    static constexpr double kUpdateIntervalMs = 500.0;
    static constexpr double kStaleTimeoutMs = 1000.0;
private:
    Clock::time_point windowStart_{};
    bool initialized_ = false;
    unsigned frames_ = 0;
    double fps_ = 0.0;
    double frameMs_ = 0.0;
    std::string text_;
    static std::string format(double fps, double frameMs, bool valid) {
        if (!valid) return "-- FPS";
        char buffer[32]{};
        if (fps <= 0.0) {
            std::snprintf(buffer, sizeof(buffer), "0 FPS");
        } else {
            const unsigned rounded = unsigned(std::lround(fps));
            std::snprintf(buffer, sizeof(buffer), "%u FPS  %.1f MS", rounded, frameMs);
        }
        return buffer;
    }
    bool publish(const std::string& next) {
        if (next == text_) return false;
        text_ = next;
        return true;
    }
public:
    void reset(Clock::time_point now = Clock::now()) {
        windowStart_ = now;
        initialized_ = true;
        frames_ = 0;
        fps_ = 0.0;
        frameMs_ = 0.0;
        text_ = format(0.0, 0.0, false);
    }
    bool onFrame(Clock::time_point now = Clock::now()) {
        if (!initialized_) reset(now);
        ++frames_;
        return onTick(now);
    }
    bool onTick(Clock::time_point now = Clock::now()) {
        if (!initialized_) { reset(now); return true; }
        const double elapsedMs = FrameMetrics::ms(windowStart_, now);
        if (elapsedMs < kUpdateIntervalMs) return false;
        if (frames_ == 0) {
            if (elapsedMs < kStaleTimeoutMs) return false;
            windowStart_ = now;
            fps_ = 0.0;
            frameMs_ = 0.0;
            return publish(format(0.0, 0.0, true));
        }
        fps_ = (frames_ * 1000.0) / elapsedMs;
        frameMs_ = elapsedMs / frames_;
        frames_ = 0;
        windowStart_ = now;
        return publish(format(fps_, frameMs_, true));
    }
    const std::string& text() const noexcept { return text_; }
    double fps() const noexcept { return fps_; }
    double frameMs() const noexcept { return frameMs_; }
};
