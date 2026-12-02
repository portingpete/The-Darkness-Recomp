#pragma once
#include "engine_preview_metal.h"
#import <Metal/Metal.h>
namespace DarkRecomp {
// Internal byte oracle: the same native display encoder as a real drawable,
// with a retained, readable BGRA output. Never invents logical frame IDs.
struct MetalNativeDisplayMrtTestAccess {
    struct Capture {
        id<MTLBuffer> calibrated, displayed;
        uint32_t width = 0, height = 0;
        uint32_t displayWidth = 0, displayHeight = 0;
        size_t rowBytes = 0, displayRowBytes = 0;
    };
    static void uploadTarget(EnginePreviewMetal &, const std::vector<uint8_t> &);
    static void forcePipelineFallback(EnginePreviewMetal &);
    static Capture encode(EnginePreviewMetal &, uint32_t outputWidth = 0,
                          uint32_t outputHeight = 0, MTLPixelFormat format = MTLPixelFormatBGRA8Unorm);
};
}
