#pragma once
#include "engine_preview_metal.h"
#import <Metal/Metal.h>
namespace DarkRecomp {
// Internal raw-resource fixture seam. No submission, waiting or logical IDs.
struct MetalPresentBlitTestAccess {
    enum class Eligibility : uint8_t { eligible, precision, format, extent, resource, alias, query, gain };
    static id<MTLDevice> device(EnginePreviewMetal &);
    static id<MTLTexture> target(EnginePreviewMetal &);
    static id<MTLTexture> seedResolved(EnginePreviewMetal &, const Native::WorldTexture &,
                                     const std::vector<uint32_t> &packed,
                                     MTLPixelFormat actualFormat = MTLPixelFormatRGB10A2Unorm,
                                     uint32_t actualWidth = 0, uint32_t actualHeight = 0);
    // Probe the exact production predicate. Unsafe self-alias/cube resources
    // are never sent through the legacy raster path merely to test a gate.
    static Eligibility classify(EnginePreviewMetal &, id<MTLTexture> source,
                                id<MTLTexture> destination, float gain = 1);
};
}
