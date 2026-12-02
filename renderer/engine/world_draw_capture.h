#pragma once
#include "world_mesh.h"
#include <utility>

namespace DarkRecomp::Native {
// Native queue construction can attach owned images, but cannot mutate a
// prepared constant bank. Publication consumes the only mutable handle.
class CapturedWorldDraw {
    std::shared_ptr<WorldDraw> draw_;
    explicit CapturedWorldDraw(std::shared_ptr<WorldDraw> draw) noexcept : draw_(std::move(draw)) {}
    friend CapturedWorldDraw captureWorldDrawForQueue(uint8_t*,const StoredDraw&) noexcept;
    friend CapturedWorldDraw captureWorldDrawForQueue(uint8_t*,StoredDraw&&) noexcept;
public:
    CapturedWorldDraw() = default;
    CapturedWorldDraw(CapturedWorldDraw&&) noexcept = default;
    CapturedWorldDraw& operator=(CapturedWorldDraw&&) noexcept = default;
    CapturedWorldDraw(const CapturedWorldDraw&) = delete;
    CapturedWorldDraw& operator=(const CapturedWorldDraw&) = delete;
    explicit operator bool() const noexcept {return bool(draw_);}
    const WorldDraw* operator->() const noexcept {return draw_.get();}
    void attachTexture(unsigned slot,std::shared_ptr<const ColorImage> image) noexcept {
        if(draw_ && slot<draw_->textures.size())draw_->textures[slot]=std::move(image);
    }
    std::shared_ptr<const WorldDraw> publish() && noexcept {return std::move(draw_);}
};
CapturedWorldDraw captureWorldDrawForQueue(uint8_t*,const StoredDraw&) noexcept;
CapturedWorldDraw captureWorldDrawForQueue(uint8_t*,StoredDraw&&) noexcept;
}
