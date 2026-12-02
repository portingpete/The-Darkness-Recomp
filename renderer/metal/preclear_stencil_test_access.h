#pragma once
#include "engine_preview_metal.h"
#import <Metal/Metal.h>
namespace DarkRecomp {
// Internal test configuration/capture only. No submit/wait or invented frame IDs.
struct MetalPreclearStencilTestAccess {
    enum class Fault : uint8_t { None, FreshEncoderNil, ReplacementEncoderNil };
    struct Capture {
        id<MTLBuffer> color, depth;
        uint32_t colorWidth = 0, colorHeight = 0, depthWidth = 0, depthHeight = 0;
        uint32_t colorFormat = 0, sourceDepthFormat = 0, depthFormat = 0;
        size_t colorRowBytes = 0, depthRowBytes = 0;
        uint64_t frameId = 0;
    };
    static void configure(EnginePreviewMetal &, bool deferredAllStore = false,
                          bool failAfterDeferredBegin = false);
    // Simulated nil dependency paths before any corresponding Metal encoder
    // creation, not claims that the device actually failed an allocation.
    static void configureFault(EnginePreviewMetal &, Fault);
    static Capture capture(EnginePreviewMetal &, uint64_t colorSurfaceKey, uint64_t depthSurfaceKey);
};
}
