#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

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

template<bool LumaAlpha = false>
inline void storeScalar(const uint8_t* block, uint8_t* rgba, unsigned width, unsigned height,
                        unsigned blockX, unsigned blockY) noexcept {
    std::array<uint8_t, 16> red{}, green{};
    decodeChannel(block, red);
    decodeChannel(block + 8, green);
    for (unsigned y = 0; y < 4; ++y) {
        for (unsigned x = 0; x < 4; ++x) {
            if (blockX + x < width && blockY + y < height) {
                auto* pixel = rgba + (size_t(blockY + y) * width + blockX + x) * 4;
                const auto r = red[y * 4 + x], g = green[y * 4 + x];
                pixel[0] = r;
                pixel[1] = LumaAlpha ? r : g;
                pixel[2] = LumaAlpha ? r : 0;
                pixel[3] = LumaAlpha ? g : 255;
            }
        }
    }
}

template<bool LumaAlpha = false>
inline void storeImageScalar(const uint8_t* blocks, uint8_t* rgba,
                             unsigned width, unsigned height) noexcept {
    for (unsigned y = 0; y < height; y += 4) {
        for (unsigned x = 0; x < width; x += 4, blocks += 16)
            storeScalar<LumaAlpha>(blocks, rgba, width, height, x, y);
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
    // The eight 3-bit selectors begin at bit offsets 0,3,6,1,4,7,2,5
    // within their starting bytes. Multiplying by 2^(16-offset) and
    // taking the high word performs all eight right shifts at once.
    // Move the zero-offset byte into the high byte and shift it by eight
    // so every multiplier fits in 16 bits.
    const auto lo = _mm_setr_epi8(-1, Start, Start, Start+1, Start, Start+1,
        Start+1, Start+2, Start+1, Start+2, Start+1, Start+2, Start+2, Start+3, Start+2, Start+3);
    const auto hi = _mm_setr_epi8(-1, Start+3, Start+3, Start+4, Start+3, Start+4,
        Start+4, Start+5, Start+4, Start+5, Start+4, Start+5, Start+5, -1, Start+5, -1);
    // The fourth multiplier is 0x8000 (unsigned) for offset one.
    const auto shifts = _mm_setr_epi16(256, 8192, 1024, -32768, 4096, 512, 16384, 2048);
    const auto mask = _mm_set1_epi16(7);
    const auto first = _mm_and_si128(_mm_mulhi_epu16(_mm_shuffle_epi8(block, lo), shifts), mask);
    const auto last = _mm_and_si128(_mm_mulhi_epu16(_mm_shuffle_epi8(block, hi), shifts), mask);
    return _mm_packus_epi16(first, last);
}

__attribute__((target("ssse3"))) inline __m128i paletteVector(const uint8_t* channel) noexcept {
    // The byte multiply-add pairs adjacent unsigned endpoints with signed
    // weights. Even 7 * 255 fits in a signed 16-bit result, so no saturation.
    struct alignas(16) Rule {
        int8_t weights[16];
        uint16_t reciprocal[8];
        uint16_t extra[8];
    };
    // mulhi with ceil(65536 / d) computes exact floor(sum / d) over
    // 0..255*d. In the five-step case the last two entries are 0 and 255.
    static constexpr Rule rules[]{
        {{5, 0, 0, 5, 4, 1, 3, 2, 2, 3, 1, 4, 0, 0, 0, 0},
         {13108, 13108, 13108, 13108, 13108, 13108, 13108, 13108},
         {0, 0, 0, 0, 0, 0, 0, 255}},
        {{7, 0, 0, 7, 6, 1, 5, 2, 4, 3, 3, 4, 2, 5, 1, 6},
         {9363, 9363, 9363, 9363, 9363, 9363, 9363, 9363}, {}}
    };
    const auto& rule = rules[channel[0] > channel[1]];
    int16_t endpoints;
    std::memcpy(&endpoints, channel, sizeof(endpoints));
    const auto pairs = _mm_set1_epi16(endpoints);
    const auto sum = _mm_maddubs_epi16(pairs,
        _mm_load_si128(reinterpret_cast<const __m128i*>(rule.weights)));
    auto pixels = _mm_mulhi_epu16(sum,
        _mm_load_si128(reinterpret_cast<const __m128i*>(rule.reciprocal)));
    pixels = _mm_or_si128(pixels, _mm_load_si128(reinterpret_cast<const __m128i*>(rule.extra)));
    return _mm_packus_epi16(pixels, _mm_setzero_si128());
}

template<bool LumaAlpha = false>
__attribute__((target("ssse3"))) inline void storeFull(const uint8_t* block, uint8_t* out,
                                                       size_t pitch) noexcept {
    const auto values = _mm_loadu_si128(reinterpret_cast<const __m128i*>(block));
    const auto r = _mm_shuffle_epi8(paletteVector(block), expandSelectors<2>(values));
    const auto g = _mm_shuffle_epi8(paletteVector(block + 8), expandSelectors<10>(values));
    // Write either R,G,0,255 or L,L,L,A directly into the destination.
    const auto low = _mm_unpacklo_epi8(r, LumaAlpha ? r : g);
    const auto high = _mm_unpackhi_epi8(r, LumaAlpha ? r : g);
    const auto blueAlpha = _mm_set1_epi16(-256); // Little-endian byte pair 0, 255.
    const auto lowBA = LumaAlpha ? _mm_unpacklo_epi8(r, g) : blueAlpha;
    const auto highBA = LumaAlpha ? _mm_unpackhi_epi8(r, g) : blueAlpha;
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out), _mm_unpacklo_epi16(low, lowBA));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out + pitch), _mm_unpackhi_epi16(low, lowBA));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 2 * pitch), _mm_unpacklo_epi16(high, highBA));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 3 * pitch), _mm_unpackhi_epi16(high, highBA));
}

template<bool LumaAlpha = false>
__attribute__((target("ssse3"))) inline void storeImageSsse3(const uint8_t* blocks, uint8_t* rgba,
                                                            unsigned width, unsigned height) noexcept {
    const size_t pitch = size_t(width) * 4;
    const unsigned fullWidth = width & ~3u, fullHeight = height & ~3u;
    for (unsigned y = 0; y < fullHeight; y += 4) {
        auto* row = rgba + size_t(y) * pitch;
        for (unsigned x = 0; x < fullWidth; x += 4, blocks += 16)
            storeFull<LumaAlpha>(blocks, row + size_t(x) * 4, pitch);
        if (fullWidth != width) {
            storeScalar<LumaAlpha>(blocks, rgba, width, height, fullWidth, y);
            blocks += 16;
        }
    }
    if (fullHeight != height)
        storeImageScalar<LumaAlpha>(blocks, rgba + size_t(fullHeight) * pitch, width, height - fullHeight);
}

#endif
template<bool LumaAlpha>
inline void decode(const uint8_t* blocks, uint8_t* rgba, unsigned width, unsigned height) noexcept {
    if (!width || !height) return;
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__clang__) || defined(__GNUC__))
    if (ssse3Available()) {
        storeImageSsse3<LumaAlpha>(blocks, rgba, width, height);
        return;
    }
#endif
    storeImageScalar<LumaAlpha>(blocks, rgba, width, height);
}
} // namespace Bc5Detail

// Decode one face of linear, fetch-endian-corrected Xenos BC5 (format 49).
// The caller supplies ceil(width/4)*ceil(height/4) 16-byte blocks and
// width*height*4 output bytes. Partial blocks write only in-bounds texels.
inline void decodeBc5Rgba(const uint8_t* blocks, uint8_t* rgba,
                          unsigned width, unsigned height) noexcept {
    Bc5Detail::decode<false>(blocks, rgba, width, height);
}

// Guest component selectors 0,0,0,1 expand the first channel to luminance
// and sample the second channel as alpha. No further remap is needed.
inline void decodeBc5LumaAlpha(const uint8_t* blocks, uint8_t* rgba,
                               unsigned width, unsigned height) noexcept {
    Bc5Detail::decode<true>(blocks, rgba, width, height);
}

} // namespace DarkRecomp::Native
