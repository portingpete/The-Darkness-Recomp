#pragma once
#include "engine_preview_metal.h"
#import <Metal/Metal.h>

namespace DarkRecomp {
// Internal regression seam. No application code or environment variable
// invokes this configuration/probe interface.
struct MetalVertexConstantArenaTestAccess {
    using Bank = std::array<uint32_t, 1024>;
    static_assert(sizeof(Bank) == 4096);
    struct Capture {
        id<MTLBuffer> bytes;
        size_t rows = 0;
        // Current arena slice, including an unchanged binding reused by the
        // cache. UINT64_MAX exclusively denotes a legacy setBytes binding.
        std::vector<uint64_t> offsets;
    };
    static void configure(EnginePreviewMetal &, size_t capBytes, size_t pageBytes, size_t failAllocations = 0);
    static id<MTLSharedEvent> makeEvent(EnginePreviewMetal &);
    static void holdCommand(EnginePreviewMetal &, id<MTLSharedEvent>, uint64_t value);
    // Boundary before each bank:0 none,1 endEncoder,2 real blit helper,
    //3 a small slot0 +slot1 bind. Every bank uses production bindVertexConstants.
    static Capture encode(EnginePreviewMetal &, const std::vector<Bank> &,
                          const std::vector<unsigned> &boundaries = {});
    struct ColorCapture {
        id<MTLBuffer> bytes;
        size_t width = 0, height = 0, rowBytes = 0;
    };
    static ColorCapture captureTarget(EnginePreviewMetal &);
};
} // namespace DarkRecomp
