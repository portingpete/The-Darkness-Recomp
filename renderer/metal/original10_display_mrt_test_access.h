#pragma once
#include "engine_preview_metal.h"
#import <Metal/Metal.h>
namespace DarkRecomp {
// Internal pre-work unavailable-pipeline control, not an actual Metal allocation failure.
struct MetalOriginal10DisplayMrtTestAccess {
    static void forcePipelineFallback(EnginePreviewMetal &);
    // Shared texture gate only; never encode unsafe alias/view/cube feedback.
    static bool texturesEligible(EnginePreviewMetal &, id<MTLTexture> source,
                                 id<MTLTexture> calibrated, id<MTLTexture> output);
};
} // namespace DarkRecomp
