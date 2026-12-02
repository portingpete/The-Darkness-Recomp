#pragma once
#include <bitset>
#include <cstdint>

namespace DarkRecomp {
// Remember demand misses for one frame. A second miss means that the cache
// evicted an image before the new working set could earn an ordinary hit.
// A hash collision only promotes an extra admission. No image is reused here.
class TextureDemandHistory {
    std::bitset<4096> seen_;
    uint64_t frame_ = 0;
public:
    bool repeated(uint64_t frame, uintptr_t key) noexcept {
        if (frame != frame_) {
            seen_.reset();
            frame_ = frame;
        }
        const auto slot = (uint64_t(key) * 11400714819323198485ull) >> 52;
        const bool repeated = seen_[slot];
        seen_.set(slot);
        return repeated;
    }
};
}
