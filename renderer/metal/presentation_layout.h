#pragma once
#include "renderer/engine/display_layout.h"
#include <cmath>
#include <limits>

namespace DarkRecomp::Metal {
struct PresentationSize { double width = 0, height = 0; };
// All dimensions are AppKit points. Account for the real styled window frame
// before uniformly shrinking content; never enlarge it or change native pixels.
inline PresentationSize fitWindowContentSize(PresentationSize requested, PresentationSize visible,
                                              PresentationSize frameExcess) noexcept {
    for (const auto value : {requested.width, requested.height, visible.width, visible.height,
                             frameExcess.width, frameExcess.height})
        if (!std::isfinite(value)) return {};
    if (requested.width <= 0 || requested.height <= 0 || frameExcess.width < 0 || frameExcess.height < 0 ||
        visible.width <= frameExcess.width || visible.height <= frameExcess.height)
        return {};
    const auto factor = (std::min)({1.0, (visible.width - frameExcess.width) / requested.width,
                                    (visible.height - frameExcess.height) / requested.height});
    return {requested.width * factor, requested.height * factor};
}
struct PresentationBounds { double x = 0, y = 0, width = 0, height = 0; };
struct PresentationLayout {
    PresentationBounds frame;
    uint32_t backingWidth = 0, backingHeight = 0;
    double scaleX = 1, scaleY = 1;
    bool visible = false;
};
// AppKit geometry is in points, whereas menu_pointer.h uses top-down backing
// pixels. Use its exact existing fit/rounding, including truncated backing
// extents, before converting the resulting rectangle to layer coordinates.
inline PresentationLayout presentationLayout(uint32_t imageWidth, uint32_t imageHeight,
                                             PresentationBounds bounds, double backingWidth,
                                             double backingHeight, bool flipped = false) noexcept {
    PresentationLayout result;
    for (const auto value : {bounds.x, bounds.y, bounds.width, bounds.height, backingWidth, backingHeight})
        if (!std::isfinite(value)) return result;
    if (!imageWidth || !imageHeight || bounds.width <= 0 || bounds.height <= 0 ||
        backingWidth < 1 || backingHeight < 1 ||
        backingWidth > std::numeric_limits<uint32_t>::max() ||
        backingHeight > std::numeric_limits<uint32_t>::max())
        return result;
    result.backingWidth = uint32_t(backingWidth);
    result.backingHeight = uint32_t(backingHeight);
    result.scaleX = backingWidth / bounds.width;
    result.scaleY = backingHeight / bounds.height;
    if (!std::isfinite(result.scaleX) || !std::isfinite(result.scaleY) ||
        result.scaleX <= 0 || result.scaleY <= 0)
        return {};
    const auto fit = presentationRect(imageWidth, imageHeight, result.backingWidth, result.backingHeight);
    result.frame = {bounds.x + fit.x / result.scaleX,
                    flipped ? bounds.y + fit.y / result.scaleY
                            : bounds.y + bounds.height - (double(fit.y) + fit.height) / result.scaleY,
                    fit.width / result.scaleX, fit.height / result.scaleY};
    result.visible = fit.width > 0 && fit.height > 0;
    for (const auto value : {result.frame.x, result.frame.y, result.frame.width, result.frame.height})
        if (!std::isfinite(value)) return {};
    return result;
}
} // namespace DarkRecomp::Metal
