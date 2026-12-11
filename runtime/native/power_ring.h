#pragma once
#include <algorithm>
#include <cstdint>

namespace DarkRecomp::Native {
struct PowerRingView {
    static constexpr uint8_t none = 4;
    uint8_t available = 0, current = none, hover = none;
    bool open = false;
    bool operator==(const PowerRingView&) const = default;
    bool unlocked(unsigned index) const { return index < none && (available & (1u << index)); }
};

// Inputs are serialized by NativeInput. Keep guest addresses out of the UI.
// Only request another D-pad edge after seeing the previous change in the
// local player's replicated state. An ignored command must never auto-repeat.
class PowerRing {
    PowerRingView view_;
    int x_ = 0, y_ = 0;
    uint32_t owner_ = 0;
    uint8_t target_ = PowerRingView::none, pulses_ = 0;
    uint64_t deadline_ = 0, release_ = 0;
    bool waiting_ = false;
public:
    bool active() const { return view_.open || target_ != PowerRingView::none; }
    PowerRingView view() const { return view_.open ? view_ : PowerRingView{}; }
    void cancel() { *this = {}; }
    void begin() { cancel(); view_.open = true; }
    void motion(int dx, int dy) {
        if (!view_.open) return;
        x_ = int(std::clamp<int64_t>(int64_t(x_) + dx, -120, 120));
        y_ = int(std::clamp<int64_t>(int64_t(y_) + dy, -120, 120));
        if (x_ * x_ + y_ * y_ < 18 * 18) view_.hover = PowerRingView::none;
        else if (x_ * x_ > y_ * y_) view_.hover = x_ > 0 ? 1 : 3;
        else view_.hover = y_ > 0 ? 2 : 0;
    }
    void observe(uint32_t owner, uint8_t available, uint8_t current) {
        if (!active()) return;
        if (!owner || (owner_ && owner_ != owner)) return cancel();
        owner_ = owner;
        view_.available = available & 15;
        if (view_.current != current) waiting_ = false;
        view_.current = current;
        if (!view_.open && (!view_.unlocked(target_) || target_ == current ||
                            !view_.unlocked(current))) cancel();
    }
    void finish(uint64_t now) {
        if (!view_.open) return;
        if (!view_.unlocked(view_.hover) || !view_.unlocked(view_.current) ||
            view_.hover == view_.current) return cancel();
        view_.open = false;
        target_ = view_.hover;
        deadline_ = now + 500;
    }
    bool next(uint64_t now) {
        if (target_ == PowerRingView::none) return false;
        if (now >= deadline_) { cancel(); return false; }
        if (now < release_) return true;
        if (waiting_ || (pulses_ && now < release_ + 40)) return false;
        if (pulses_ >= 3) { cancel(); return false; }
        ++pulses_;
        waiting_ = true;
        release_ = now + 48;
        return true;
    }
};
}
