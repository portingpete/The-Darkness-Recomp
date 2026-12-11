#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <string_view>
#include <vector>

namespace DarkRecomp::FpsOverlay {
struct Raster {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> rgba;
};

inline constexpr std::array<uint8_t, 7> glyph5x7(char ch) noexcept {
    if (ch >= 'a' && ch <= 'z') ch = char(ch - 'a' + 'A');
    switch (ch) {
    case '0': return {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E};
    case '1': return {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E};
    case '2': return {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F};
    case '3': return {0x1E, 0x01, 0x01, 0x0E, 0x01, 0x01, 0x1E};
    case '4': return {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02};
    case '5': return {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E};
    case '6': return {0x0E, 0x10, 0x1E, 0x11, 0x11, 0x11, 0x0E};
    case '7': return {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08};
    case '8': return {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E};
    case '9': return {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x01, 0x0E};
    case 'A': return {14,17,17,31,17,17,17};
    case 'B': return {30,17,17,30,17,17,30};
    case 'C': return {14,17,16,16,16,17,14};
    case 'D': return {30,17,17,17,17,17,30};
    case 'E': return {31,16,16,30,16,16,31};
    case 'F': return {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10};
    case 'G': return {14,17,16,23,17,17,14};
    case 'H': return {17,17,17,31,17,17,17};
    case 'I': return {14,4,4,4,4,4,14};
    case 'K': return {17,18,20,24,20,18,17};
    case 'L': return {16,16,16,16,16,16,31};
    case 'N': return {17,25,25,21,19,19,17};
    case 'O': return {14,17,17,17,17,17,14};
    case 'R': return {30,17,17,30,20,18,17};
    case 'T': return {31,4,4,4,4,4,4};
    case 'U': return {17,17,17,17,17,17,14};
    case 'M': return {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11};
    case 'P': return {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10};
    case 'S': return {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E};
    case '.': return {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C};
    case '-': return {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00};
    case ':': return {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00};
    case '/': return {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10};
    default:  return {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    }
}

inline Raster rasterize(std::string_view text) {
    Raster out;
    if (text.empty()) return out;
    constexpr uint32_t kMaxChars = 32;
    const uint32_t count = uint32_t((std::min)(text.size(), size_t(kMaxChars)));
    constexpr uint32_t kGlyphW = 5, kGlyphH = 7, kAdvance = 6;
    constexpr uint32_t kPadX = 5, kPadY = 4;
    out.width = count * kAdvance - 1 + kPadX * 2;
    out.height = kGlyphH + kPadY * 2;
    out.rgba.resize(size_t(out.width) * out.height * 4);

    auto put = [&](uint32_t x, uint32_t y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        if (x >= out.width || y >= out.height) return;
        auto* p = out.rgba.data() + (size_t(y) * out.width + x) * 4;
        p[0] = r; p[1] = g; p[2] = b; p[3] = a;
    };

    for (uint32_t y = 0; y < out.height; ++y) {
        for (uint32_t x = 0; x < out.width; ++x) {
            const bool border = x == 0 || y == 0 || x + 1 == out.width || y + 1 == out.height;
            if (border) put(x, y, 255, 255, 255, 55);
            else put(x, y, 10, 12, 16, 190);
        }
    }

    for (uint32_t i = 0; i < count; ++i) {
        const auto rows = glyph5x7(text[i]);
        const uint32_t ox = kPadX + i * kAdvance;
        for (uint32_t ry = 0; ry < kGlyphH; ++ry) {
            for (uint32_t rx = 0; rx < kGlyphW; ++rx) {
                if ((rows[ry] & (1u << (kGlyphW - 1 - rx))) != 0)
                    put(ox + rx + 1, kPadY + ry + 1, 0, 0, 0, 230);
            }
        }
        for (uint32_t ry = 0; ry < kGlyphH; ++ry) {
            for (uint32_t rx = 0; rx < kGlyphW; ++rx) {
                if ((rows[ry] & (1u << (kGlyphW - 1 - rx))) != 0)
                    put(ox + rx, kPadY + ry, 235, 250, 220, 255);
            }
        }
    }
    return out;
}

struct Placement {
    float x = 0, y = 0, width = 0, height = 0;
};

inline Placement topRightPlacement(uint32_t texW, uint32_t texH, uint32_t backW, uint32_t backH) noexcept {
    if (!texW || !texH || !backW || !backH) return {};
    uint32_t scale = std::clamp((backH + 269u) / 540u, 2u, 4u);
    while (scale > 1 && (texW * scale + 16 > backW || texH * scale + 16 > backH))
        --scale;
    const float w = float(texW * scale);
    const float h = float(texH * scale);
    const float margin = float(6u * scale);
    const float x = (std::max)(0.0f, float(backW) - margin - w);
    const float y = (std::min)(margin, (std::max)(0.0f, float(backH) - h));
    return {x, y, w, h};
}
}
