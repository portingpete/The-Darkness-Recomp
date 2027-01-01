#pragma once
#include <bitset>
#include <cstdint>

namespace DarkRecomp {
// A multipass draw can touch every texture twice in a single traversal.
// Distinguish that from reuse across frames. Otherwise, after a budget
// reduction each new upload immediately outranks the next resident image,
// and the whole scene can be decoded and uploaded again on every frame.
template<class Frame> struct TextureReuse {
    Frame last = 0, consecutive = 0;
    void hit(Frame frame) noexcept {
        if (last && frame - last == 1) consecutive = frame;
        last = frame;
    }
    unsigned priority(Frame frame) const noexcept {
        if (consecutive && frame - consecutive <= 1) return 2;
        return last && frame - last <= 1 ? 1 : 0;
    }
};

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
