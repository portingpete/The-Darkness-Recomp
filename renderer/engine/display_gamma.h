#pragma once
#include <array>
#include <cstdint>

namespace DarkRecomp::Native {
inline uint32_t rgba8From10(uint32_t value) {
    auto channel = [&](unsigned shift) { return (((value >> shift) & 1023u) * 255u + 511u) / 1023u; };
    return channel(0) | (channel(10) << 8) | (channel(20) << 16) | ((value >> 30) * 85u << 24);
}
// Completed Xbox display LUT, after D3D's conversion for the output display.
// PWL: 128 base/delta pairs per channel. Normal: 256 entries per channel.
// Interleaved RGB uint2 entries are directly consumable by the presentation GPU.
struct DisplayGamma {
    bool piecewise = true;
    std::array<std::array<uint32_t, 2>, 768> entries{};
    bool operator==(const DisplayGamma&) const = default;
};
}
