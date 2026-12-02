#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__clang__) || defined(__GNUC__))
#include <tmmintrin.h>
#if defined(_MSC_VER) && !defined(__SSSE3__)
#include <intrin.h>
#endif
#endif

namespace DarkRecomp::Native {
namespace Bc5Detail {

inline std::array<uint8_t, 8> palette(const uint8_t* channel) noexcept {
    const unsigned a = channel[0], b = channel[1];
    std::array<uint8_t, 8> values{channel[0], channel[1]};
    if (a > b) {
        for (unsigned k = 1; k <= 6; ++k)
            values[k + 1] = uint8_t(((7 - k) * a + k * b) / 7);
    } else {
        for (unsigned k = 1; k <= 4; ++k)
            values[k + 1] = uint8_t(((5 - k) * a + k * b) / 5);
        values[7] = 255;
    }
    return values;
}

inline void decodeChannel(const uint8_t* channel, std::array<uint8_t, 16>& texels) noexcept {
    const auto values = palette(channel);
    uint64_t bits = 0;
    for (unsigned i = 0; i < 6; ++i)
        bits |= uint64_t(channel[2 + i]) << (8 * i);
    for (unsigned i = 0; i < texels.size(); ++i)
        texels[i] = values[(bits >> (3 * i)) & 7];
}

inline void storeScalar(const uint8_t* block, uint8_t* rgba, unsigned width, unsigned height,
                        unsigned blockX, unsigned blockY) noexcept {
    std::array<uint8_t, 16> red{}, green{};
    decodeChannel(block, red);
    decodeChannel(block + 8, green);
    for (unsigned y = 0; y < 4; ++y) {
        for (unsigned x = 0; x < 4; ++x) {
            if (blockX + x < width && blockY + y < height) {
                auto* pixel = rgba + (size_t(blockY + y) * width + blockX + x) * 4;
                pixel[0] = red[y * 4 + x];
                pixel[1] = green[y * 4 + x];
                pixel[2] = 0;
                pixel[3] = 255;
            }
        }
    }
}

inline void storeImageScalar(const uint8_t* blocks, uint8_t* rgba,
                             unsigned width, unsigned height) noexcept {
    for (unsigned y = 0; y < height; y += 4) {
        for (unsigned x = 0; x < width; x += 4, blocks += 16)
            storeScalar(blocks, rgba, width, height, x, y);
    }
}

inline bool ssse3Available() noexcept {
#if !(defined(__x86_64__) || defined(_M_X64)) || !(defined(__clang__) || defined(__GNUC__))
    return false;
#elif defined(__SSSE3__)
    return true;
#elif defined(_MSC_VER)
    static const bool available = [] {
        int registers[4]{};
        __cpuid(registers, 1);
        return (registers[2] & (1 << 9)) != 0;
    }();
    return available;
#else
    return __builtin_cpu_supports("ssse3");
#endif
}

#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__clang__) || defined(__GNUC__))

template<int Start>
__attribute__((target("ssse3"))) inline __m128i expandSelectors(__m128i block) noexcept {
    // Each 16-bit lane loads the byte containing its selector and the next
    // byte. Move the selector to bits 13..15 using a lane-specific multiply.
    const auto lo = _mm_setr_epi8(Start, Start+1, Start, Start+1, Start, Start+1,
        Start+1, Start+2, Start+1, Start+2, Start+1, Start+2, Start+2, Start+3, Start+2, Start+3);
    const auto hi = _mm_setr_epi8(Start+3, Start+4, Start+3, Start+4, Start+3, Start+4,
        Start+4, Start+5, Start+4, Start+5, Start+4, Start+5, Start+5, -1, Start+5, -1);
    const auto shifts = _mm_setr_epi16(8192, 1024, 128, 4096, 512, 64, 2048, 256);
    const auto first = _mm_srli_epi16(_mm_mullo_epi16(_mm_shuffle_epi8(block, lo), shifts), 13);
    const auto last = _mm_srli_epi16(_mm_mullo_epi16(_mm_shuffle_epi8(block, hi), shifts), 13);
    return _mm_packus_epi16(first, last);
}

__attribute__((target("ssse3"))) inline __m128i paletteVector(const uint8_t* channel) noexcept {
    // Both endpoint orders occur in real BC5. Index the interpolation
    // weights by order so neither texture channel branches per block.
    alignas(16) static constexpr uint16_t weightsA[2][8]{
        {5, 0, 4, 3, 2, 1, 0, 0}, {7, 0, 6, 5, 4, 3, 2, 1}
    };
    alignas(16) static constexpr uint16_t weightsB[2][8]{
        {0, 5, 1, 2, 3, 4, 0, 0}, {0, 7, 1, 2, 3, 4, 5, 6}
    };
    const unsigned seven = channel[0] > channel[1];
    const auto a = _mm_set1_epi16(channel[0]), b = _mm_set1_epi16(channel[1]);
    const auto wa = _mm_load_si128(reinterpret_cast<const __m128i*>(weightsA[seven]));
    const auto wb = _mm_load_si128(reinterpret_cast<const __m128i*>(weightsB[seven]));
    const auto sum = _mm_add_epi16(_mm_mullo_epi16(a, wa), _mm_mullo_epi16(b, wb));
    // Multiplication by ceil(65536 / d), taking the high word, gives
    // exactly floor(sum / d) over the endpoint range 0..255*d.
    auto pixels = _mm_mulhi_epu16(sum, _mm_set1_epi16(seven ? 9363 : 13108));
    pixels = _mm_or_si128(pixels, _mm_setr_epi16(0, 0, 0, 0, 0, 0, 0, seven ? 0 : 255));
    return _mm_packus_epi16(pixels, _mm_setzero_si128());
}

__attribute__((target("ssse3"))) inline void storeFull(const uint8_t* block, uint8_t* out,
                                                       size_t pitch) noexcept {
    const auto values = _mm_loadu_si128(reinterpret_cast<const __m128i*>(block));
    const auto r = _mm_shuffle_epi8(paletteVector(block), expandSelectors<2>(values));
    const auto g = _mm_shuffle_epi8(paletteVector(block + 8), expandSelectors<10>(values));
    const auto low = _mm_unpacklo_epi8(r, g), high = _mm_unpackhi_epi8(r, g);
    const auto blueAlpha = _mm_set1_epi16(-256); // Little-endian byte pair 0, 255.
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out), _mm_unpacklo_epi16(low, blueAlpha));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out + pitch), _mm_unpackhi_epi16(low, blueAlpha));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 2 * pitch), _mm_unpacklo_epi16(high, blueAlpha));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 3 * pitch), _mm_unpackhi_epi16(high, blueAlpha));
}

__attribute__((target("ssse3"))) inline void storeImageSsse3(const uint8_t* blocks, uint8_t* rgba,
                                                            unsigned width, unsigned height) noexcept {
    const size_t pitch = size_t(width) * 4;
    const unsigned fullWidth = width & ~3u, fullHeight = height & ~3u;
    for (unsigned y = 0; y < fullHeight; y += 4) {
        auto* row = rgba + size_t(y) * pitch;
        for (unsigned x = 0; x < fullWidth; x += 4, blocks += 16)
            storeFull(blocks, row + size_t(x) * 4, pitch);
        if (fullWidth != width) {
            storeScalar(blocks, rgba, width, height, fullWidth, y);
            blocks += 16;
        }
    }
    if (fullHeight != height)
        storeImageScalar(blocks, rgba + size_t(fullHeight) * pitch, width, height - fullHeight);
}

#endif
} // namespace Bc5Detail

// Decode one face of linear, fetch-endian-corrected Xenos BC5 (format 49).
// The caller supplies ceil(width/4)*ceil(height/4) 16-byte blocks and
// width*height*4 output bytes. Guest component selectors are applied by the
// caller. Partial edge blocks write only their in-bounds texels.
inline void decodeBc5Rgba(const uint8_t* blocks, uint8_t* rgba,
                         unsigned width, unsigned height) noexcept {
    if (!width || !height) return;
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__clang__) || defined(__GNUC__))
    if (Bc5Detail::ssse3Available()) {
        Bc5Detail::storeImageSsse3(blocks, rgba, width, height);
        return;
    }
#endif
    Bc5Detail::storeImageScalar(blocks, rgba, width, height);
}

} // namespace DarkRecomp::Native
