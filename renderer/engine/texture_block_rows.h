#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include "texture_bc5.h"

namespace DarkRecomp::Native {
namespace TextureBlockRows {
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__clang__) || defined(__GNUC__))
inline bool supported() noexcept { return Bc5Detail::ssse3Available(); }

// Fetch selectors 0..3 select an input channel, 4 selects zero, 5 selects one.
__attribute__((target("ssse3"))) inline size_t remapGroups(uint8_t* pixels,size_t bytes,
        const std::array<unsigned,4>& selectors) noexcept {
    std::array<uint8_t,4> channels{},ones{};
    for(unsigned c=0;c<4;++c) {
        channels[c]=selectors[c]<4?uint8_t(selectors[c]):uint8_t(0x80);
        ones[c]=selectors[c]==5?255:0;
    }
    int channelWord,oneWord;
    std::memcpy(&channelWord,channels.data(),4);
    std::memcpy(&oneWord,ones.data(),4);
    const auto mask=_mm_add_epi8(_mm_set1_epi32(channelWord),
        _mm_setr_epi32(0,0x04040404,0x08080808,0x0c0c0c0c));
    const auto fill=_mm_set1_epi32(oneWord);
    size_t i=0;
    for(;i+16<=bytes;i+=16) {
        const auto in=_mm_loadu_si128(reinterpret_cast<const __m128i*>(pixels+i));
        const auto out=_mm_or_si128(_mm_shuffle_epi8(in,mask),fill);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(pixels+i),out);
    }
    return i;
}

// One byte of BC color indices selects four RGBA palette entries.
inline constexpr auto colorRows=[] {
    std::array<std::array<uint8_t,16>,256> masks{};
    for(unsigned indices=0;indices<masks.size();++indices)
        for(unsigned texel=0;texel<4;++texel)
            for(unsigned lane=0;lane<4;++lane)
                masks[indices][4*texel+lane]=uint8_t(4*((indices>>(2*texel))&3)+lane);
    return masks;
}();

// The replicated 5/6-bit channel bits from each byte of an RGB565 endpoint
// occupy disjoint output bits. Expand the two bytes independently.
template<unsigned Shift> inline constexpr auto endpointBytes = [] {
    std::array<uint32_t, 256> table{};
    for (unsigned i = 0; i < table.size(); ++i) {
        const unsigned word = i << Shift;
        const unsigned r = word >> 11, g = (word >> 5) & 63, b = word & 31;
        table[i] = ((r << 3) | (r >> 2)) | (((g << 2) | (g >> 4)) << 8)
                 | (((b << 3) | (b >> 2)) << 16) | 0xff000000u;
    }
    return table;
}();

template<bool WithAlpha>
__attribute__((target("ssse3"))) inline void expand(const uint8_t* blocks, unsigned width,
        size_t first, size_t end, uint8_t* pixels) noexcept {
    constexpr size_t bytes = WithAlpha ? 16 : 8;
    const size_t pitch = size_t(width) * 4, columns = width / 4;
    const uint8_t* block = blocks + first * bytes;
    size_t column = first % columns;
    uint8_t* rowStart = pixels + (first / columns) * 4 * pitch;
    for (size_t i = first; i < end; ++i, block += bytes) {
        const uint8_t* color = block + (WithAlpha ? 8 : 0);
        const auto c0 = endpointBytes<0>[color[0]] | endpointBytes<8>[color[1]];
        const auto c1 = endpointBytes<0>[color[2]] | endpointBytes<8>[color[3]];
        const auto endpoints = _mm_unpacklo_epi8(_mm_unpacklo_epi32(
            _mm_cvtsi32_si128(int(c0)), _mm_cvtsi32_si128(int(c1))), _mm_setzero_si128());
        const auto reversed = _mm_shuffle_epi32(endpoints, 0x4e);
        const auto sum = _mm_add_epi16(endpoints, reversed);
        __m128i mixed;
        if (WithAlpha || (color[0] + 256 * color[1]) > (color[2] + 256 * color[3])) {
            // Exact floor((2*a+b)/3) for the 0..765 range of each lane.
            mixed = _mm_mulhi_epu16(_mm_add_epi16(endpoints, sum), _mm_set1_epi16(21846));
        } else {
            mixed = _mm_unpacklo_epi64(_mm_srli_epi16(sum, 1), _mm_setzero_si128());
        }
        auto palette = _mm_packus_epi16(endpoints, mixed);
        __m128i alpha{};
        if constexpr (WithAlpha) {
            const auto selectors = Bc5Detail::expandSelectors<2>(
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(block)));
            alpha = _mm_shuffle_epi8(Bc5Detail::paletteVector(block), selectors);
            palette = _mm_and_si128(palette, _mm_set1_epi32(0x00ffffff));
        }
        uint8_t* dest = rowStart + column * 16;
        for (unsigned y = 0; y < 4; ++y) {
            const auto& mask = colorRows[color[4 + y]];
            auto row = _mm_shuffle_epi8(palette, _mm_loadu_si128(reinterpret_cast<const __m128i*>(mask.data())));
            if constexpr (WithAlpha) {
                const auto alphaLanes = _mm_setr_epi8(-1,-1,-1,0,-1,-1,-1,1,-1,-1,-1,2,-1,-1,-1,3);
                row = _mm_or_si128(row, _mm_shuffle_epi8(alpha, alphaLanes));
                alpha = _mm_srli_si128(alpha, 4);
            }
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dest + y * pitch), row);
        }
        if (++column == columns) {
            column = 0;
            rowStart += 4 * pitch;
        }
    }
}
#else
inline bool supported() noexcept { return false; }
inline size_t remapGroups(uint8_t*, size_t, const std::array<unsigned, 4>&) noexcept { return 0; }
template<bool> inline void expand(const uint8_t*, unsigned, size_t, size_t, uint8_t*) noexcept {}
#endif
}
}
