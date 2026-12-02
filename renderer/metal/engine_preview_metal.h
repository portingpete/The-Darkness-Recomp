#pragma once
#include "renderer/engine/simple_mesh.h"
#include "runtime/native/frame_integrity.h"
#include "present_lineage.h"
#include <array>
#include <filesystem>
#include <functional>
#include <memory>
#include <vector>

namespace DarkRecomp {
enum class MetalDisplayPrecision : uint8_t { Compatibility8, Original10 };
struct MetalDisplayPrecisionInfo {
    MetalDisplayPrecision mode = MetalDisplayPrecision::Compatibility8;
    uint32_t targetFormat = 0, calibratedFormat = 0;
    uint32_t lastCapturedPresentFormat = 0, lastCapturedPresentObject = 0, lastCapturedPresentStorage = 0;
    uint64_t lastCapturedPresentKey = 0, lastPresentFrameId = 0;
    uint32_t lastResolvedSourceFormat = 0;
    bool lastPresentGammaPresent = false, lastPresentGammaPiecewise = false;
    // Snapshot after the actual native display commands were encoded. A
    // matching key/source is recorded only for this same owned present frame.
    uint64_t lastEncodedDisplayFrameId = 0, lastEncodedPresentKey = 0;
    uint32_t lastEncodedCapturedPresentFormat = 0, lastEncodedSourceFormat = 0;
    bool lastEncodedDisplayGammaPresent = false, lastEncodedDisplayGammaPiecewise = false;
    bool gammaPresent = false, gammaPiecewise = false;
};
// Native arm64 renderer. The opaque view is an NSView owned by the main thread.
// All calls, including destruction, belong to that thread.
struct MetalFrameTimings {
    // IDs count native logical frames; original SDK ownership and presented
    // color ancestry require their separate proofs. GPU duration belongs to
    // completedFrameId and may lag submittedFrameId with queued rendering.
    uint64_t submittedFrameId = 0, completedFrameId = 0, droppedCompletionRecords = 0;
    double gpuMilliseconds = -1, cpuWaitMilliseconds = 0, drawableWaitMilliseconds = 0;
    // Frozen at submission for the same logical frame, then returned unchanged
    // with the actual GPU completion. A successful command alone cannot repair
    // work rejected or omitted while encoding that frame.
    Native::FrameIntegrityProof completedIntegrity;
    bool gpuSucceeded = false;
};
// Read-only cache diagnostics, derived from the allocated Metal resource rather
// than decoder provenance. nativeBCFormat is 0/RGBA, 18/BC1 or 20/BC3.
struct MetalImageInfo {
    bool cached = false;
    // A lossless optimization command was encoded for this immutable image;
    // Metal decides whether its contents benefit from hardware compression.
    bool gpuOptimizationRequested = false;
    uint32_t nativeBCFormat = 0, width = 0, height = 0, faces = 0, mipCount = 0;
    uint64_t allocatedBytes = 0;
};
struct MetalQueryInfo {
    bool coalescingRequested = false;
    uint64_t renderEncoders = 0, visibilityBuffers = 0, segments = 0;
    uint64_t reusedQueryRegions = 0, capacitySplits = 0;
};
struct MetalAttachmentInfo {
    bool omitUnusedDepthRequested = false;
    bool retainDepthColorRequested = false;
    uint64_t eligibleDraws = 0, omittedDepthDraws = 0, retainedDepthDraws = 0, requiredDepthDraws = 0;
    uint64_t retainedColorDraws = 0, retainedColorEncoders = 0;
};
struct MetalStateLookupInfo {
    uint32_t schema = 1;
    bool requested = false, frameOpen = false;
    // Requested-only CPU lookup events. Slow requests include paths which
    // throw; confirmed updates borrow only nonnil states owned by the maps.
    uint64_t depthRequests = 0, depthHits = 0, depthSlowRequests = 0, depthConfirmedUpdates = 0;
    uint64_t samplerRequests = 0, samplerPrimaryHits = 0, samplerSecondaryHits = 0;
    uint64_t samplerSlowRequests = 0, samplerConfirmedUpdates = 0;
    // A sampler request outside a known encoding/submission frame records0;
    // these IDs describe lookup hits, not successful draws or GPU completion.
    uint64_t depthLastAppliedFrame = 0, samplerLastAppliedFrame = 0, lastAppliedFrame = 0;
    // Read-only report context, not GPU completion or producer ownership.
    uint64_t completedFrames = 0, encodingFrame = 0;
};
struct MetalCalibrationInfo {
    bool dontCareRequested = false;
    uint64_t passes = 0, dontCarePasses = 0, lastFrameId = 0;
};
struct MetalAdjacentClearInfo {
    // Applied counts describe actual encoder load actions; GPU success remains
    // in the same logical frame's immutable completion proof/timing record.
    bool requested = false;
    uint64_t adjacentPairs = 0, deferredEvents = 0, fusedEvents = 0, fusedAttachments = 0;
    uint64_t fusedColor = 0, fusedDepth = 0, fusedStencil = 0, fallbackEvents = 0;
    uint64_t ineligibleFallbacks = 0, barrierFallbacks = 0, growthFallbacks = 0;
    uint64_t attachmentFallbacks = 0, drawEndFallbacks = 0, lastFrameId = 0; // Last fused frame.
};
struct MetalVertexConstantArenaInfo {
    bool requested = false;
    bool cacheRequested = false, cacheEffective = false;
    // Arena-slice comparisons only. Compare bytes sum requested lengths;
    // memcmp may stop early on a mismatch, so this is not DRAM traffic.
    uint64_t cacheComparisons = 0, cacheCompareBytes = 0, arenaReuseHits = 0, legacyReuseHits = 0;
    uint64_t largeCalls = 0, legacyCalls = 0, legacyUploads = 0, legacyHits = 0;
    uint64_t appliedBindings = 0, copyBytes = 0, pagesAllocated = 0, pagesReused = 0;
    uint64_t capFallbacks = 0, allocationFallbacks = 0, completedPages = 0, discardedPages = 0;
    uint64_t capBytes = 0, pageBytes = 0, activeBytes = 0, inFlightBytes = 0, poolBytes = 0;
    uint64_t ownedBytes = 0, peakOwnedBytes = 0;
};
struct MetalVertexConstantArenaTestAccess;
struct MetalFragmentBankTestAccess;
struct MetalVertexPrefixTestAccess;
struct MetalLogicalBloomDirtyTestAccess;
struct MetalNativeDisplayMrtTestAccess;
struct MetalDisplayPrecisionTestAccess;
struct MetalPresentBlitTestAccess;
struct MetalInactiveHelperBindTestAccess;
struct MetalInactiveHelperBindSlotInfo {
    uint64_t reachedSites = 0, skippedKnownInactive = 0, boundKnownActive = 0, boundUnknown = 0;
    uint64_t completedBindings = 0, uploads = 0, cacheSkips = 0, otherDelta = 0;
};
struct MetalInactiveHelperBindInfo {
    bool requested = false, frameOpen = false;
    // Requested-only host binding observations; GPU completion is separate.
    std::array<MetalInactiveHelperBindSlotInfo, 7> helpers{};
    uint64_t lastAppliedFrame = 0, encodingFrame = 0;
};
struct MetalPresentBlitInfo {
    bool requested = false;
    // Encoded-copy counters, not successful-GPU or FPS claims. Default OFF
    // does not update these hot counters; completion proofs remain separate.
    uint64_t attempted = 0, eligible = 0, applied = 0, failed = 0, fallbacks = 0;
    uint64_t precisionFallbacks = 0, formatFallbacks = 0, extentFallbacks = 0, resourceFallbacks = 0;
    uint64_t aliasFallbacks = 0, queryFallbacks = 0, gainFallbacks = 0, lastAppliedFrameId = 0;
};
struct MetalNativeDisplayMrtInfo {
    bool requested = false, lastLayoutOneToOne = false;
    // Encoded pass counts; success still requires the matching immutable GPU
    // completion proof. lastFrameId is the last applied MRT frame.
    uint64_t calls = 0, eligible = 0, applied = 0, nativePasses = 0, lastFrameId = 0;
    uint64_t settingsFallbacks = 0, gammaFallbacks = 0, layoutFallbacks = 0;
    uint64_t textureFallbacks = 0, queryFallbacks = 0, pipelineFallbacks = 0;
    // Last observed actual backing extents, never a requested CLI resolution.
    double viewBackingWidth = 0, viewBackingHeight = 0;
    double childBackingWidth = 0, childBackingHeight = 0;
    double childBackingX = 0, childBackingY = 0;
    uint32_t drawableWidth = 0, drawableHeight = 0;
};
struct MetalDisplayFetchInfo {
    bool requested = false;
    // Requested-only encoding observations. nativePasses/nativeDraws include
    // the original path on a dispatch fallback; GPU success is separate.
    uint64_t calls = 0, eligible = 0, applied = 0, nativePasses = 0, nativeDraws = 0, fallbacks = 0;
    uint64_t precisionFallbacks = 0, deviceFallbacks = 0, settingsFallbacks = 0;
    uint64_t gammaFallbacks = 0, textureFallbacks = 0, queryFallbacks = 0, pipelineFallbacks = 0;
    uint64_t lastAppliedFrameId = 0;
};
struct MetalOriginal10DisplayMrtInfo {
    bool requested = false, deviceSupported = false, lastRenderExtentsMatch = false;
    // Requested-only encoded observations. Completion proofs remain separate.
    uint64_t calls = 0, eligible = 0, applied = 0, nativePasses = 0, nativeDraws = 0, fallbacks = 0;
    uint64_t precisionFallbacks = 0, deviceFallbacks = 0, settingsFallbacks = 0;
    uint64_t gammaFallbacks = 0, layoutFallbacks = 0, textureFallbacks = 0;
    uint64_t queryFallbacks = 0, pipelineFallbacks = 0, lastAppliedFrameId = 0;
    double viewBackingWidth = 0, viewBackingHeight = 0;
    double childBackingWidth = 0, childBackingHeight = 0, childBackingX = 0, childBackingY = 0;
    // Actual native texture pixels. Cocoa backing is diagnostic only and can
    // fit this unchanged drawable into a smaller/differently shaped view.
    uint32_t sourceWidth = 0, sourceHeight = 0, calibratedWidth = 0, calibratedHeight = 0;
    uint32_t drawableWidth = 0, drawableHeight = 0;
};
struct MetalFragmentBankInfo {
    bool requested = false;
    uint64_t calls = 0, compactCalls = 0, fullCalls = 0;
    uint64_t compactUploads = 0, fullUploads = 0, compactHits = 0, fullHits = 0, uploadedBytes = 0;
    uint64_t qualifiedShaders = 0, fullShaders = 0;
};
struct MetalVertexPrefixInfo {
    bool requested = false;
    // Selection and transport observations only; GPU completion remains a
    // separate immutable proof. OFF leaves these new hot counters untouched.
    uint64_t calls = 0, eligibleDraws = 0, appliedDraws = 0, fullCalls = 0;
    uint64_t skinningFallbacks = 0, rangeFallbacks = 0, programFallbacks = 0;
    uint64_t qualifiedPrograms = 0, fullPrograms = 0;
    uint64_t compactUploads = 0, compactHits = 0, fullUploads = 0, fullHits = 0, uploadedBytes = 0;
    // In a mixed64+128 run, compact/applied refer to this policy's width,
    // full refers only to4096, and otherPrefix identifies the other width.
    // uploadedBytes is this policy view's total: never sum the two views.
    uint64_t compactUploadedBytes = 0, fullUploadedBytes = 0;
    uint64_t otherPrefixCalls = 0, otherPrefixUploads = 0, otherPrefixHits = 0;
    uint64_t otherPrefixPrograms = 0, otherPrefixUploadedBytes = 0;
};
struct MetalLogicalBloomDirtyInfo {
    bool requested = false;
    // Encoded conversion work, not GPU completion/time. fullEquivalentPixels
    // counts the old full conversion for each invalid-cache conversion only;
    // clean-cache reads already reused by the baseline are counted separately.
    uint64_t calls = 0, reuses = 0, fullConversions = 0, partialConversions = 0;
    uint64_t conversionPixels = 0, fullEquivalentPixels = 0, fallbacks = 0;
};
struct MetalPreclearStencilInfo {
    bool requested = false, deferredAllStoreControl = false, frameOpen = false;
    // Encoding observations only. GPU completion/proof remains independent.
    uint64_t deferredStencilEncoders = 0, finalizedStore = 0, finalizedDontCare = 0;
    uint64_t exceptionStoreFinalizations = 0, shutdownStoreFinalizations = 0;
    uint64_t badDeferredOwner = 0, outstandingDeferred = 0;
    uint64_t clearCalls = 0, exactFlag32Calls = 0, eligibleFullMatches = 0, encodedDiscards = 0;
    uint64_t replacementClearsEncoded = 0, replacementEncoderFailures = 0;
    uint64_t fallbackFlags = 0, fallbackPolicy = 0, fallbackQuery = 0, fallbackNoEncoder = 0;
    uint64_t fallbackNotDeferred = 0, fallbackMissing = 0, fallbackGrowthOrOverflow = 0;
    uint64_t fallbackPartial = 0, fallbackIdentity = 0, fallbackShape = 0, fallbackPassAllocation = 0;
    uint64_t lastAppliedFrame = 0, encodingFrame = 0;
};
struct MetalInEncoderStencilInfo {
    bool requested = false, frameOpen = false;
    // Encoding observations only; source/encode/GPU receipts remain separate.
    uint64_t calls = 0, exactFlag32Calls = 0, eligible = 0, applied = 0, helperDraws = 0, fallbacks = 0;
    uint64_t fallbackFlags = 0, fallbackPolicy = 0, fallbackQuery = 0, fallbackNoEncoder = 0;
    uint64_t fallbackMissing = 0, fallbackGrowthOrOverflow = 0, fallbackPartial = 0;
    uint64_t fallbackIdentity = 0, fallbackShape = 0, fallbackPreflight = 0;
    uint64_t sameEncoderApplications = 0, sameCommandApplications = 0;
    uint64_t newEncoderDelta = 0, newSubmittedDelta = 0;
    uint64_t lastAppliedFrame = 0, encodingFrame = 0, lastEncoderGeneration = 0;
    uint64_t lastEncoderBefore = 0, lastEncoderAfter = 0, lastCommandBefore = 0, lastCommandAfter = 0;
    uint64_t lastColorResource = 0, lastDepthResource = 0;
    uint32_t width = 0, height = 0;
};
struct MetalInEncoderPartialStencilInfo {
    bool requested = false, frameOpen = false;
    // Called only after the unchanged full-clear policy declines. These draws
    // already exist in the baseline partial-clear path; no extra-draw claim.
    uint64_t calls = 0, exactFlag32Calls = 0, eligible = 0, applied = 0, helperDraws = 0, fallbacks = 0;
    uint64_t fallbackFlags = 0, fallbackPolicy = 0, fallbackQuery = 0, fallbackNoEncoder = 0;
    uint64_t fallbackMissing = 0, fallbackGrowthOrOverflow = 0, fallbackEmpty = 0, fallbackFull = 0;
    uint64_t fallbackIdentity = 0, fallbackShape = 0, fallbackNonfiniteDepth = 0, fallbackPreflight = 0;
    uint64_t sameEncoderApplications = 0, sameCommandApplications = 0;
    uint64_t newEncoderDelta = 0, newSubmittedDelta = 0;
    uint64_t lastAppliedFrame = 0, encodingFrame = 0, lastEncoderGeneration = 0;
    uint64_t lastEncoderBefore = 0, lastEncoderAfter = 0, lastCommandBefore = 0, lastCommandAfter = 0;
    uint64_t lastColorResource = 0, lastDepthResource = 0;
    uint32_t width = 0, height = 0;
    uint32_t lastScissorX = 0, lastScissorY = 0, lastScissorWidth = 0, lastScissorHeight = 0;
    uint32_t lastDepthBits = 0;
};
class EnginePreviewMetal {
    friend struct MetalVertexConstantArenaTestAccess;
    friend struct MetalFragmentBankTestAccess;
    friend struct MetalVertexPrefixTestAccess;
    friend struct MetalLogicalBloomDirtyTestAccess;
    friend struct MetalNativeDisplayMrtTestAccess;
    friend struct MetalDisplayPrecisionTestAccess;
    friend struct MetalPresentBlitTestAccess;
    friend struct MetalPreclearStencilTestAccess;
    friend struct MetalInactiveHelperBindTestAccess;
    friend struct MetalOriginal10DisplayMrtTestAccess;
    friend struct MetalInEncoderStencilTestAccess;
    friend struct MetalInEncoderPartialStencilTestAccess;
    struct Impl;
    std::unique_ptr<Impl> impl_;

  public:
    EnginePreviewMetal(void *view, uint32_t width, uint32_t height, uint32_t scale = 1,
                       const std::function<void()> &startup = {},
                       MetalDisplayPrecision precision = MetalDisplayPrecision::Compatibility8);
    ~EnginePreviewMetal();
    EnginePreviewMetal(const EnginePreviewMetal &) = delete;
    EnginePreviewMetal &operator=(const EnginePreviewMetal &) = delete;
    bool resizeRenderTarget(uint32_t width, uint32_t height, uint32_t scale);
    // Main-thread view layout/backing changes fit only the presentation layer.
    // Native targets, internal scale and drawable pixel dimensions stay fixed.
    void layoutPresentation() noexcept;
    uint32_t renderWidth() const;
    uint32_t renderHeight() const;
    uint32_t renderScale() const;
    void render(const std::vector<SimpleMesh> &meshes, Native::PreviewFramePart part = {});
    void copyToDisplay();
    bool frameInProgress() const;
    bool worldPresented() const;
    Native::FrameIntegrityProof frameIntegrity() const noexcept;
    // Immutable observation of the last sealed logical frame's actual color
    // ancestry. Original source ownership and successful GPU completion remain
    // separate, same-frame proofs; this does not claim physical scanout.
    MetalPresentLineage::Proof presentLineage() const noexcept;
    bool preloadImage(const std::shared_ptr<const ColorImage> &image);
    MetalImageInfo imageInfo(const std::shared_ptr<const ColorImage> &image) const noexcept;
    uint64_t textureOptimizationCount() const noexcept;
    MetalQueryInfo queryInfo() const noexcept;
    MetalAttachmentInfo attachmentInfo() const noexcept;
    MetalStateLookupInfo stateLookupInfo() const noexcept;
    MetalCalibrationInfo calibrationInfo() const noexcept;
    MetalAdjacentClearInfo adjacentClearInfo() const noexcept;
    MetalVertexConstantArenaInfo constantArenaInfo() const noexcept;
    MetalFragmentBankInfo fragmentBankInfo() const noexcept;
    MetalVertexPrefixInfo vertexPrefixInfo() const noexcept;
    MetalVertexPrefixInfo vertexPrefix128Info() const noexcept;
    MetalLogicalBloomDirtyInfo logicalBloomDirtyInfo() const noexcept;
    MetalNativeDisplayMrtInfo nativeDisplayMrtInfo() const noexcept;
    MetalDisplayFetchInfo displayFetchInfo() const noexcept;
    MetalOriginal10DisplayMrtInfo original10DisplayMrtInfo() const noexcept;
    MetalPreclearStencilInfo preclearStencilInfo() const noexcept;
    MetalInEncoderStencilInfo inEncoderStencilInfo() const noexcept;
    MetalInEncoderPartialStencilInfo inEncoderPartialStencilInfo() const noexcept;
    MetalDisplayPrecisionInfo displayPrecisionInfo() const noexcept;
    MetalPresentBlitInfo presentBlitInfo() const noexcept;
    MetalInactiveHelperBindInfo inactiveHelperBindInfo() const noexcept;
    // Logical RGBA8 diagnostics. Original10 storage is read back raw and
    // decoded only on the CPU; this does not narrow the display pipeline.
    // They never substitute the pre-gamma screenshot target or publish a
    // logical guest frame. Call only outside an unfinished frame.
    std::vector<uint8_t> readCalibrationPixels();
    void poisonCalibration(std::array<uint8_t, 4> color);
    size_t textureBudget() const;
    uint32_t readPixel(uint32_t x, uint32_t y);
    std::vector<uint8_t> readPixels();
    void saveBmp(const std::filesystem::path &path);
    void printPerformance() const;
    MetalFrameTimings timings() const noexcept;
    void takeCompletedTimings(std::vector<MetalFrameTimings> &output);
    // Submit a complete guest frame without presenting a drawable. Completion
    // remains asynchronous and uses the same ordered retirement as display.
    void submitToGpu();
    void waitForGpu();
    void setDiagnostics(bool enabled);
    void inspectNextWorldFrame();
    // Compile the actual native material wrappers and representative original
    // vertex permutations on this GPU. Used by the build regression suite.
    static uint32_t validateShaders();
};
} // namespace DarkRecomp
