#pragma once
#include "engine_preview_metal.h"
#import <Metal/Metal.h>
namespace DarkRecomp {
// Internal raw-storage oracle, not an application rendering mode. These
// helpers append work to the current actual command and never submit/wait
// or invent a logical frame/completion ID.
struct MetalDisplayPrecisionTestAccess {
    struct Capture {
        id<MTLBuffer> target, calibrated, displayed;
        uint32_t width = 0, height = 0, displayWidth = 0, displayHeight = 0;
        size_t rowBytes = 0, displayRowBytes = 0;
        uint32_t targetFormat = 0, calibratedFormat = 0, displayedFormat = 0;
        uint64_t frameId = 0;
    };
    static void uploadTarget(EnginePreviewMetal &, const std::vector<uint32_t> &packed);
    // Optional four-byte output format for a real dispatch-fallback oracle:
    // BGRA8 (80, default) or RGBA8 (70), never a synthetic predicate override.
    static Capture encode(EnginePreviewMetal &, uint32_t outputWidth = 0, uint32_t outputHeight = 0,
                          uint32_t outputFormat = 80);
};
}
