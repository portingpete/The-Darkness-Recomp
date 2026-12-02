#pragma once
#include "engine_preview_metal.h"
#include "renderer/engine/world_mesh.h"
#import <Metal/Metal.h>

namespace DarkRecomp {
struct MetalLogicalBloomDirtyTestAccess {
    struct Capture {
        id<MTLBuffer> bytes;
        uint32_t width = 0, height = 0;
        size_t rowBytes = 0;
    };
    // Calls the production logical-view conversion and copies its raw float32
    // bytes. Caller submits/waits normally; no frame/completion ID is invented.
    static Capture capture(EnginePreviewMetal &, const Native::WorldTexture &);
    // Physical destination coordinates and one float4 per physical pixel.
    // Uses production transfer plus the same successful-write invalidation.
    static bool writeNative(EnginePreviewMetal &, const Native::WorldTexture &,
                            uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                            const std::vector<Native::EngineVector> &);
    static void invalidateUnknown(EnginePreviewMetal &, const Native::WorldTexture &);
    // Nonencoding rejection probe for cube/view geometry that cannot safely
    // be bound to the original texture2d conversion shader.
    static bool geometryKnown(EnginePreviewMetal &, const Native::WorldTexture &);
};
} // namespace DarkRecomp
