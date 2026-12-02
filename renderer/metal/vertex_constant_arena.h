#pragma once
#include "engine_preview_metal.h"
#import <Metal/Metal.h>
#include <algorithm>
#include <cstring>
#include <new>
#include <stdexcept>
#include <utility>
#include <vector>

namespace DarkRecomp {
// One renderer owns this allocator. Only takeForSubmission changes command
// ownership; encoder/packet boundaries never reset an active page's cursor.
class MetalVertexConstantArena {
  public:
    static constexpr size_t bankBytes = 4096, alignment = 256;
    static constexpr size_t defaultPageBytes = 256 * 1024, maximumOwnedBytes = 64 * 1024 * 1024;
    struct Page {
        id<MTLBuffer> buffer;
        size_t used = 0;
    };
    using Pages = std::vector<Page>;
    MetalVertexConstantArenaInfo stats;

  private:
    id<MTLDevice> device_;
    Pages active_, pool_;
    // This is a reference to an immutable active-command slice, never a copy
    // of guest bytes. It is invalidated before ownership leaves that command.
    const void *lastBoundData_ = nullptr;
    size_t lastBoundOffset_ = 0;
    // Narrow test seam, consulted only when allocating a new page. No env or
    // application path changes it; it makes failure/recovery deterministic.
    size_t failAllocationsForTest_ = 0;
    friend struct MetalVertexConstantArenaTestAccess;

  public:
    void initialize(id<MTLDevice> device, bool requested, bool cacheRequested) {
        device_ = device;
        stats.requested = requested;
        stats.cacheRequested = cacheRequested;
        stats.cacheEffective = requested && cacheRequested;
        stats.pageBytes = defaultPageBytes;
        stats.capBytes = maximumOwnedBytes;
    }
    void invalidateLastBinding() noexcept {
        lastBoundData_ = nullptr;
        lastBoundOffset_ = 0;
    }
    enum class Binding { legacy, uploaded, reused };
    Binding bind(id<MTLRenderCommandEncoder> encoder, const void *bytes) {
        if (!stats.requested)
            return Binding::legacy;
        if (stats.cacheEffective && lastBoundData_) {
            ++stats.cacheComparisons;
            stats.cacheCompareBytes += bankBytes;
            if (!std::memcmp(lastBoundData_, bytes, bankBytes)) {
                ++stats.arenaReuseHits;
                return Binding::reused;
            }
        }
        if (active_.empty() || ((active_.back().used + alignment - 1) & ~(alignment - 1)) + bankBytes > stats.pageBytes) {
            if (!pool_.empty()) {
                // Reserve before transferring ownership, so allocation failure
                // leaves both the pool and its byte ledger unchanged.
                try { active_.push_back(pool_.back()); }
                catch (const std::bad_alloc &) { ++stats.allocationFallbacks; return Binding::legacy; }
                pool_.pop_back();
                stats.poolBytes -= stats.pageBytes;
                stats.activeBytes += stats.pageBytes;
                ++stats.pagesReused;
            } else {
                if (stats.pageBytes > stats.capBytes - stats.ownedBytes) {
                    ++stats.capFallbacks;
                    return Binding::legacy;
                }
                if (failAllocationsForTest_) {
                    --failAllocationsForTest_;
                    ++stats.allocationFallbacks;
                    return Binding::legacy;
                }
                id<MTLBuffer> buffer = [device_ newBufferWithLength:stats.pageBytes options:MTLResourceStorageModeShared];
                if (!buffer) { ++stats.allocationFallbacks; return Binding::legacy; }
                try { active_.push_back({buffer, 0}); }
                catch (const std::bad_alloc &) { ++stats.allocationFallbacks; return Binding::legacy; }
                stats.ownedBytes += stats.pageBytes;
                stats.activeBytes += stats.pageBytes;
                stats.peakOwnedBytes = std::max(stats.peakOwnedBytes, stats.ownedBytes);
                ++stats.pagesAllocated;
            }
        }
        auto &page = active_.back();
        const size_t offset = (page.used + alignment - 1) & ~(alignment - 1);
        std::memcpy(static_cast<uint8_t *>(page.buffer.contents) + offset, bytes, bankBytes);
        page.used = offset + bankBytes;
        [encoder setVertexBuffer:page.buffer offset:offset atIndex:0];
        if (stats.cacheEffective) {
            lastBoundData_ = static_cast<const uint8_t *>(page.buffer.contents) + offset;
            lastBoundOffset_ = offset;
        }
        ++stats.appliedBindings;
        stats.copyBytes += bankBytes;
        return Binding::uploaded;
    }
    Pages takeForSubmission() noexcept {
        invalidateLastBinding();
        stats.inFlightBytes += stats.activeBytes;
        stats.activeBytes = 0;
        Pages submitted;
        submitted.swap(active_);
        return submitted;
    }
    // The caller must observe terminal statusCompleted first. Errors never
    // reach this method in the renderer's fatal retirement path.
    void completed(Pages &pages) noexcept {
        for (auto &page : pages) {
            stats.inFlightBytes -= stats.pageBytes;
            ++stats.completedPages;
            page.used = 0;
            try { pool_.push_back(std::move(page)); stats.poolBytes += stats.pageBytes; }
            catch (const std::bad_alloc &) {
                stats.ownedBytes -= stats.pageBytes;
                ++stats.discardedPages;
            }
        }
        pages.clear();
    }
};
} // namespace DarkRecomp
