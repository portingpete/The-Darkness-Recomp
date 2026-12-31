#pragma once
#include "fps_overlay.h"
#include "runtime/native/power_ring.h"
#include <cmath>

namespace DarkRecomp::PowerRingOverlay {
inline FpsOverlay::Placement placement(uint32_t width, uint32_t height) {
    const float side = float((std::min)(width, height)) * 0.56f;
    return {(width - side) * 0.5f, (height - side) * 0.5f, side, side};
}

// Redraw only when the selected sector or the player's unlocked set changes.
inline FpsOverlay::Raster rasterize(Native::PowerRingView view) {
    if (!view.open) return {};
    constexpr int size = 384, center = size / 2;
    FpsOverlay::Raster out{size, size, std::vector<uint8_t>(size * size * 4)};
    using Color = std::array<uint8_t, 4>;
    constexpr Color pale{226, 239, 222, 255}, accent{168, 238, 143, 255}, dim{145, 146, 151, 255};
    const auto put = [&](int x, int y, Color color) {
        std::copy(color.begin(), color.end(), out.rgba.data() + 4 * (y * size + x));
    };
    for (int y = -center; y < center; ++y) for (int x = -center; x < center; ++x) {
        const int rr = x*x + y*y;
        if (rr > 188*188) continue;
        const int ax = std::abs(x), ay = std::abs(y);
        const int sector = ax > ay ? (x > 0 ? 1 : 3) : (y > 0 ? 2 : 0);
        const bool hover = view.hover == sector, usable = view.unlocked(sector);
        Color color{9, 11, 16, 215};
        if (rr > 58*58) {
            if (std::abs(ax-ay) < 3) continue;
            if (hover) color = usable ? Color{42, 75, 52, 244} : Color{52, 44, 48, 235};
            if (rr > 183*183 || rr < 61*61)
                color = hover && usable ? accent : Color{111, 137, 129, 205};
            if (view.current == sector && usable && (std::min)(ax, ay) < 10 && rr < 72*72)
                color = accent;
        } else if (rr > 54*54) continue;
        put(center + x, center + y, color);
    }
    const auto label = [&](int x, int y, std::string_view text, Color color) {
        int left = x - int(text.size())*6 + 1;
        for (char ch : text) {
            const auto glyph = FpsOverlay::glyph5x7(ch);
            for (int row = 0; row < 14; ++row)
                for (int col = 0; col < 10; ++col)
                    if (glyph[row/2] & (16 >> (col/2))) put(left + col, y - 7 + row, color);
            left += 12;
        }
    };
    constexpr std::array<std::string_view, 4> first{"CREEPING", "DEMON", "DARKNESS", "BLACK"};
    constexpr std::array<std::string_view, 4> last{"DARK", "ARM", "GUNS", "HOLE"};
    constexpr int xs[]{192, 316, 192, 68}, ys[]{68, 192, 316, 192};
    for (int i = 0; i < 4; ++i) {
        const auto color = !view.unlocked(i) ? dim : view.hover == i ? accent : pale;
        label(xs[i], ys[i]-10, first[i], color);
        label(xs[i], ys[i]+10, last[i], color);
    }
    const bool cancel = view.hover == Native::PowerRingView::none || view.hover == view.current;
    label(center, center, cancel ? "CANCEL" : view.unlocked(view.hover) ? "SELECT" : "LOCKED",
          cancel ? pale : view.unlocked(view.hover) ? accent : dim);
    return out;
}
}
