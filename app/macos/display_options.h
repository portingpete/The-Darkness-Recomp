#pragma once
#include "app/windows/display_options.h"
#include <cmath>
#include <limits>

namespace DarkRecomp::MacOS {
// Fullscreen Auto uses the screen that owns the window, rather than the
// restored window's default 1280x720 aspect. Explicit dimensions still select
// a fixed render aspect for captures and other deliberate size requests.
inline NativeDisplaySize startupDisplaySize(NativeDisplaySize requested, bool fullscreen,
                                           bool dimensionsOverride, double screenWidth,
                                           double screenHeight, uint32_t renderHeight = 720) noexcept {
    constexpr auto maximum = double(std::numeric_limits<uint32_t>::max());
    if (fullscreen && !dimensionsOverride && std::isfinite(screenWidth) &&
        std::isfinite(screenHeight) && screenWidth >= 1 && screenHeight >= 1 &&
        screenWidth <= maximum && screenHeight <= maximum) {
        const NativeDisplaySize screen{uint32_t(screenWidth), uint32_t(screenHeight)};
        const auto render = renderSizeForDisplay(screen, renderHeight);
        const auto scale = nativeResolutionScale(render);
        // Very narrow rotated displays cannot fit the guest's minimum width
        // within its bounded allocation height. Keep the valid window aspect
        // in that case rather than turning automatic selection into a failure.
        if (render.width / scale >= 320 && render.height / scale >= 180)
            return screen;
    }
    return requested;
}
} // namespace DarkRecomp::MacOS
