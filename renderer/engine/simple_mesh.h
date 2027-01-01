#pragma once
#include "original_bc_texture.h"
#if defined(__APPLE__)
#include "runtime/native/frame_lifecycle.h"
#include "runtime/native/frame_integrity.h"
#include "runtime/native/render_frame_witness.h"
#endif
#if defined(_WIN32)
#include "texture_pixel_storage.h"
#endif
#include <array>
#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstddef>
#include <memory>
#if defined(__APPLE__)
#include <vector>

namespace DarkRecomp {
namespace Native {
// One source intent, created before capture. Intermediate fallback attempts
// share this scope; only the final queue/safe-empty/lost outcome is counted.
class PreviewCaptureScope {
    FrameIntegrityTicket ticket_;
    FrameIntegrityOutcome outcome_ = FrameIntegrityOutcome::unknown;
    FrameIntegrityReason reason_ = FrameIntegrityReason::capture;
    unsigned acceptedOutputs_ = 0;
    bool terminalUnsafe_ = false;
    bool captureAllowed_ = true, admission_ = false;
    RenderFrameWitness::Intent renderIntent_;
public:
    explicit PreviewCaptureScope(bool enabled = true, FrameIntegrityReason unresolved = FrameIntegrityReason::capture,
                                 RenderFrameWitness::SourceSpec source = {});
    ~PreviewCaptureScope() noexcept;
    PreviewCaptureScope(const PreviewCaptureScope&) = delete;
    PreviewCaptureScope& operator=(const PreviewCaptureScope&) = delete;
    void accepted(bool equivalentFallback = false) noexcept;
    void empty() noexcept;
    void rejected(FrameIntegrityReason reason) noexcept;
    void unknown(FrameIntegrityReason reason) noexcept;
    void finish() noexcept;
    RenderFrameWitness::Command commandWitness() noexcept; // Existing queue lock held.
    bool captureAllowed() const noexcept { return captureAllowed_; }
};
// The real video-only evidence lease, also usable by queue contract tests.
// It owns no decoded pixels or guest resources.
class PreviewVideoCaptureScope {
    bool known_=false, allowed_=true, admitted_=false;
    RenderFrameWitness::Intent intent_;
public:
    explicit PreviewVideoCaptureScope(uint8_t* base);
    ~PreviewVideoCaptureScope() noexcept;
    PreviewVideoCaptureScope(const PreviewVideoCaptureScope&)=delete;
    PreviewVideoCaptureScope& operator=(const PreviewVideoCaptureScope&)=delete;
    bool captureAllowed() const noexcept { return allowed_; }
    void known(bool value=true) noexcept { known_=value; }
};
struct WorldDraw;struct WorldClear;struct WorldResolve;struct WorldTexture;struct StoredDraw;struct WorldQuery;struct DisplayGamma;
#else
#include <optional>
#include <span>
#include <vector>
#include "preview_frame_diagnostics.h"
#include "unowned_reference.h"

namespace DarkRecomp {
namespace Native {
struct WorldDraw;struct WorldClear;struct WorldResolve;struct WorldTexture;struct StoredDraw;struct WorldQuery;struct DisplayGamma;
struct StoredGeometry;
// The GPU needs immutable geometry and prepared constants, not a second copy
// of the 4 KiB engine constant bank used to validate those constants.
struct WorldGeometry {
    std::shared_ptr<const StoredGeometry> vertices, indices;
    uint32_t firstIndex=0,indexCount=0;
    uint32_t pinEpoch=0; // As StoredDraw::pinEpoch: nonzero when the two references own nothing.
    explicit operator bool() const {return vertices && indices;}
};
#endif
enum class PromptRenderContext : uint8_t { Menu = 0, Gameplay = 1 };
// Original UI owners scope the producer; queued draws retain their own copy.
// Outside a verified gameplay HUD owner, menu alternatives remain available.
PromptRenderContext currentPromptRenderContext() noexcept;
PromptRenderContext setPromptRenderContext(PromptRenderContext context) noexcept;
class ScopedPromptRenderContext {
    PromptRenderContext previous_;
public:
    explicit ScopedPromptRenderContext(PromptRenderContext context) noexcept
        : previous_(setPromptRenderContext(context)) {}
    ~ScopedPromptRenderContext() noexcept { setPromptRenderContext(previous_); }
    ScopedPromptRenderContext(const ScopedPromptRenderContext&) = delete;
    ScopedPromptRenderContext& operator=(const ScopedPromptRenderContext&) = delete;
    ScopedPromptRenderContext(ScopedPromptRenderContext&&) = delete;
    ScopedPromptRenderContext& operator=(ScopedPromptRenderContext&&) = delete;
};
// Original VBManager queues HUD geometry before executing it. Contexts live
// only in a known manager frame and are invalidated by allocation/re-enqueue.
// Unknown managers, addresses and exhausted budgets resolve to Menu.
void resetQueuedPromptContexts(uint8_t* base, uint32_t manager) noexcept;
void retireQueuedPromptContexts() noexcept;
void retireQueuedPromptContexts(uint8_t* base, uint32_t manager) noexcept;
uint64_t queuedPromptGeneration(uint8_t* base, uint32_t manager) noexcept;
void forgetQueuedPromptContext(uint8_t* base, uint32_t manager, uint32_t draw) noexcept;
void forgetQueuedPromptContext(uint8_t* base, uint32_t manager, uint32_t draw, uint64_t generation) noexcept;
void recordQueuedPromptContext(uint8_t* base, uint32_t manager, uint32_t draw, PromptRenderContext context) noexcept;
void recordQueuedPromptContext(uint8_t* base, uint32_t manager, uint32_t draw, PromptRenderContext context, uint64_t generation) noexcept;
PromptRenderContext queuedPromptContext(uint8_t* base, uint32_t manager, uint32_t draw) noexcept;
PromptRenderContext queuedPromptContext(uint8_t* base, uint32_t manager, uint32_t draw, uint64_t generation) noexcept;
// Subtitle ownership follows the same original VB frame/generation lifetime.
// The queued value is independent of gameplay prompt/icon ownership.
bool currentSubtitleRenderContext() noexcept;
bool setSubtitleRenderContext(bool subtitle) noexcept;
class ScopedSubtitleRenderContext {
    bool previous_;
public:
    explicit ScopedSubtitleRenderContext(bool subtitle) noexcept
        : previous_(setSubtitleRenderContext(subtitle)) {}
    ~ScopedSubtitleRenderContext() noexcept { setSubtitleRenderContext(previous_); }
    ScopedSubtitleRenderContext(const ScopedSubtitleRenderContext&) = delete;
    ScopedSubtitleRenderContext& operator=(const ScopedSubtitleRenderContext&) = delete;
};
void recordQueuedSubtitleContext(uint8_t* base, uint32_t manager, uint32_t draw, bool subtitle, uint64_t generation) noexcept;
bool queuedSubtitleContext(uint8_t* base, uint32_t manager, uint32_t draw, uint64_t generation) noexcept;
}
struct SimpleVertex { float position[3]; float uv[2]; float color[4]; };
struct AlphaImage {
    uint32_t width = 0, height = 0;
    std::vector<uint8_t> pixels;
};
// Several 2D BC1 comic spreads are wider than 2048 (up to 2771 x 2048).
// The decoded base remains bounded to 24 MiB and at most 12 mip levels.
constexpr bool validAuthoredColorExtent(uint32_t width, uint32_t height, bool bc1) {
    return width && height && width <= (bc1 ? 3072u : 2048u) && height <= 2048;
}
#if defined(__APPLE__)
struct ColorImage {
    uint32_t width = 0, height = 0;
    uint32_t faces = 1;
#else
// Cache-line aligned: std::make_shared then keeps the reference counts, which
// the engine thread writes for every draw that samples the image, off the
// line holding the fields the display thread reads for every such draw.
struct alignas(64) ColorImage : std::enable_shared_from_this<ColorImage> {
    ColorImage() noexcept {} // Not an aggregate: its base cannot be list-initialized.
#if defined(_WIN32)
    ColorImage(const ColorImage&) = default;
    ColorImage(ColorImage&&) noexcept = default;
    ColorImage& operator=(const ColorImage&) = default;
    ColorImage& operator=(ColorImage&&) noexcept = default;
    ~ColorImage() noexcept {
        // Formats 0 and 4 are the decoded BC1 and BC3 codec tags.
        if (authoredMips && !firstMip && faces == 1 && !promptOrigin && !generatedSubtitleFont &&
            (sourceCodec == 0 || sourceCodec == 4 || sourceCodec == 49))
            Native::TexturePixelStorage::retire(pixels);
    }
#endif
    uint32_t width = 0, height = 0;
    uint32_t faces = 1;
    GpuCacheLink gpuImgLink;
#endif
    std::vector<uint8_t> pixels; // Owned, tightly packed RGBA8.
    uint32_t sourceCodec = 0; // Decoder provenance only; all owned levels contain RGBA8 pixels.
    // Host-rasterized subtitle atlases have their own width limit.
    bool generatedSubtitleFont = false;
    // Verified original prompt origin, owned with this immutable generation.
    // Unknown (0) renders the original pixels; a known origin selects a cached
    // native icon at the render boundary. Set once at publish; never mutated
    // by queued draws. Encodes Prompts::Origin without a header cycle.
    uint8_t promptOrigin = 0;
#if defined(_WIN32)
    // Immutable world-cache generations can own the original blocks alone.
    // The level slots stay present so that sampler LODs never get rebased.
    bool blocksOnly = false;
#endif
    // Each authored lower level owns tightly packed RGBA8 for all faces.
    // A decoded resource with maxLOD=0 has one authored level. Images supplied
    // only as a base by CPU callers retain the generated-mip fallback.
    std::vector<std::vector<uint8_t>> mips;
    bool authoredMips = false;
    // Original resource-relative index of the first uploaded level. Missing
    // leading levels stay empty; dimensions and mip indices are never rebased.
    unsigned firstMip = 0;
    // Optional exact source blocks, independently budgeted. Copying this
    // image drops the proof; moving/sharing unchanged ownership retains it.
    // In-place pixel transforms must reset it before editing.
    OriginalBCTextureCache originalBC;
#if defined(_WIN32)
    // D3D11 needs a block-aligned top level. Keep sparse and generated images
    // on the regular RGBA path, including all prompt and subtitle replacements.
    const OriginalBCTexture* nativeBlocks() const noexcept {
        const auto* bc=originalBC.value.get();
        if(!bc || !authoredMips || firstMip || promptOrigin || generatedSubtitleFont ||
           (width&3) || (height&3) || !bc->matches(width,height,faces,0,mips.size()+1))return nullptr;
        if((bc->format==OriginalBCFormat::bc1 && sourceCodec==0) ||
           (bc->format==OriginalBCFormat::bc3 && sourceCodec==4))return bc;
        return nullptr;
    }
    bool worldValid() const {
        if(!blocksOnly)return valid();
        if(!pixels.empty() || !nativeBlocks())return false;
        for(const auto& level:mips)if(!level.empty())return false;
        return true;
    }
#endif
    // CPU consumers require addressable RGBA pixels at every resident level.
    bool valid() const {
#if defined(_WIN32)
        if(blocksOnly)return false;
#endif
        const bool extent = generatedSubtitleFont
            ? width && height && width <= 4096 && height <= 2048 && faces == 1
            : validAuthoredColorExtent(width, height, sourceCodec == 0 && faces == 1);
        if(!extent || (faces!=1 && faces!=6) ||
           (faces==6 && width!=height) || mips.size()>=unsigned(std::bit_width((std::max)(width,height))) ||
           firstMip>mips.size() || (!authoredMips && (firstMip || !mips.empty())))return false;
        for(unsigned mip=0;mip<=mips.size();++mip) {
            const auto& data=mip?mips[mip-1]:pixels;
            const std::size_t expected=mip<firstMip?0:std::size_t((std::max)(1u,width>>mip))*
                (std::max)(1u,height>>mip)*faces*4;
            if(data.size()!=expected)return false;
        }
        return true;
    }
    std::size_t bytes() const {
#if defined(_WIN32)
        if(blocksOnly)return originalBC.value ? originalBC.value->bytes() : 0;
#endif
        std::size_t total = pixels.size();
        for (const auto& mip : mips) total += mip.size();
        return total;
    }
    // Charge CPU export and conversion budgets before allocating the pixels.
    std::size_t rgbaBytes() const {
#if defined(_WIN32)
        if(blocksOnly) {
            if(!worldValid())return SIZE_MAX;
            std::size_t total=0;
            for(unsigned mip=0;mip<=mips.size();++mip)
                total+=size_t((std::max)(1u,width>>mip))*(std::max)(1u,height>>mip)*faces*4;
            return total;
        }
#endif
        return bytes();
    }
};
struct VideoFrame {
    uint32_t width = 0, height = 0;
    std::vector<uint8_t> luma, chroma; // Full-size Y; half-size BE A8L8 bytes V,U.
    double timestampSeconds = 0;
};
struct SimpleMesh {
#if defined(__APPLE__)
    Native::RenderFrameWitness::Command renderWitness;
    std::shared_ptr<const Native::DisplayGamma> displayGamma;
    std::shared_ptr<Native::WorldQuery> worldQuery;
    bool worldQueryBegin=false;
    std::shared_ptr<const Native::WorldDraw> world;
    std::shared_ptr<const Native::WorldClear> worldClear;
    std::shared_ptr<const Native::WorldResolve> worldResolve;
    std::shared_ptr<const Native::WorldTexture> worldPresent;
#else
    // Hot world-repeat fields live on the first 64-byte cache line for EnginePreviewD3D11::render.
    std::shared_ptr<const Native::WorldDraw> world;
    Native::WorldGeometry repeat;
    // Set on the first command of a part: the owners of what the part's world
    // draws refer to without owning (unowned_reference.h). Keep it with the
    // commands for as long as any of them is used.
    std::shared_ptr<const void> retained;
    std::shared_ptr<const Native::WorldClear> worldClear;
    std::shared_ptr<const Native::WorldResolve> worldResolve;
    std::shared_ptr<const Native::WorldTexture> worldPresent;
    std::shared_ptr<const Native::DisplayGamma> displayGamma;
    std::shared_ptr<Native::WorldQuery> worldQuery;
    bool worldQueryBegin=false;
    Native::PromptRenderContext promptContext = Native::PromptRenderContext::Menu;
    bool subtitle = false;
    bool opaque = false;
    uint32_t textureId = 0;
#endif
    std::vector<SimpleVertex> vertices;
    std::vector<uint16_t> indices;
    std::array<float, 16> projection{};
    std::shared_ptr<const AlphaImage> texture;
    std::shared_ptr<const VideoFrame> video;
    std::shared_ptr<const ColorImage> colorTexture;
#if defined(__APPLE__)
    uint32_t textureId = 0;
    bool opaque = false;
    Native::PromptRenderContext promptContext = Native::PromptRenderContext::Menu;
    bool subtitle = false;
#endif
};

namespace Native {
bool copyRenderMemory(uint8_t* base, uint64_t address, void* output, size_t size);
#if !defined(__APPLE__)
struct RenderMemoryRead {
    uint64_t address;
    void* output;
    size_t size;
};
inline constexpr size_t maxRenderMemoryBatchReads = 8;
// Execute a bounded sequence of exact copies under one fault guard. Preserve
// order and stop at the first invalid/unreadable range; prior outputs may be
// written and later outputs remain untouched. Callers publish only on success.
// Batch only independent reads whose original path had no intervening checks.
bool copyRenderMemoryBatch(uint8_t* base, std::span<const RenderMemoryRead> reads);
#endif
// Compare an owned snapshot with the current readable bytes. A mismatch or
// inaccessible range fails; no second temporary copy of the bank is needed.
bool equalRenderMemory(uint8_t* base, uint64_t address, const void* expected, size_t size);
// Exact 68-byte CPU vertex descriptor consumed by original 8225CDD8.
// This bounded subset accepts position/UV0/color; unsupported streams reject.
const char* decodeSimpleMesh(uint8_t* base, uint32_t descriptor, uint32_t indices,
                             uint32_t triangles, SimpleMesh& result, bool allowWhiteColor = false);
const char* decodeAlphaImage(uint8_t* base, uint32_t image, AlphaImage& result);
const char* decodeColorImage(uint8_t* base, uint32_t image, ColorImage& result);
const char* decodeUploadImage(uint8_t* base,uint32_t image,uint32_t pixels,ColorImage& result);
uint32_t worldTextureTiledOffset(uint32_t x,uint32_t y,uint32_t width,uint32_t bytesPerBlock);
const char* decodeWorldTextureImage(uint8_t* base,uint32_t object,ColorImage& result,unsigned firstMip=0);
#if defined(_WIN32)
// For world-cache misses only. Use expandWorldImage before accessing CPU pixels.
const char* recoverWorldTextureImage(uint8_t* base,uint32_t object,ColorImage& result,unsigned firstMip=0);
std::shared_ptr<const ColorImage> compactWorldImage(std::shared_ptr<const ColorImage> image);
bool expandWorldImage(const ColorImage& source, ColorImage& rgba);
// Decode one resident level outside the capture mutex. The byte limit
// includes the temporary face used while assembling a cube.
bool expandWorldMip(const ColorImage& source, unsigned mip, std::vector<uint8_t>& rgba,
                    uint64_t available);
std::shared_ptr<const ColorImage> previewUploadSeed(uint32_t id, uint32_t resource);
#endif
const char* decodeVideoFrame(uint8_t* base, uint32_t frame, VideoFrame& result);
void enableEnginePreview();
// Configure before the game starts; tests retain the conservative default.
void setPreviewTextureBudget(size_t bytes);
bool enginePreviewEnabled();
void previewPrepareTexture(uint32_t textureId);
// Completed upload snapshots; resource identity prevents incremental updates
// from borrowing another generation or a different texture subobject.
std::shared_ptr<const ColorImage> previewCapturedTexture(uint32_t id,uint32_t resource);
void previewPublishTexture(uint32_t id,uint32_t resource,std::shared_ptr<const ColorImage> image);
#if !defined(__APPLE__)
void previewTouchTextureGeneration(uint32_t id);
#endif
// Optional render-thread preloading of completed immutable upload snapshots.
// The bounded queue retains weak references only. A successful pop may yield
// nullptr when the source expired; false means the queue is empty.
bool takePreviewTexturePreload(std::shared_ptr<const ColorImage>& image);
struct PreviewTexturePreloadCounters {
    uint64_t queued=0,taken=0,expired=0,overflow=0;
    size_t pending=0;
};
PreviewTexturePreloadCounters previewTexturePreloadCounters();
void previewObserveImage(uint8_t* base, uint32_t image, uint32_t textureId, uint32_t mip);
// A font definition binds to this owned upload generation, never an ID alone.
std::shared_ptr<const AlphaImage> previewAlphaImageForSubtitleFont(uint32_t textureId) noexcept;
std::shared_ptr<const ColorImage> previewColorImageForSubtitleFont(uint32_t textureId) noexcept;
#if defined(_WIN32)
std::shared_ptr<const ColorImage> previewColorImageForSubtitleFont(uint32_t textureId,const ColorImage* generation) noexcept;
#endif
void previewObserveVideo(uint8_t* base, uint32_t container, uint32_t localId);
// Adaptive prompt icon substitution, resolved at the render boundary.
// Returns nullptr to keep the original controller artwork.
enum class PromptRenderSource : uint8_t { KeyboardMouse = 0, Controller = 1, PlayStation = 2 };
std::shared_ptr<const ColorImage> promptReplacementFor(uint32_t textureId,
    const std::shared_ptr<const ColorImage>& image, PromptRenderSource source, PromptRenderContext context);
// Immediate-path variant with the draw's sampled UV bounds so atlas tiles and
// wide canvases keep exact sample behavior (aspect-preserved icon fit).
std::shared_ptr<const ColorImage> promptReplacementForUv(uint32_t textureId,
    const std::shared_ptr<const ColorImage>& image, PromptRenderSource source, PromptRenderContext context,
    float u0, float v0, float u1, float v1);
// Bounded scoped capture for verified original names. Hooks open a scope for
// the fetching image address, commit an origin (including Unknown/0, which
// invalidates), and close the scope so nesting restores. Commits are accepted
// only inside an active scope; direct unscoped commits are ignored (the
// upload-origin collector still receives direct notes independently).
// previewObserveImage consumes and clears even on early returns; a later
// unknown image reusing an address cannot inherit. No permanent map.
void previewBeginPromptCapture(uint32_t imageAddress);
bool previewCommitPromptOrigin(uint32_t imageAddress, uint8_t origin);
void previewEndPromptCapture();
// Consumes the pending origin for an image address (fail-closed unknown
// while overflowed, without disturbing the saved depth-8 state). Shared by
// previewObserveImage so tests assert the real consume path, not only commits.
uint8_t takePromptOriginFor(uint32_t imageAddress);
void previewSetPendingPromptOrigin(uint32_t imageAddress, uint8_t origin);
// Prompt-origin diagnostics live in this unit so EngineMesh and WorldRenderer
// test targets link without render_trace.cpp (which needs PPC imports).
void countPromptOriginAttempt(bool classified);
void printPromptOriginCounters();
uint64_t promptOriginAttempts();
uint64_t promptOriginClassified();
void previewObserveTriangles(uint8_t* base, uint32_t indices, uint32_t triangles);
#if defined(__APPLE__)
void previewObserveWorld(uint8_t* base,const StoredDraw&,PreviewCaptureScope* = nullptr);
void previewObserveWorld(uint8_t* base,StoredDraw&&,PreviewCaptureScope* = nullptr);
void previewObserveImmediateWorld(uint8_t* base,uint32_t device,uint32_t indices,uint32_t indexCount,PreviewCaptureScope* = nullptr);
#else
void previewObserveWorld(uint8_t* base,const StoredDraw&);
void previewObserveWorld(uint8_t* base,StoredDraw&&);
void previewObserveImmediateWorld(uint8_t* base,uint32_t device,uint32_t indices,uint32_t indexCount);
#endif
void previewObserveClear(uint8_t* base,uint32_t device,uint32_t flags,uint32_t color,float depth,uint32_t stencil,const std::array<int32_t,4>& rectangle);
// Output of original 8225F320 at the triangle draw call site in 8225DE78.
// Counts are indices, not packet words or triangles.
void previewObserveDecodedTriangles(uint8_t* base, uint32_t indices, uint32_t capacity, uint32_t produced);
#if defined(__APPLE__)
enum class PreviewCaptureBoundaryKind : uint32_t { none=0, originalSdk=1, outerPageFlip=2 };
struct PreviewCaptureCloseSnapshot {
    bool requested=false, supported=false, closed=false, finalBodyPublished=false;
    PreviewCaptureBoundaryKind boundaryKind=PreviewCaptureBoundaryKind::none;
    uint64_t finalEpoch=0, finalFrameId=0, finalSwapOccurrence=0;
    uint64_t sourceScopes=0, videoScopes=0, boundaryScopes=0, failureReasons=0;
};
// Main requests closure while continuing to consume/render every real part.
// Closure is acknowledged only after the actual boundary body has returned.
bool requestPreviewCaptureClose() noexcept;
PreviewCaptureCloseSnapshot previewCaptureCloseStatus() noexcept;
class PreviewCaptureBoundary {
    friend struct PreviewCaptureBoundaryAccess;
    PreviewCaptureBoundaryKind kind_;
    bool admitted_=false, captureAllowed_=true, tail_=false;
    uint64_t epoch_=0, frame_=0, generation_=0;
    RenderFrameWitness::Part part_;
    void finish(const RenderFrameWitness::BodyReceipt*,bool published,bool normal) noexcept;
public:
    explicit PreviewCaptureBoundary(PreviewCaptureBoundaryKind,bool collect=true) noexcept;
    ~PreviewCaptureBoundary() noexcept;
    PreviewCaptureBoundary(const PreviewCaptureBoundary&)=delete;
    PreviewCaptureBoundary& operator=(const PreviewCaptureBoundary&)=delete;
    bool captureAllowed() const noexcept { return captureAllowed_; }
    void returned(const RenderFrameWitness::BodyReceipt&,bool published) noexcept;
    void returned() noexcept; // Actual normal outer-pageflip return; no SDK receipt.
};
void previewEndFrame(PreviewCaptureBoundary* boundary=nullptr);
enum class PreviewLifecycleScopeFallback : uint64_t {
    contentChanged = 1, identityChanged = 2, proofChanged = 4,
    epochChanged = 8, generationExhausted = 16, configurationChanged = 32
};
// Read-only diagnostic/test witness for the real queue wait; no mutable escape.
struct PreviewLifecycleQueueDiagnostic {
    uint64_t contentGeneration = 0;
    size_t waitingPublishers = 0;
    bool generationExhausted = false;
};
PreviewLifecycleQueueDiagnostic previewLifecycleQueueDiagnostic();
#else
void previewEndFrame();
// The producer and all streamed parts share one motion setting until the
// logical frame ends. This also guards the original velocity queue emitter.
bool previewMotionBlurEnabled();
#endif
// The live renderer must consume every frame: resolves can feed later frames.
// Disable before stopping the consumer to release a waiting producer.
// Streaming bounds the live handoff without dropping the tail of a large
// frame. Its consumer must request PreviewFramePart and present only last.
#if defined(__APPLE__)
void setPreviewFrameBackpressure(bool enabled,bool streamLargeFrames=false);
#else
// Paced waits at the end of a world frame until its first part has been
// taken. A separate consumer must keep draining parts in publication order.
enum class PreviewFrameQueue { Buffered, Paced };
void setPreviewFrameBackpressure(bool enabled,bool streamLargeFrames=false,
                                 PreviewFrameQueue mode=PreviewFrameQueue::Buffered);
#endif
bool previewWorldActive();
void previewObserveResolve(uint8_t*,uint32_t device,uint32_t flags,uint32_t rectangle,uint32_t destination,
                           uint32_t offset,uint32_t color,float depth,uint32_t stencil,uint32_t face,uint32_t mip);
#if defined(__APPLE__)
void previewObservePresent(uint8_t*,uint32_t frontbuffer,uint32_t device=0);
// Observe the original completed display table at its PM4 emission boundary.
void previewObserveDisplayGamma(uint8_t*,uint32_t ramp,bool piecewise,uint32_t device=0);
// Original histogram callbacks bracket draws and consume prior completed bins.
void previewBeginHistogram(unsigned bin,RenderFrameWitness::SourceSpec source={});
void previewEndHistogram(RenderFrameWitness::SourceSpec source={});
bool previewReadHistogram(unsigned bin,uint64_t& samples);
// Original flare visibility callbacks use u16 IDs independently of exposure
// bins and read the latest completed logical-pixel count without blocking.
void previewBeginFlare(unsigned id,RenderFrameWitness::SourceSpec source={});
void previewEndFlare(RenderFrameWitness::SourceSpec source={});
#else
void previewObservePresent(uint8_t*,uint32_t frontbuffer);
// Observe the original completed display table at its PM4 emission boundary.
void previewObserveDisplayGamma(uint8_t*,uint32_t ramp,bool piecewise);
// Original histogram callbacks bracket draws and consume prior completed bins.
void previewBeginHistogram(unsigned bin);
void previewEndHistogram();
bool previewReadHistogram(unsigned bin,uint64_t& samples);
// Original flare visibility callbacks use u16 IDs independently of exposure
// bins and read the latest completed logical-pixel count without blocking.
void previewBeginFlare(unsigned id);
void previewEndFlare();
#endif
bool previewReadFlare(unsigned id,uint64_t& samples);
// A bounded wait lets the window consume a late frame immediately instead of
// adding another display-period delay. Zero retains nonblocking behavior.
struct PreviewFramePart {
    bool first=true,last=true;
#if defined(__APPLE__)
    FrameLifecycle lifecycle;
    FrameIntegrityPart integrity;
    RenderFrameWitness::Part renderWitness;
};
bool takePreviewFrame(std::vector<SimpleMesh>& frame,unsigned waitMilliseconds=0,PreviewFramePart* part=nullptr);
#else
    std::optional<bool> motionBlur;
    // Populated only on the final part when explicitly configured at startup.
    std::optional<PreviewFrameDiagnostics> diagnostics;
};
// Buffered can queue three batches. In Paced mode two batches with at
// most half of every resource allowance can share a slot.
inline constexpr std::size_t previewReadyPartDepth=3;
inline constexpr std::size_t previewPacedPartDepth=2*previewReadyPartDepth;
// Configure before guest entry. No draw timers or guest input resampling.
void setPreviewFrameTimelineEnabled(bool enabled);
bool takePreviewFrame(std::vector<SimpleMesh>& frame,unsigned waitMilliseconds=0,PreviewFramePart* part=nullptr);
// World draws refer to stored geometry and images without owning them
// (unowned_reference.h). The producer collects the owners in sets that each
// cover this many consecutive frames; a part shares the set of its frame
// (SimpleMesh::retained). A resource that was replaced or evicted while in
// use is therefore released once two further sets have been closed and the
// parts that shared its set are gone.
inline constexpr unsigned previewPinEpochFrames=8;
#endif
void printPreviewCounters();
void recordPreviewRender(size_t meshCount);
}
}
