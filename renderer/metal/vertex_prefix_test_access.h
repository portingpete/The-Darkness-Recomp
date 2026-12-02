#pragma once
#include "engine_preview_metal.h"
#include "renderer/engine/world_mesh.h"
#import <Metal/Metal.h>

namespace DarkRecomp {
// Internal regression access only. No application environment flag invokes a
// probe, submission, wait, event hold, or diagnostic buffer allocation.
struct MetalVertexPrefixTestAccess {
    struct Capture {
        id<MTLBuffer> bytes;
        size_t vertices = 0;
        uint32_t wordsPerVertex = 40, bankBytes = 4096;
    };
    // Logical qualification only, without compiling/encoding unsafe selectors.
    // Returns1024/2048/4096; both requests select the smallest proven bank.
    static uint32_t bankBytes(EnginePreviewMetal &, const Native::WorldDraw &);
    // Calls the production source builder, selection/reflection and actual
    // length-aware constant binder. Records raw position, tex0..7 and color.
    // Caller submits normally; no logical frame or completion ID is invented.
    static Capture probe(EnginePreviewMetal &, const Native::WorldDraw &,
                         const std::vector<Native::WorldVertex> &, unsigned clip = 0);
};
} // namespace DarkRecomp
