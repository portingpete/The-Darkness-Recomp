#pragma once
#include "engine_preview_metal.h"
namespace DarkRecomp {
// Reuse MetalInEncoderStencilTestAccess::snapshot for scalar ownership facts.
// No submit, wait, resource ownership, encoder creation or invented frame IDs.
struct MetalInEncoderPartialStencilTestAccess {
    // Partial-only simulated unavailable preflight, configured before work.
    // The full-clear policy and real Metal allocation behavior are untouched.
    static void forcePreflightMiss(EnginePreviewMetal &);
};
}
