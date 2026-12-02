#pragma once
#include "engine_preview_metal.h"
#import <Metal/Metal.h>

namespace DarkRecomp {
// Bounded internal transport regression. Does not submit, wait or invent
// guest frame IDs. Actual PSOs supply activity; unknown/mismatch are explicit
// optional-metadata controls, not simulated Metal allocation failures.
struct MetalInactiveHelperBindTestAccess {
    enum class Mode : uint8_t { active, inactive, unknown, mismatch };
    struct Step {
        unsigned helper = 0;
        std::vector<uint32_t> words;
        Mode mode = Mode::active;
        unsigned boundary = 0; //0 keepencoder,1 endencoder,2 realblit helper.
    };
    struct Observation {
        uint64_t uploads = 0, cacheSkips = 0, elided = 0;
        uint8_t known = 0, active = 0;
        bool stateMatched = false;
    };
    struct Capture {
        id<MTLBuffer> bytes;
        size_t rowWords = 64, rows = 0;
        std::vector<Observation> observations;
    };
    // Each row begins with all helper words. Inactive rows contain uint4
    // sentinel{0x13579bdf,0x2468ace0,0x55aa33cc,0x0f1e2d3c} per vector.
    // Remaining row words retain0xa5a5a5a5. Max64steps/256bytes per payload.
    static Capture encode(EnginePreviewMetal &, const std::vector<Step> &);
};
} // namespace DarkRecomp
