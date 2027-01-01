#pragma once
#include <cstdint>

namespace DarkRecomp {
// Cumulative work on the display thread. Performance reports never reset
// these counters. Preloads are a subset of images, compiles a subset of
// on-demand vertex shader creation. Neither subset is additive.
struct RenderWorkCounters {
    uint64_t draws=0, imageUploads=0, imageUploadBytes=0, geometryUploads=0, geometryUploadBytes=0;
    uint64_t transientUploadBytes=0, surfaceCreates=0, vertexShaders=0, vertexShaderCompiles=0, uploadDeferred=0;
    double imageUploadMs=0, geometryUploadMs=0, transientUploadMs=0, surfaceMs=0, decodeMs=0;
    uint64_t preloadUploads=0, preloadBytes=0;
    double preloadMs=0, vertexShaderCreateMs=0, vertexShaderCompileMs=0;

    RenderWorkCounters since(const RenderWorkCounters& previous) const noexcept {
        return {
            .draws = draws - previous.draws,
            .imageUploads = imageUploads - previous.imageUploads,
            .imageUploadBytes = imageUploadBytes - previous.imageUploadBytes,
            .geometryUploads = geometryUploads - previous.geometryUploads,
            .geometryUploadBytes = geometryUploadBytes - previous.geometryUploadBytes,
            .transientUploadBytes = transientUploadBytes - previous.transientUploadBytes,
            .surfaceCreates = surfaceCreates - previous.surfaceCreates,
            .vertexShaders = vertexShaders - previous.vertexShaders,
            .vertexShaderCompiles = vertexShaderCompiles - previous.vertexShaderCompiles,
            .uploadDeferred = uploadDeferred - previous.uploadDeferred,
            .imageUploadMs = imageUploadMs - previous.imageUploadMs,
            .geometryUploadMs = geometryUploadMs - previous.geometryUploadMs,
            .transientUploadMs = transientUploadMs - previous.transientUploadMs,
            .surfaceMs = surfaceMs - previous.surfaceMs,
            .decodeMs = decodeMs - previous.decodeMs,
            .preloadUploads = preloadUploads - previous.preloadUploads,
            .preloadBytes = preloadBytes - previous.preloadBytes,
            .preloadMs = preloadMs - previous.preloadMs,
            .vertexShaderCreateMs = vertexShaderCreateMs - previous.vertexShaderCreateMs,
            .vertexShaderCompileMs = vertexShaderCompileMs - previous.vertexShaderCompileMs,
        };
    }
};
} // namespace DarkRecomp
