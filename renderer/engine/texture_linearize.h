#pragma once

#include "texture_mip_layout.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

namespace DarkRecomp::Native {
namespace TextureLinearizeDetail {

// A 32x32 block tile has the same local permutation at every tile position.
// This is the same mapping as worldTextureTiledOffset, with tile index zero.
template<unsigned Bytes>
constexpr uint32_t localOffset(uint32_t x, uint32_t y) {
    constexpr unsigned log = Bytes == 4 ? 2 : Bytes == 8 ? 3 : 4;
    const uint32_t micro = ((x & 7) + ((y & 6) << 2)) << log;
    const uint32_t offset = ((micro & ~15u) << 1) + (micro & 15) +
                            ((y & 8) << (log + 3)) + ((y & 1) << 4);
    return ((offset & ~511u) << 3) + ((offset & 448) << 2) + (offset & 63) +
           ((y & 16) << 7) + (((((y & 8) >> 2) + (x >> 3)) & 3) << 6);
}

template<unsigned Bytes>
constexpr auto makeTileOffsets() {
    std::array<uint16_t, 1024> result{};
    for (uint32_t y = 0; y < 32; ++y)
        for (uint32_t x = 0; x < 32; ++x)
            result[y * 32 + x] = uint16_t(localOffset<Bytes>(x, y));
    return result;
}

template<unsigned Bytes> inline constexpr auto tileOffsets = makeTileOffsets<Bytes>();
template<unsigned Bytes>
constexpr bool tileChunksContiguous() {
    constexpr unsigned group = 16 / Bytes;
    for (unsigned y = 0; y < 32; ++y)
        for (unsigned x = 0; x < 32; x += group)
            for (unsigned i = 1; i < group; ++i)
                if (tileOffsets<Bytes>[y * 32 + x + i] != tileOffsets<Bytes>[y * 32 + x] + i * Bytes)
                    return false;
    return true;
}
static_assert(tileChunksContiguous<4>() && tileChunksContiguous<8>() && tileChunksContiguous<16>());

template<unsigned Swap>
inline uint32_t swapWord(uint32_t v) {
    if constexpr (Swap == 1) return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
    if constexpr (Swap == 3) return ((v & 0x000000ffu) << 24) | ((v & 0x0000ff00u) << 8) |
                                    ((v >> 8) & 0x0000ff00u) | ((v >> 24) & 0x000000ffu);
    if constexpr (Swap == 2) return (v << 16) | (v >> 16);
    return v;
}

template<unsigned Bytes, unsigned Swap>
inline void copyBlock(uint8_t* dst, const uint8_t* src) {
    if constexpr (Swap == 0) std::memcpy(dst, src, Bytes);
    else for (unsigned i = 0; i < Bytes; i += 4) {
        uint32_t v;
        std::memcpy(&v, src + i, 4);
        v = swapWord<Swap>(v);
        std::memcpy(dst + i, &v, 4);
    }
}

template<unsigned Bytes, unsigned Swap>
inline bool run(const TextureMipLayout& l, bool tiled, const uint8_t* src, uint8_t* dst) {
    const uint32_t tilesPerRow = (l.pitchBlocks + 31u) >> 5;
    const uint64_t stride = l.faceStrideBytes;
    // BC3/BC5 already occupy one 16-byte chunk per block. They benefit
    // from the same whole-tile bounds check and local traversal as BC1.
    if constexpr (Bytes == 4 || Bytes == 8 || Bytes == 16) {
        if (tiled && ((l.originBlockX | l.originBlockY | l.blocksWide | l.blocksHigh) & 31u) == 0) {
            bool complete = true;
            constexpr uint32_t group = 16 / Bytes;
            for (uint32_t ty = 0; ty < l.blocksHigh && complete; ty += 32) {
                const uint32_t sy = l.originBlockY + ty;
                for (uint32_t tx = 0; tx < l.blocksWide; tx += 32) {
                    const uint32_t sx = l.originBlockX + tx;
                    const uint32_t tile = (sx >> 5) + (sy >> 5) * tilesPerRow;
                    const uint32_t tileBase = tile * (1024u * Bytes);
                    if (uint64_t(tileBase) + 1024u * Bytes > stride) { complete = false; break; }
                    for (uint32_t row = 0; row < 32; ++row) {
                        auto* out = dst + (size_t(ty + row) * l.blocksWide + tx) * Bytes;
                        const auto* offsets = tileOffsets<Bytes>.data() + row * 32;
                        for (uint32_t x = 0; x < 32; x += group, out += 16)
                            copyBlock<16, Swap>(out, src + tileBase + offsets[x]);
                    }
                }
            }
            if (complete) return true;
            // If a whole tile is unavailable, retry with the existing checked path.
        }
    }
    for (uint32_t y = 0; y < l.blocksHigh; ++y) {
        const uint32_t sy = y + l.originBlockY;
        if (!tiled) {
            const uint64_t start = uint64_t(sy) * l.rowPitchBytes + uint64_t(l.originBlockX) * Bytes;
            const uint64_t count = uint64_t(l.blocksWide) * Bytes;
            if (start > stride || count > stride - start) return false;
            if constexpr (Swap == 0) {
                std::memcpy(dst, src + size_t(start), size_t(count));
                dst += size_t(count);
            } else {
                const uint8_t* row = src + size_t(start);
                for (uint32_t x = 0; x < l.blocksWide; ++x, dst += Bytes)
                    copyBlock<Bytes, Swap>(dst, row + size_t(x) * Bytes);
            }
            continue;
        }
        const auto* offsets = tileOffsets<Bytes>.data() + (sy & 31u) * 32;
        uint32_t x = 0;
        while (x < l.blocksWide) {
            const uint32_t sx = x + l.originBlockX;
            const uint32_t localX = sx & 31u;
            const uint32_t count = (std::min)(32u - localX, l.blocksWide - x);
            // Unsigned wrap matches worldTextureTiledOffset's 32-bit arithmetic.
            const uint32_t tile = (sx >> 5) + (sy >> 5) * tilesPerRow;
            const uint32_t tileBase = tile * (1024u * Bytes);
            if constexpr (Bytes == 4 || Bytes == 8 || Bytes == 16) {
                if (localX == 0 && count == 32 && uint64_t(tileBase) + 1024u * Bytes <= stride) {
                    constexpr uint32_t group = 16 / Bytes;
                    for (uint32_t i = 0; i < 32; i += group, dst += 16)
                        copyBlock<16, Swap>(dst, src + tileBase + offsets[i]);
                    x += count;
                    continue;
                }
            }
            for (uint32_t i = 0; i < count; ++i, dst += Bytes) {
                const uint32_t offset = tileBase + offsets[localX + i];
                if (uint64_t(offset) + Bytes > stride) return false;
                copyBlock<Bytes, Swap>(dst, src + offset);
            }
            x += count;
        }
    }
    return true;
}

template<unsigned Bytes>
inline bool dispatch(const TextureMipLayout& l, bool tiled, unsigned endian,
                     const uint8_t* src, uint8_t* dst) {
    switch (endian) {
    case 0: return run<Bytes, 0>(l, tiled, src, dst);
    case 1: return run<Bytes, 1>(l, tiled, src, dst);
    case 2: return run<Bytes, 3>(l, tiled, src, dst);
    case 3: return run<Bytes, 2>(l, tiled, src, dst);
    default: return false;
    }
}
} // namespace TextureLinearizeDetail

// layout must be a valid layout returned by getTextureMipLayout.
// Convert a *complete, already copied* face snapshot into tightly packed,
// endian-correct blocks (BC1: 8, BC3/BC5: 16) or RGBA bytes (4). src and dst
// must not overlap. Packed mip origins are included; packedOffsetBytes is not.
// On false dst may be partially written: discard it or retry the existing path.
// In particular, preserve the decoder's per-block sparse-memory fallback when
// copying a complete face fails; this function never reads guest memory itself.
inline bool linearizeTextureSnapshot(const TextureMipLayout& layout, bool tiled, unsigned endian,
                                     const uint8_t* src, size_t srcSize,
                                     uint8_t* dst, size_t dstSize) {
    const auto bytes = layout.bytesPerBlock;
    if (!src || !dst || !layout.blocksWide || !layout.blocksHigh ||
        (bytes != 4 && bytes != 8 && bytes != 16) || endian > 3 ||
        srcSize < layout.faceStrideBytes || layout.pitchBlocks > UINT32_MAX - 31 ||
        uint64_t(layout.originBlockX) + layout.blocksWide > layout.pitchBlocks ||
        uint64_t(layout.originBlockY) + layout.blocksHigh > UINT32_MAX)
        return false;
    const uint64_t blocks = uint64_t(layout.blocksWide) * layout.blocksHigh;
    if (blocks > uint64_t((std::numeric_limits<size_t>::max)()) / bytes ||
        blocks * bytes > dstSize) return false;
    switch (bytes) {
    case 4: return TextureLinearizeDetail::dispatch<4>(layout, tiled, endian, src, dst);
    case 8: return TextureLinearizeDetail::dispatch<8>(layout, tiled, endian, src, dst);
    default: return TextureLinearizeDetail::dispatch<16>(layout, tiled, endian, src, dst);
    }
}
} // namespace DarkRecomp::Native
