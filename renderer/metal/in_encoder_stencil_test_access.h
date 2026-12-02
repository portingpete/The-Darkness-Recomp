#pragma once
#include "engine_preview_metal.h"
namespace DarkRecomp {
// Internal scalar observations/configuration only: no encoder, submit, wait,
// resource ownership or frame-ID creation. Raw capture uses the existing seam.
struct MetalInEncoderStencilTestAccess {
    struct Snapshot {
        uint64_t command = 0, encoder = 0, generation = 0, renderEncoders = 0, submittedCount = 0;
        uint64_t colorResource = 0, depthResource = 0;
        uint32_t colorWidth = 0, colorHeight = 0, depthWidth = 0, depthHeight = 0;
        bool activeQuery = false, visibility = false;
    };
    static Snapshot snapshot(const EnginePreviewMetal &);
    // Simulated unavailable preflight input before any work. No claim that an
    // actual Metal allocation failed; the normal clear must remain available.
    static void forcePreflightMiss(EnginePreviewMetal &);
};
}
