#include "renderer/engine/simple_mesh.h"
#if defined(__APPLE__)
#include "platform/macos/thread_diagnostics.h"
#endif
#include "renderer/engine/video_provenance.h"
#include "renderer/engine/guest_read_macos.h"
#include "renderer/engine/display_gamma.h"
#include "renderer/engine/prompt_icons.h"
#include "renderer/engine/texture_mip_layout.h"
#include "renderer/engine/texture_pixel_decode.h"
#include "renderer/engine/engine_performance.h"
#include "renderer/engine/stored_geometry.h"
#include "renderer/engine/engine_texture_constants.h"
#include "renderer/engine/engine_vertex_descriptor.h"
#include "renderer/engine/engine_palette.h"
#include "renderer/engine/engine_vertex_program.h"
#include "renderer/engine/world_mesh.h"
#include "renderer/engine/world_draw_capture.h"
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
#include "runtime/native/observer_cpu_diagnostic.h"
#endif
#include "renderer/engine/frame_resource_set.h"
#include "renderer/engine/scene_work.h"
#include "renderer/engine/render_trace.h"
#include "runtime/native/display_mode.h"
#include "runtime/native/runtime.h"
#include "runtime/native/render_witness_api_state.h"
#include "runtime/native/stall_profiler.h"
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace DarkRecomp::Native {
namespace {
thread_local PromptRenderContext promptRenderContext = PromptRenderContext::Menu;
thread_local bool subtitleRenderContext = false;
struct PromptContextFrame {
    uint8_t* base = nullptr;
    uint32_t manager = 0;
    uint64_t generation = 0;
    std::unordered_set<uint32_t> gameplayDraws;
    std::unordered_set<uint32_t> subtitleDraws;
};
constexpr size_t promptManagerLimit = 16, promptDrawLimit = 4096;
std::array<PromptContextFrame, promptManagerLimit> promptContextFrames;
std::mutex promptContextMutex;
uint64_t promptContextGeneration = 0;
PromptContextFrame* findPromptContextFrame(uint8_t* base, uint32_t manager) noexcept {
    for (auto& frame : promptContextFrames)
        if (frame.base == base && frame.manager == manager) return &frame;
    return nullptr;
}
bool TextureUploadTraceEnabled() {
    // Per-new-texture success logs cost unbuffered writes during area loads.
    // Failures stay on their bounded paths; gate success spam behind opt-in.
    static const bool enabled = std::getenv("DARK_TEXTURE_TRACE") != nullptr &&
        std::getenv("DARK_TEXTURE_TRACE")[0] == '1';
    return enabled;
}
constexpr uint32_t context = 0x82A69B00;
uint32_t u32(const uint8_t* bytes) {
    return uint32_t(bytes[0]) << 24 | uint32_t(bytes[1]) << 16 | uint32_t(bytes[2]) << 8 | bytes[3];
}
uint16_t u16(const uint8_t* bytes) { return uint16_t(bytes[0]) << 8 | bytes[1]; }
float f32(const uint8_t* bytes) { return std::bit_cast<float>(u32(bytes)); }
bool readWord(uint8_t* base, uint32_t address, uint32_t& value) {
    uint8_t bytes[4];
    if (!copyRenderMemory(base, address, bytes, 4)) return false;
    value = u32(bytes); return true;
}
std::atomic<bool> active{false},worldActive{false};
std::atomic<uint64_t> observed{}, accepted{}, unsupported{}, frames{}, images{}, rejectedImages{};
std::atomic<uint64_t> renderedFrames{}, renderedMeshes{};
std::atomic<uint64_t> videoImages{}, videoMeshes{};
std::atomic<uint64_t> colorImages{}, colorMeshes{};
std::atomic<uint64_t> decodedBatches{}, decodedIndices{}, decodedAccepted{}, decodedInvalid{};
std::array<std::atomic<uint64_t>, 10> rejectionReasons{};
std::mutex queueMutex;
std::condition_variable frameConsumed,frameAvailable;
bool frameBackpressure=false;
bool streamLargeFrames=false,pendingFirst=true;
PreviewFramePart readyPart;
FrameLifecycleAccumulator pendingLifecycle;
FrameLifecycleAccumulator pendingRenderSemanticLifecycle;
RenderFrameWitness::Accumulator pendingRenderWitness;
uint64_t previousRenderSemanticCompleted=0;
uint64_t renderSemanticIdentityFirst=0,renderSemanticIdentityLast=0;
bool renderSemanticIdentityExhausted=false;
FrameIntegrityAccumulator pendingIntegrity;
uint32_t pendingIntegrityPart = 0;
FrameLifecycleDetail::NonwrappingGeneration pendingContentGeneration;
size_t waitingPublishers = 0;
// Admission and the final publication fence share the existing queue lock.
// A requested close never stops a guest body or releases queue backpressure.
PreviewCaptureCloseSnapshot captureClose;
std::atomic<bool> captureAdmissionClosed{false};
void admitCapture(uint64_t& count) noexcept {
    if(count==UINT64_MAX)captureClose.failureReasons|=1;else ++count;
}
// All calls hold queueMutex. Never let reset/recycle produce an ABA match.
void notePendingContentMutation() noexcept {
    pendingContentGeneration.mutate();
}
void ensureFrameIntegrity() {
    const auto epoch = integrityCollectionEpoch();
    const auto frameId = frames.load(std::memory_order_relaxed) + 1;
    const auto previous = pendingIntegrity.snapshot();
    // Closing collection precedes releasing queue backpressure at shutdown.
    // Preserve cancellation/outstanding evidence for that still-open frame.
    if (!epoch && previous.epoch && !previous.sealed && previous.frameId == frameId) return;
    if (previous.epoch != epoch || previous.frameId != frameId) {
        notePendingContentMutation();
        pendingIntegrity.begin(epoch, frameId);
        pendingIntegrityPart = 0;
    }
    if(RenderFrameWitness::enabled()) {
        const auto proof=pendingIntegrity.snapshot();
        pendingRenderWitness.begin(proof.epoch,proof.frameId);
    }
}
uint64_t previousFrameCompletedLifecycleSequence = 0;
VideoProvenanceRegistry videoProvenance;
void ensureFrameLifecycle() {
    if (frameLifecycleSource().enabled() && !pendingLifecycle.started()) {
        notePendingContentMutation();
        pendingLifecycle.begin(frames.load(std::memory_order_relaxed) + 1, frameLifecycleSource().read(),
                               previousFrameCompletedLifecycleSequence);
    }
}
void ensureRenderSemanticLifecycle() {
    if(RenderFrameWitness::enabled()&&frameLifecycleSource().enabled()&&!pendingRenderSemanticLifecycle.started()) {
        const auto observation=frameLifecycleSource().read();
        pendingRenderSemanticLifecycle.begin(frames.load(std::memory_order_relaxed)+1,
            observation,previousRenderSemanticCompleted);
        renderSemanticIdentityFirst=renderSemanticIdentityLast=observation.identityChangeGeneration;
        renderSemanticIdentityExhausted=observation.identityChangeExhausted;
        if(renderSemanticIdentityExhausted)pendingRenderSemanticLifecycle.noteIdentityChange();
    }
}
// A live frame may contain many lighting passes. Bound the in-flight batch,
// not the logical frame: producer, ready slot and consumer own at most one
// batch each. Constants/commands are bounded by 512 entries; immutable world
// buffers and images have independent byte limits and are charged once.
constexpr size_t livePartCommands=512,worldGeometryByteLimit=64*1024*1024;
constexpr size_t worldImageByteLimit=256*1024*1024;
std::unordered_map<uint32_t, std::shared_ptr<const AlphaImage>> textures;
std::unordered_map<uint32_t, std::shared_ptr<const ColorImage>> alphaColors;
struct CachedColor { std::shared_ptr<const ColorImage> image; uint64_t used = 0; uint32_t resource = 0; };
std::unordered_map<uint32_t, CachedColor> colorTextures;
// Completed authored images can reach the GPU while loading is still showing
// a prior frame. Never extend their CPU lifetime solely for this optional work.
constexpr size_t texturePreloadLimit=4096;
std::deque<std::weak_ptr<const ColorImage>> texturePreloads;
PreviewTexturePreloadCounters texturePreloadCounts;
// The original menu upload working set exceeds64MiB before its model is first
// drawn. Keep that working set resident; dropping an uploaded map cannot cause
// the guest to repeat its already-completed upload.
size_t colorBudget = 256 * 1024 * 1024;
bool colorBudgetReported = false;
size_t colorBytes = 0, pendingColorBytes = 0;
uint64_t colorUse = 0;
// Called with queueMutex held. Ordinary textures can be reconstructed from
// resident guest pixels after eviction; verified GUI prompts also carry the
// selected original button name, which a pixel-only decode cannot recover.
// Retain that owned generation until explicit invalidation or replacement.
bool makeColorCacheRoom(size_t bytes) {
    if (bytes > colorBudget) return false;
    while (colorBytes > colorBudget - bytes) {
        auto oldest = colorTextures.end();
        for (auto it = colorTextures.begin(); it != colorTextures.end(); ++it) {
            if (it->second.image->promptOrigin) continue;
            if (oldest == colorTextures.end() || it->second.used < oldest->second.used) oldest = it;
        }
        // Keep the cache bounded even if retained prompts fill its budget.
        if (oldest == colorTextures.end()) return false;
        colorBytes -= oldest->second.image->bytes();
        colorTextures.erase(oldest);
    }
    return true;
}
struct CachedVideo {
    uint32_t owner = 0, frame = 0, ownerType = 0;
    std::array<uint8_t, 8> timestamp{};
    std::shared_ptr<const VideoFrame> image;
};
std::unordered_map<uint32_t, CachedVideo> videos;
std::vector<SimpleMesh> pending, ready, recycledFrame;
void appendPreviewCommand(SimpleMesh&& command,PreviewCaptureScope& capture) {
    notePendingContentMutation();
    pending.push_back(std::move(command));
    pending.back().renderWitness=capture.commandWitness();
    if(RenderFrameWitness::enabled()) {
        auto& queued=pending.back();using Kind=RenderFrameWitness::Kind;
        const auto kind=queued.world?Kind::draw:queued.worldClear?Kind::clear:queued.worldResolve?Kind::resolve:
            queued.worldPresent?Kind::present:queued.displayGamma?Kind::gamma:queued.worldQuery?Kind::query:Kind::legacyGui;
        uint64_t issues=0;
        if(queued.renderWitness.kind!=kind)issues|=RenderFrameWitness::invalidOrder;
        if(queued.worldPresent&&queued.worldPresent->object!=RenderFrameWitness::terminal().frontbuffer)
            issues|=RenderFrameWitness::badFrontbuffer;
        queued.renderWitness.issues|=issues;pendingRenderWitness.invalidate(issues);
    }
}
std::atomic<uint64_t> frameBufferReuses{};
bool frameReady = false;
size_t pendingVertices = 0, pendingWorldVertices=0;
FrameResourceSet<StoredGeometry> pendingGeometry;
size_t pendingGeometryBytes=0;
FrameResourceSet<ColorImage> pendingWorldImages;
size_t pendingWorldImageBytes=0,pendingGuiDraws=0;
std::atomic<uint64_t> worldQueued{},worldVertexBudgetDrops{},worldCommandBudgetDrops{};
std::atomic<uint64_t> worldImageBudgetDrops{},streamedParts{};
struct QueueFrameCounts {
    size_t worldDraws=0, commandDrops=0, vertexDrops=0, clearDrops=0, resolveDrops=0, guiDrops=0;
    size_t commands=0,parts=0,imageDrops=0;
    std::array<size_t,5> passes{};
};
QueueFrameCounts pendingCounts;
std::atomic<size_t> queueHighWater{0}, oversizedFrames{0};
unsigned queueFrameReports=0;
void publishPreviewPart(std::unique_lock<std::mutex>& lock,bool last,PreviewCaptureBoundary* boundary=nullptr);
bool liveStreaming() {return frameBackpressure && streamLargeFrames;}
bool reservePreviewCommand(std::unique_lock<std::mutex>& lock) {
    ensureFrameLifecycle();
    if(liveStreaming() && pending.size()>=livePartCommands)publishPreviewPart(lock,false);
    return pending.size()<4096;
}
std::array<std::shared_ptr<WorldQueryResult>,8> histogramResults;
thread_local std::shared_ptr<WorldQuery> activeHistogram;
// Original flare instances carry a u16 query ID, including 0xFFFF. Their
// completed visibility counts must not share the eight exposure bins.
constexpr unsigned flareQueryMaximumId=65535;
std::unordered_map<unsigned,std::shared_ptr<WorldQueryResult>> flareResults;
thread_local std::shared_ptr<WorldQuery> activeFlare;
// Task-59 bounded pre-capture failure diagnostics: profile-only (--profile-engine),
// failures-only. Categories mirror previewObserveImmediateWorld bail stages:
// 0 attr, 1 state, 2 stream, 3 geometry, 4 bindings, 5 device, 6 exception.
// Smoke-identified failures cap 32 per category; unidentified (tex0 probe
// failed) failures cap 4 total; first 2 smoke successes log a reference.
// Normal runs never touch these and perform no extra guest reads.
std::atomic<unsigned> immediateFailLogged[7]{};
std::atomic<unsigned> immediateGenericLogged{0};
std::atomic<unsigned> immediateSmokeSuccessLogged{0};
void reportImmediateCapture(unsigned category,uint32_t smokeTex0,uint32_t device,uint32_t indicesAddr,uint32_t count,
    uint32_t beFlags,uint32_t boundId,uint32_t boundVal,uint32_t descriptor,const ImmediateCaptureReason* reason,bool haveAttr) {
    try {
        const bool smoke=smokeTex0==1477 || smokeTex0==1371;
        if(smoke) {
            if(category>=7 || immediateFailLogged[category].fetch_add(1,std::memory_order_relaxed)>=32)return;
        } else if(immediateGenericLogged.fetch_add(1,std::memory_order_relaxed)>=4)return;
        constexpr const char* stages[]{"attr","state","stream","geometry","bindings","device","exception"};
        constexpr const char* substages[]{"ok","count","headerRead","headerBounds","streamBounds","streamCopy",
            "indexCopy","indexOob","vertexDecode","retainIndices","exception"};
        const size_t sub=reason?size_t(reason->stage):0;
        std::fprintf(stderr,
            "[ImmediateCaptureFail] frame=%llu ms=%llu smoke=%u tex0=%u stage=%s device=%08X indices=%08X count=%u "
            "beFlags=%08X boundId=%u boundVal=%u descriptor=%08X sub=%s d0=%u d1=%u d2=%u badV=%u badS=%u badL=%u rawBE=%08X rawN=%u "
            "refKnown=%u ref=%u refPos=%u stride=%u vc=%u\n",
            frames.load(std::memory_order_relaxed),GetTickCount64(),unsigned(smoke),smokeTex0,
            category<7?stages[category]:"?",device,indicesAddr,count,
            haveAttr?beFlags:0u,boundId,boundVal,descriptor,
            sub<11?substages[sub]:"?",
            reason?reason->detail0:0u,reason?reason->detail1:0u,reason?reason->detail2:0u,
            reason?reason->badVertex:0u,reason?reason->badSlot:0u,reason?reason->badLane:0u,
            reason?reason->rawBE:0u,reason?reason->rawSize:0u,
            reason?unsigned(reason->membershipKnown):0u,reason?unsigned(reason->referenced):0u,reason?reason->firstRefPos:0u,
            reason?reason->stride:0u,reason?reason->vertexCount:0u);
        bool anyFormat=false;
        if(reason)for(auto f:reason->formats)if(f){anyFormat=true;break;}
        if(reason && (reason->vertexByteCount || anyFormat)) {
            char fhex[16*2+1]{},vhex[256*2+1]{};
            auto nibble=[](unsigned v){return char(v<10?'0'+v:'a'+v-10);};
            for(unsigned i=0;i<16;++i){fhex[i*2]=nibble(reason->formats[i]>>4);fhex[i*2+1]=nibble(reason->formats[i]&15);}
            const uint32_t bytes=reason->vertexByteCount<256?reason->vertexByteCount:256;
            for(uint32_t i=0;i<bytes;++i){vhex[i*2]=nibble(reason->vertexBytes[i]>>4);vhex[i*2+1]=nibble(reason->vertexBytes[i]&15);}
            std::fprintf(stderr,"[ImmediateCaptureBytes] frame=%llu tex0=%u formats=%s vertex=%s\n",
                frames.load(std::memory_order_relaxed),smokeTex0,fhex,vhex);
        }
    } catch (...) {}
}
size_t textureBytes = 0;
size_t pendingVideoBytes = 0;
// Keep the faulting instructions inside a call covered by the SEH scope.
// Clang may lower an intrinsic memcpy in __try to unprotected inline loads.
#if !defined(__APPLE__)
__declspec(noinline) void copyEngineBytes(void* output,const void* input,size_t size) {
    std::memcpy(output,input,size);
}
__declspec(noinline) bool equalEngineBytes(const void* expected,const void* input,size_t size) {
    return std::memcmp(expected,input,size)==0;
}
#endif
}

PromptRenderContext currentPromptRenderContext() noexcept { return promptRenderContext; }
PromptRenderContext setPromptRenderContext(PromptRenderContext context) noexcept {
    const auto previous = promptRenderContext;
    promptRenderContext = context == PromptRenderContext::Gameplay ? context : PromptRenderContext::Menu;
    return previous;
}
void resetQueuedPromptContexts(uint8_t* base, uint32_t manager) noexcept {
    if (!base || !manager || (manager & 3)) return;
    try {
        std::lock_guard lock(promptContextMutex);
        auto* frame = findPromptContextFrame(base, manager);
        if (!frame) {
            for (auto& candidate : promptContextFrames)
                if (!candidate.base) { frame = &candidate; break; }
        }
        if (!frame) return;
        frame->gameplayDraws.clear();
        frame->subtitleDraws.clear();
        frame->base = base;
        frame->manager = manager;
        frame->generation = promptContextGeneration < UINT64_MAX ? ++promptContextGeneration : 0;
    } catch (...) {}
}
void retireQueuedPromptContexts() noexcept {
    try {
        std::lock_guard lock(promptContextMutex);
        for (auto& frame : promptContextFrames) {
            frame.gameplayDraws.clear();
            frame.subtitleDraws.clear();
            frame.base = nullptr;
            frame.manager = 0;
            frame.generation = 0;
        }
    } catch (...) {}
}
void retireQueuedPromptContexts(uint8_t* base, uint32_t manager) noexcept {
    if (!base || !manager) return;
    try {
        std::lock_guard lock(promptContextMutex);
        if (auto* frame = findPromptContextFrame(base, manager)) {
            frame->gameplayDraws.clear();
            frame->subtitleDraws.clear();
            frame->base = nullptr;
            frame->manager = 0;
            frame->generation = 0;
        }
    } catch (...) {}
}
uint64_t queuedPromptGeneration(uint8_t* base, uint32_t manager) noexcept {
    if (!base || !manager) return 0;
    try {
        std::lock_guard lock(promptContextMutex);
        if (const auto* frame = findPromptContextFrame(base, manager)) return frame->generation;
    } catch (...) {}
    return 0;
}
void forgetQueuedPromptContext(uint8_t* base, uint32_t manager, uint32_t draw) noexcept {
    forgetQueuedPromptContext(base, manager, draw, queuedPromptGeneration(base, manager));
}
void forgetQueuedPromptContext(uint8_t* base, uint32_t manager, uint32_t draw, uint64_t generation) noexcept {
    if (!base || !manager || !draw || !generation) return;
    try {
        std::lock_guard lock(promptContextMutex);
        if (auto* frame = findPromptContextFrame(base, manager); frame && frame->generation == generation) {
            frame->gameplayDraws.erase(draw);
            frame->subtitleDraws.erase(draw);
        }
    } catch (...) {}
}
void recordQueuedPromptContext(uint8_t* base, uint32_t manager, uint32_t draw, PromptRenderContext context) noexcept {
    recordQueuedPromptContext(base, manager, draw, context, queuedPromptGeneration(base, manager));
}
void recordQueuedPromptContext(uint8_t* base, uint32_t manager, uint32_t draw, PromptRenderContext context, uint64_t generation) noexcept {
    if (!base || !manager || !draw || (draw & 3) || !generation) return;
    try {
        std::lock_guard lock(promptContextMutex);
        if (auto* frame = findPromptContextFrame(base, manager); frame && frame->generation == generation) {
            // Clear first, including Menu and failed/overflowed replacements.
            frame->gameplayDraws.erase(draw);
            if (frame->generation && context == PromptRenderContext::Gameplay && frame->gameplayDraws.size() < promptDrawLimit)
                frame->gameplayDraws.insert(draw);
        }
    } catch (...) {}
}
PromptRenderContext queuedPromptContext(uint8_t* base, uint32_t manager, uint32_t draw) noexcept {
    return queuedPromptContext(base, manager, draw, queuedPromptGeneration(base, manager));
}
PromptRenderContext queuedPromptContext(uint8_t* base, uint32_t manager, uint32_t draw, uint64_t generation) noexcept {
    if (!base || !manager || !draw || (draw & 3) || !generation) return PromptRenderContext::Menu;
    try {
        std::lock_guard lock(promptContextMutex);
        if (const auto* frame = findPromptContextFrame(base, manager); frame && frame->generation == generation && frame->gameplayDraws.contains(draw))
            return PromptRenderContext::Gameplay;
    } catch (...) {}
    return PromptRenderContext::Menu;
}

bool currentSubtitleRenderContext() noexcept { return subtitleRenderContext; }
bool setSubtitleRenderContext(bool subtitle) noexcept {
    return std::exchange(subtitleRenderContext, subtitle);
}
void recordQueuedSubtitleContext(uint8_t* base, uint32_t manager, uint32_t draw,
                                 bool subtitle, uint64_t generation) noexcept {
    if (!base || !manager || !draw || (draw & 3) || !generation) return;
    try {
        std::lock_guard lock(promptContextMutex);
        if (auto* frame = findPromptContextFrame(base, manager); frame && frame->generation == generation) {
            frame->subtitleDraws.erase(draw);
            if (subtitle && frame->subtitleDraws.size() < promptDrawLimit)
                frame->subtitleDraws.insert(draw);
        }
    } catch (...) {}
}
bool queuedSubtitleContext(uint8_t* base, uint32_t manager, uint32_t draw, uint64_t generation) noexcept {
    if (!base || !manager || !draw || (draw & 3) || !generation) return false;
    try {
        std::lock_guard lock(promptContextMutex);
        if (const auto* frame = findPromptContextFrame(base, manager);
            frame && frame->generation == generation) return frame->subtitleDraws.contains(draw);
    } catch (...) {}
    return false;
}

PreviewCaptureScope::PreviewCaptureScope(bool enabled, FrameIntegrityReason unresolved,RenderFrameWitness::SourceSpec spec) : reason_(unresolved) {
    if(captureAdmissionClosed.load(std::memory_order_acquire)){captureAllowed_=false;return;}
    if(!enabled||!active)return;
    const bool witness=RenderFrameWitness::enabled();
    if(!witness) {
#if defined(__APPLE__)
        DarkRecomp::MacThreadDiagnostics::observeWorldCaptureProducer();
#endif
        if(!integrityCollectionEpoch())return;
    }
    std::optional<RenderFrameWitness::Detail::ApiState> preserve;
    if(witness)preserve.emplace(); // Includes admission mutex and first observer TLS.
    std::lock_guard lock(queueMutex);
    // Recheck even when collection was disabled after a concurrent cut.
    if(captureClose.closed){captureAllowed_=false;return;}
#if defined(__APPLE__)
    if(witness)DarkRecomp::MacThreadDiagnostics::observeWorldCaptureProducer();
#endif
    if(!integrityCollectionEpoch())return;
    if(witness){admitCapture(captureClose.sourceScopes);admission_=true;}
    const auto renderSource=witness?RenderFrameWitness::source(
        spec.context?spec.context:currentContext,spec.base,spec.device,spec.kind):RenderFrameWitness::Source{};
    ensureFrameIntegrity();
    notePendingContentMutation();
    if(witness) {
        ensureRenderSemanticLifecycle();const auto proof=pendingIntegrity.snapshot();
        pendingRenderWitness.start(renderIntent_,renderSource,proof.epoch,proof.frameId);
    }
    ticket_ = pendingIntegrity.start();
}
PreviewCaptureScope::~PreviewCaptureScope() noexcept { finish(); }
void PreviewCaptureScope::accepted(bool equivalentFallback) noexcept {
    if (terminalUnsafe_) return;
    if (acceptedOutputs_++) { unknown(FrameIntegrityReason::invalidState); return; }
    outcome_ = equivalentFallback ? FrameIntegrityOutcome::fallback : FrameIntegrityOutcome::accepted;
    reason_ = FrameIntegrityReason::none;
}
void PreviewCaptureScope::empty() noexcept {
    if (terminalUnsafe_) return;
    if (acceptedOutputs_) { unknown(FrameIntegrityReason::invalidState); return; }
    outcome_ = FrameIntegrityOutcome::safeEmpty; reason_ = FrameIntegrityReason::none;
}
void PreviewCaptureScope::rejected(FrameIntegrityReason reason) noexcept {
    if (terminalUnsafe_) return;
    terminalUnsafe_ = true;
    outcome_ = FrameIntegrityOutcome::rejected; reason_ = reason;
}
void PreviewCaptureScope::unknown(FrameIntegrityReason reason) noexcept {
    if (terminalUnsafe_) return;
    terminalUnsafe_ = true;
    outcome_ = FrameIntegrityOutcome::unknown; reason_ = reason;
}
void PreviewCaptureScope::finish() noexcept {
    if (!ticket_&&!renderIntent_.active&&!admission_) return;
    try {
        std::optional<RenderFrameWitness::Detail::ApiState> preserve;
        if(admission_)preserve.emplace();
        std::lock_guard lock(queueMutex);
        ensureFrameIntegrity();
        notePendingContentMutation();
        if(ticket_)pendingIntegrity.finish(ticket_, outcome_, reason_);
        if(renderIntent_.active)pendingRenderWitness.finish(renderIntent_,outcome_);
        if(admission_){--captureClose.sourceScopes;admission_=false;}
    } catch (...) { std::terminate(); }
}
RenderFrameWitness::Command PreviewCaptureScope::commandWitness() noexcept {
    if(!RenderFrameWitness::enabled())return {};
    const auto& s=renderIntent_.source;
    return pendingRenderWitness.command(renderIntent_,RenderFrameWitness::source(currentContext,
        reinterpret_cast<const uint8_t*>(s.owner.base),s.owner.device,s.kind));
}

PreviewVideoCaptureScope::PreviewVideoCaptureScope(uint8_t* base) {
    if(!RenderFrameWitness::enabled())return;
    RenderFrameWitness::Detail::ApiState preserve;
    std::lock_guard lock(queueMutex);
    if(captureClose.closed){allowed_=false;return;}
    admitCapture(captureClose.videoScopes);admitted_=true;
    if(!frameLifecycleSource().enabled())return;
    const auto source=RenderFrameWitness::source(currentContext,base,0,RenderFrameWitness::Kind::video);
    ensureFrameIntegrity();notePendingContentMutation();
    ensureRenderSemanticLifecycle();const auto proof=pendingIntegrity.snapshot();
    pendingRenderWitness.start(intent_,source,proof.epoch,proof.frameId,true);
}
PreviewVideoCaptureScope::~PreviewVideoCaptureScope() noexcept {
    if(!allowed_||(!frameLifecycleSource().enabled()&&!intent_.active&&!admitted_))return;
    std::optional<RenderFrameWitness::Detail::ApiState> preserve;
    if(admitted_)preserve.emplace();
    std::lock_guard lock(queueMutex);
    notePendingContentMutation();
    if(frameLifecycleSource().enabled()){ensureFrameLifecycle();pendingLifecycle.noteVideo(known_);}
    if(intent_.active) {
        pendingRenderWitness.finish(intent_,FrameIntegrityOutcome::safeEmpty);
        ensureRenderSemanticLifecycle();pendingRenderSemanticLifecycle.noteVideo(known_);
    }
    if(admitted_)--captureClose.videoScopes;
}

bool requestPreviewCaptureClose() noexcept {
    if(!RenderFrameWitness::enabled()||!integrityCollectionEpoch()||!active)return false;
    RenderFrameWitness::Detail::ApiState preserve;
    std::lock_guard lock(queueMutex);
    if(!captureClose.requested)notePendingContentMutation();
    captureClose.supported=true;captureClose.requested=true;
    return true;
}
PreviewCaptureCloseSnapshot previewCaptureCloseStatus() noexcept {
    if(!RenderFrameWitness::enabled())return {};
    RenderFrameWitness::Detail::ApiState preserve;
    std::lock_guard lock(queueMutex);return captureClose;
}
PreviewCaptureBoundary::PreviewCaptureBoundary(PreviewCaptureBoundaryKind kind,bool collect) noexcept : kind_(kind) {
    if(captureAdmissionClosed.load(std::memory_order_acquire)){captureAllowed_=false;return;}
    if(!RenderFrameWitness::enabled()||!active||!collect)return;
    RenderFrameWitness::Detail::ApiState preserve;
    std::lock_guard lock(queueMutex);
    if(captureClose.closed){captureAllowed_=false;return;}
    if(!integrityCollectionEpoch())return;
    admitCapture(captureClose.boundaryScopes);admitted_=true;
}
PreviewCaptureBoundary::~PreviewCaptureBoundary() noexcept {
    if(admitted_)finish(nullptr,false,false);
}
void PreviewCaptureBoundary::returned(const RenderFrameWitness::BodyReceipt& body,bool published) noexcept {
    finish(&body,published,true);
}
void PreviewCaptureBoundary::returned() noexcept {finish(nullptr,false,true);}
void PreviewCaptureBoundary::finish(const RenderFrameWitness::BodyReceipt* body,bool published,bool normal) noexcept {
    if(!admitted_)return;
    RenderFrameWitness::Detail::ApiState preserve;
    std::lock_guard lock(queueMutex);
    admitted_=false;--captureClose.boundaryScopes;
    // A published body is immutable BEFORE this lock can close admission.
    // Deferral is not failure: a newer intent/body needs its own real boundary.
    const bool sdk=kind_==PreviewCaptureBoundaryKind::originalSdk;
    const bool bodyMatches=!sdk||(body&&published&&body->tailPublished&&body->normalReturn&&body->returnKnown&&
        body->terminal.sourceEpoch==epoch_&&body->terminal.sourceFrameId==frame_&&
        body->terminal.intervalOccurrence==part_.intervalOccurrence&&
        body->terminal.swapOccurrence==part_.terminalSwapOccurrence&&
        RenderFrameWitness::sameOwner(body->terminal.owner,part_.owner));
    if(sdk&&normal&&tail_&&!published)captureClose.failureReasons|=2;
    if(!captureClose.requested||captureClose.closed||!normal||!tail_||!bodyMatches||
       captureClose.failureReasons||captureClose.sourceScopes||captureClose.videoScopes||captureClose.boundaryScopes||
       !epoch_||epoch_!=integrityCollectionEpoch()||frame_!=frames.load(std::memory_order_relaxed)||
       pendingContentGeneration.exhausted||generation_!=pendingContentGeneration.value||
       !pending.empty()||!pendingFirst||pendingIntegrity.snapshot().counts.outstanding)return;
    captureClose.closed=true;captureClose.boundaryKind=kind_;
    captureClose.finalEpoch=epoch_;captureClose.finalFrameId=frame_;
    captureClose.finalSwapOccurrence=part_.terminalSwapOccurrence;captureClose.finalBodyPublished=sdk&&published;
    captureAdmissionClosed.store(true,std::memory_order_release);
}
struct PreviewCaptureBoundaryAccess {
    static void bind(PreviewCaptureBoundary* boundary) noexcept {
        if(!boundary||!boundary->admitted_)return;
        boundary->tail_=true;boundary->epoch_=readyPart.integrity.proof.epoch;
        boundary->frame_=readyPart.integrity.proof.frameId;
        boundary->generation_=pendingContentGeneration.value;boundary->part_=readyPart.renderWitness;
    }
};

bool copyRenderMemory(uint8_t* base, uint64_t address, void* output, size_t size) {
    if (!base || !output || !address || address >= 0x100000000ull || size > 0x100000000ull-address) return false;
    // The AOT engine shares this process. Avoid a kernel transition for each
    // small draw-state read while still rejecting inaccessible/decommitted
    // ranges, including a decommit that races the copy. Callers publish only
    // complete snapshots and keep their existing source-stability checks.
#if defined(__APPLE__)
    const bool success=readGuestMac(base,address,output,size);
    if(!success)renderMemoryFaults.fetch_add(1,std::memory_order_relaxed);
    return success;
#else
    __try {
        copyEngineBytes(output,base+address,size);
        return true;
    } __except (GetExceptionCode()==EXCEPTION_ACCESS_VIOLATION || GetExceptionCode()==EXCEPTION_IN_PAGE_ERROR
                ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        if(renderMemoryFaults.fetch_add(1,std::memory_order_relaxed)<4)
            std::fprintf(stderr,"[RenderMemoryFault] source=%08llX bytes=%zu\n",address,size);
        return false;
    }
#endif
}
bool equalRenderMemory(uint8_t* base,uint64_t address,const void* expected,size_t size) {
    if(!base || !expected || !address || address>=0x100000000ull || size>0x100000000ull-address)return false;
#if defined(__APPLE__)
    return equalGuestMac(base,address,expected,size);
#else
    __try {
        return equalEngineBytes(expected,base+address,size);
    } __except(GetExceptionCode()==EXCEPTION_ACCESS_VIOLATION || GetExceptionCode()==EXCEPTION_IN_PAGE_ERROR
               ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        renderMemoryFaults.fetch_add(1,std::memory_order_relaxed);return false;
    }
#endif
}
void setPreviewTextureBudget(size_t bytes) {
    std::lock_guard lock(queueMutex);
    const auto next=std::clamp(bytes,size_t(256*1024*1024),size_t(2ull*1024*1024*1024));
    if(colorBudgetReported && next==colorBudget)return;
    const bool shrink=next<colorBudget;
    colorBudget=next;
    colorBudgetReported=true;
    // Ordinary entries can be reconstructed; prompt generations must retain
    // their original button names even if they alone exceed a reduced budget.
    if(shrink)makeColorCacheRoom(0);
    std::fprintf(stderr,"[Performance] Native decoded texture cache budgetMiB=%zu\n",colorBudget/(1024*1024));
}

uint32_t worldTextureTiledOffset(uint32_t x,uint32_t y,uint32_t width,uint32_t bytesPerBlock) {
    // Native inverse of the original CPU texture upload's 32x32 block layout.
    // The original AOT tile routine828AFB00 is the independent test oracle.
    const uint32_t log=std::countr_zero(bytesPerBlock),aligned=(width+31)&~31u;
    const uint32_t macro=((x>>5)+(y>>5)*(aligned>>5))<<(log+7);
    const uint32_t micro=((x&7)+((y&6)<<2))<<log;
    const uint32_t offset=macro+((micro&~15u)<<1)+(micro&15)+((y&8)<<(log+3))+((y&1)<<4);
    return ((offset&~511u)<<3)+((offset&448)<<2)+(offset&63)+((y&16)<<7)+((((y&8)>>2)+(x>>3)&3)<<6);
}

const char* decodeSimpleMesh(uint8_t* base, uint32_t descriptor, uint32_t indexAddress,
                             uint32_t triangles, SimpleMesh& result, bool allowWhiteColor) {
    if (!triangles || triangles >= 65535) return "empty or batched triangle request";
    uint8_t header[68];
    if (!copyRenderMemory(base, descriptor, header, sizeof(header))) return "unreadable vertex descriptor";
    const uint32_t count = u16(header);
    if (!count || count > 16384 || triangles > 16384) return "preview geometry budget exceeded";
    if (u16(header + 2) || u32(header + 48) || u32(header + 56) || u32(header + 60) || u32(header + 64))
        return "additional vertex streams are unsupported";
    for (unsigned stage = 1; stage < 8; ++stage)
        if (u32(header + 8 + stage * 4) || header[40 + stage]) return "multiple UV streams are unsupported";
    const bool colored = u32(header + 52) != 0;
    if (!u32(header + 4) || !u32(header + 8) || header[40] != 2 || (!colored && !allowWhiteColor))
        return "preview requires float3 position, float2 UV0 and vertex color";
    std::vector<uint8_t> positions(count * 12), uv(count * 8), colors(count * 4), indices(triangles * 6);
    if (!copyRenderMemory(base, u32(header + 4), positions.data(), positions.size()) ||
        !copyRenderMemory(base, u32(header + 8), uv.data(), uv.size()) ||
        (colored && !copyRenderMemory(base, u32(header + 52), colors.data(), colors.size())) ||
        !copyRenderMemory(base, indexAddress, indices.data(), indices.size())) return "unreadable geometry stream";
    SimpleMesh decoded;
    decoded.promptContext = currentPromptRenderContext();
    decoded.vertices.resize(count);
    decoded.indices.resize(triangles * 3);
    for (size_t i = 0; i < decoded.indices.size(); ++i) {
        decoded.indices[i] = u16(indices.data() + i * 2);
        if (decoded.indices[i] >= count) return "triangle index outside vertex stream";
    }
    for (uint32_t i = 0; i < count; ++i) {
        auto& vertex = decoded.vertices[i];
        for (unsigned j = 0; j < 3; ++j) {
            vertex.position[j] = f32(positions.data() + i * 12 + j * 4);
            if (!std::isfinite(vertex.position[j])) return "nonfinite vertex position";
        }
        for (unsigned j = 0; j < 2; ++j) {
            vertex.uv[j] = f32(uv.data() + i * 8 + j * 4);
            if (!std::isfinite(vertex.uv[j])) return "nonfinite UV";
        }
        // Guest D3DCOLOR bytes are A,R,G,B. Vertex colors use UNORM, unlike
        // the engine's separate clear-color conversion, which uses 1/256.
        if (!colored) {
            std::fill(std::begin(vertex.color), std::end(vertex.color), 1.0f);
            continue;
        }
        vertex.color[0] = colors[i * 4 + 1] / 255.0f;
        vertex.color[1] = colors[i * 4 + 2] / 255.0f;
        vertex.color[2] = colors[i * 4 + 3] / 255.0f;
        vertex.color[3] = colors[i * 4] / 255.0f;
    }
    result = std::move(decoded);
    return nullptr;
}

static const char* decodePlane(uint8_t* base, uint32_t image, uint32_t expectedFormat,
                               uint32_t bytesPerPixel, AlphaImage& result) {
    uint8_t header[48];
    if (!copyRenderMemory(base, image, header, sizeof(header))) return "unreadable CImage";
    const uint32_t width = u32(header + 16), height = u32(header + 20), pitch = u32(header + 24);
    const uint32_t flags = u32(header + 40), format = u32(header + 32);
    if (u32(header) != 0x82097610 || format != expectedFormat || u32(header + 28) != bytesPerPixel ||
        !(flags & 0x800) || (flags & 0x1200)) return "image is not the required linear CPU plane";
    if (!width || !height || width > 2048 || height > 2048 || pitch < uint64_t(width) * bytesPerPixel || pitch > 8192 ||
        uint64_t(pitch) * height > u32(header + 12)) return "invalid image extent or pitch";
    // Same alignment rules as original CImage lock 82788B60.
    const uint64_t allocationAddress = u32(header + 8);
    uint64_t address = allocationAddress;
    if (flags & 0x200000) address = (address + 31) & ~31ull;
    else if (flags & 0x100000) address = (address + 15) & ~15ull;
    const uint64_t size = uint64_t(pitch) * height;
    if (address - allocationAddress + size > u32(header + 12)) return "aligned image exceeds its storage";
    if (!address || address + size > 0x100000000ull) return "image pointer overflow";
    std::vector<uint8_t> source(size);
    if (!copyRenderMemory(base, uint32_t(address), source.data(), source.size())) return "unreadable image pixels";
    AlphaImage decoded;
    decoded.width = width; decoded.height = height;
    const uint32_t rowBytes = width * bytesPerPixel;
    decoded.pixels.resize(size_t(rowBytes) * height);
    for (uint32_t y = 0; y < height; ++y)
        std::memcpy(decoded.pixels.data() + y * rowBytes, source.data() + y * pitch, rowBytes);
    result = std::move(decoded);
    return nullptr;
}

const char* decodeAlphaImage(uint8_t* base, uint32_t image, AlphaImage& result) {
    return decodePlane(base, image, 0x40000, 1, result);
}

static const char* decodeColorBlocks(const std::vector<uint8_t>& blocks,uint32_t width,uint32_t height,uint32_t codec,ColorImage& result,bool retainOriginal=true);
const char* decodeColorImage(uint8_t* base, uint32_t image, ColorImage& result) {
    uint8_t header[48], stream[16];
    if (!copyRenderMemory(base, image, header, sizeof(header))) return "unreadable color CImage";
    const uint32_t width = u32(header + 16), height = u32(header + 20), flags = u32(header + 40);
    // Original 82257450 selects the 16-byte block header with 0x4000.
    // Compressed images do NOT require the linear-image 0x800 flag.
    // Other streams and linear color layouts require separate reconstruction.
    if (u32(header) != 0x82097610 || u32(header + 28) != 4 || u32(header + 32) != 0x800 ||
        (flags & 0x15200) != 0x5000) return "unsupported color image layout";
    const uint32_t allocation = u32(header + 8), storage = u32(header + 12);
    if (storage < 16 || !copyRenderMemory(base, allocation, stream, sizeof(stream))) return "unreadable block header";
    auto le32 = [](const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 |
                                           uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; };
    const uint32_t codec = le32(stream), length = le32(stream + 4), offset = le32(stream + 12);
    if (!validAuthoredColorExtent(width, height, codec == 0)) return "invalid color image dimensions";
    // Only observed non-premultiplied codecs are accepted. Original switch
    // maps 0 to DXT1 (8-byte blocks), 1/2 to DXT3, and 3/4 to DXT5.
    if (codec != 0 && codec != 4) return "unsupported block codec";
    const uint32_t blockSize = codec == 0 ? 8 : 16;
    const uint32_t blocksX = (width + 3) / 4, blocksY = (height + 3) / 4;
    const uint64_t expected = uint64_t(blocksX) * blocksY * blockSize;
    if (offset != 16 || le32(stream + 8) || length != expected || uint64_t(offset) + length > storage ||
        uint64_t(allocation) + offset + length > 0x100000000ull) return "invalid compressed image extent";
    std::vector<uint8_t> blocks(length);
    if (!copyRenderMemory(base, allocation + offset, blocks.data(), blocks.size())) return "unreadable compressed pixels";
    return decodeColorBlocks(blocks,width,height,codec,result);
}
static const char* decodeColorBlocks(const std::vector<uint8_t>& blocks,uint32_t width,uint32_t height,uint32_t codec,ColorImage& result,bool retainOriginal) {
    const uint32_t blockSize=codec==0?8:16,blocksX=(width+3)/4,blocksY=(height+3)/4;
    if((codec!=0 && codec!=4) || blocks.size()!=uint64_t(blocksX)*blocksY*blockSize)return "invalid block image size";
    auto le32=[](const uint8_t* p){return uint32_t(p[0])|uint32_t(p[1])<<8|uint32_t(p[2])<<16|uint32_t(p[3])<<24;};
    ColorImage decoded;
    decoded.width = width; decoded.height = height; decoded.sourceCodec = codec;
    decoded.pixels.resize(size_t(width) * height * 4);
    // BC1/BC3 bit layout and interpolation follow the Direct3D block-compression contract:
    // https://learn.microsoft.com/windows/win32/direct3d10/d3d10-graphics-programming-guide-resources-block-compression
    // Decode before the original uploader's temporary byte swap. Cropping only
    // unused edge texels preserves the original non-multiple-of-four dimensions.
    if(!parallelSceneRange(size_t(blocksX)*blocksY,1024,[&](size_t first,size_t end) {
    for(size_t blockIndex=first;blockIndex<end;++blockIndex) {
        const auto by=uint32_t(blockIndex/blocksX),bx=uint32_t(blockIndex%blocksX);
        const uint8_t* block = blocks.data() + (size_t(by) * blocksX + bx) * blockSize;
        const uint8_t* color = block + (codec == 4 ? 8 : 0);
        const uint16_t c0 = uint16_t(color[0]) | uint16_t(color[1]) << 8;
        const uint16_t c1 = uint16_t(color[2]) | uint16_t(color[3]) << 8;
        uint8_t palette[4][4]{};
        for (unsigned i = 0; i < 2; ++i) {
            const uint16_t c = i ? c1 : c0;
            const unsigned r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
            palette[i][0] = uint8_t((r << 3) | (r >> 2));
            palette[i][1] = uint8_t((g << 2) | (g >> 4));
            palette[i][2] = uint8_t((b << 3) | (b >> 2));
            palette[i][3] = 255;
        }
        if (codec == 4 || c0 > c1) {
            for (unsigned channel = 0; channel < 3; ++channel) {
                palette[2][channel] = uint8_t((2 * palette[0][channel] + palette[1][channel]) / 3);
                palette[3][channel] = uint8_t((palette[0][channel] + 2 * palette[1][channel]) / 3);
            }
            palette[2][3] = palette[3][3] = 255;
        } else {
            for (unsigned channel = 0; channel < 3; ++channel)
                palette[2][channel] = uint8_t((palette[0][channel] + palette[1][channel]) / 2);
            palette[2][3] = 255; // BC1 index 3 stays transparent black.
        }
        uint8_t alpha[8]{};
        uint64_t alphaIndices = 0;
        if (codec == 4) {
            alpha[0] = block[0]; alpha[1] = block[1];
            if (alpha[0] > alpha[1]) {
                for (unsigned i = 1; i <= 6; ++i) alpha[i + 1] = uint8_t(((7 - i) * alpha[0] + i * alpha[1]) / 7);
            } else {
                for (unsigned i = 1; i <= 4; ++i) alpha[i + 1] = uint8_t(((5 - i) * alpha[0] + i * alpha[1]) / 5);
                alpha[6] = 0; alpha[7] = 255;
            }
            for (unsigned i = 0; i < 6; ++i) alphaIndices |= uint64_t(block[i + 2]) << (i * 8);
        }
        const uint32_t colorIndices = le32(color + 4);
        for (unsigned y = 0; y < 4 && by * 4 + y < height; ++y)
            for (unsigned x = 0; x < 4 && bx * 4 + x < width; ++x) {
                const unsigned index = y * 4 + x;
                uint8_t* out = decoded.pixels.data() + (size_t(by * 4 + y) * width + bx * 4 + x) * 4;
                std::memcpy(out, palette[(colorIndices >> (index * 2)) & 3], 4);
                if (codec == 4) out[3] = alpha[(alphaIndices >> (index * 3)) & 7];
            }
    }
    return true;
    }))return "block image decode failed";
#if defined(__APPLE__)
    if(retainOriginal)try {
        OriginalBCTextureBuilder original;
        original.texture.format=codec==0?OriginalBCFormat::bc1:OriginalBCFormat::bc3;
        original.texture.width=width;original.texture.height=height;original.texture.levels.resize(1);
        if(original.append(0,blocks))decoded.originalBC.value=original.finish();
    } catch(...) { /* Optional original blocks never change RGBA acceptance. */ }
#else
    (void)retainOriginal;
#endif
    result = std::move(decoded);
    return nullptr;
}

const char* decodeWorldTextureImage(uint8_t* base,uint32_t object,ColorImage& result,unsigned firstMip) {
    uint8_t header[64]{};
    if(!copyRenderMemory(base,object,header,sizeof(header)))return "unreadable texture resource";
    uint32_t fetch[6]{};for(unsigned i=0;i<6;++i)fetch[i]=u32(header+28+i*4);
    const uint32_t baseWidth=(fetch[2]&8191)+1,baseHeight=((fetch[2]>>13)&8191)+1;
    const uint32_t format=fetch[1]&63,endian=(fetch[1]>>6)&3,swizzle=fetch[3];
    if(!validAuthoredColorExtent(baseWidth,baseHeight,format==18 && ((fetch[5]>>9)&3)==1))
        return "unsupported streamed texture dimensions";
    const bool compressed=format==18 || format==20 || format==49,tiled=(fetch[0]&0x80000000u)!=0;
    const unsigned lastMip=(std::min)((fetch[4]>>6)&15,unsigned(std::bit_width((std::max)(baseWidth,baseHeight)))-1u);
    if(firstMip>lastMip)return "resident mip range exceeds resource";
    ColorImage image;image.width=baseWidth;image.height=baseHeight;image.authoredMips=true;
    image.firstMip=firstMip;image.mips.resize(lastMip);
    std::optional<OriginalBCTextureBuilder> original;
#if defined(__APPLE__)
    if((format==18||format==20)&&originalBCIdentitySelectors(swizzle))try {
        original.emplace();original->texture.format=format==18?OriginalBCFormat::bc1:OriginalBCFormat::bc3;
        original->texture.width=baseWidth;original->texture.height=baseHeight;
        original->texture.faces=((fetch[5]>>9)&3)==3?6:1;
        original->texture.firstMip=firstMip;original->texture.levels.resize(lastMip+1);
    } catch(...) {original.reset();}
#endif
    for(unsigned mip=firstMip;mip<=lastMip;++mip) {
        TextureMipLayout layout;
        if(const auto error=getTextureMipLayout(fetch,0,mip,layout))return error;
        const unsigned width=layout.width,height=layout.height,faces=layout.faces;
        const unsigned bw=layout.blocksWide,bh=layout.blocksHigh,bytes=layout.bytesPerBlock;
        const uint64_t sourceBytes=uint64_t(layout.faceStrideBytes)*faces;
        if(sourceBytes>32*1024*1024)return "streamed texture extent overflow";
        std::vector<uint8_t> linear(size_t(bw)*bh*bytes);
        std::vector<uint8_t> combined;combined.reserve(size_t(width)*height*4*faces);
        for(unsigned face=0;face<faces;++face) {
            // Fast path: copy the whole face once (single SEH guard) and swizzle
            // from that snapshot without further kernel transitions. Padding gaps
            // can be uncommitted in sparse suballocations; on failure fall back
            // to per-block reads that touch only addressed blocks.
            const uint64_t faceBase=uint64_t(layout.allocationAddress)+layout.surfaceOffsetBytes+
                uint64_t(face)*layout.faceStrideBytes;
            std::vector<uint8_t> faceSnapshot;
            bool haveSnapshot=false;
            if(layout.faceStrideBytes && layout.faceStrideBytes<=8*1024*1024 &&
               faceBase+layout.faceStrideBytes<=0x100000000ull) {
                faceSnapshot.resize(layout.faceStrideBytes);
                if(copyRenderMemory(base,uint32_t(faceBase),faceSnapshot.data(),faceSnapshot.size()))
                    haveSnapshot=true;
                else
                    faceSnapshot.clear();
            }
            auto readSpan=[&](uint32_t alignedOffset,unsigned span,uint8_t* output)->bool {
                if(uint64_t(alignedOffset)+span>layout.faceStrideBytes) return false;
                if(haveSnapshot) {
                    std::memcpy(output,faceSnapshot.data()+alignedOffset,span);
                    return true;
                }
                return copyRenderMemory(base,uint32_t(faceBase+alignedOffset),output,span);
            };
            for(unsigned y=0;y<bh;++y)for(unsigned x=0;x<bw;++x) {
                const unsigned sx=x+layout.originBlockX,sy=y+layout.originBlockY;
                const uint32_t offset=tiled?worldTextureTiledOffset(sx,sy,layout.pitchBlocks,bytes):
                    sy*layout.rowPitchBytes+sx*bytes;
                if(uint64_t(offset)+bytes>layout.faceStrideBytes)return "texture block escaped face allocation";
                // Read only addressed blocks. Original suballocation can leave
                // gaps in padded faces; accessibility of a neighboring page is
                // not evidence that its padding belongs to this texture.
                const unsigned swap=endian==1?1:endian==2?3:endian==3?2:0;
                const unsigned span=(std::max)(bytes,1u<<std::bit_width(swap));
                const unsigned alignedOffset=offset&~(span-1);
                uint8_t input[16]{};
                if(!readSpan(alignedOffset,span,input))
                    return "unreadable streamed texture pixels";
                for(unsigned lane=0;lane<bytes;++lane) {
                    const unsigned swapped=(offset+lane)^swap;
                    if(swapped>=layout.faceStrideBytes)return "endian-swapped byte escaped texture extent";
                    linear[(size_t(y)*bw+x)*bytes+lane]=input[swapped-alignedOffset];
                }
            }
            if(original&&!original->append(mip,linear))original.reset();
            ColorImage decoded;
            if(format==2) {
                decoded.width=width;decoded.height=height;decoded.sourceCodec=2;decoded.pixels.resize(size_t(width)*height*4);
                for(size_t i=0;i<linear.size();++i) {decoded.pixels[i*4]=linear[i];decoded.pixels[i*4+3]=255;}
            } else if(format==3) {
                decoded.width=width;decoded.height=height;decoded.sourceCodec=3;decoded.pixels.resize(size_t(width)*height*4);
                for(size_t i=0;i<linear.size()/2;++i) {
                    const auto rgba=decodeTexture1555(linear.data()+i*2);
                    std::copy(rgba.begin(),rgba.end(),decoded.pixels.begin()+i*4);
                }
            } else if(format==10) {
                decoded.width=width;decoded.height=height;decoded.sourceCodec=10;decoded.pixels.resize(size_t(width)*height*4);
                for(size_t i=0;i<linear.size()/2;++i) {
                    decoded.pixels[i*4]=linear[i*2];decoded.pixels[i*4+1]=linear[i*2+1];
                    decoded.pixels[i*4+3]=255;
                }
            } else if(format==49) {
                decoded.width=width;decoded.height=height;decoded.sourceCodec=49;decoded.pixels.resize(size_t(width)*height*4);
                auto channel=[](const uint8_t* p,std::array<uint8_t,16>& out) {
                    uint8_t table[8]{p[0],p[1]};
                    if(p[0]>p[1])for(unsigned k=1;k<=6;++k)table[k+1]=uint8_t(((7-k)*p[0]+k*p[1])/7);
                    else {for(unsigned k=1;k<=4;++k)table[k+1]=uint8_t(((5-k)*p[0]+k*p[1])/5);table[6]=0;table[7]=255;}
                    uint64_t indices=0;for(unsigned k=0;k<6;++k)indices|=uint64_t(p[k+2])<<(8*k);
                    for(unsigned k=0;k<16;++k)out[k]=table[(indices>>(3*k))&7];
                };
                for(unsigned by=0;by<bh;++by)for(unsigned bx=0;bx<bw;++bx) {
                    const auto* p=linear.data()+(size_t(by)*bw+bx)*16;std::array<uint8_t,16> red{},green{};
                    channel(p,red);channel(p+8,green);
                    for(unsigned y=0;y<4;++y)for(unsigned x=0;x<4;++x)if(bx*4+x<width && by*4+y<height) {
                        auto* pixel=decoded.pixels.data()+(size_t(by*4+y)*width+bx*4+x)*4;
                        pixel[0]=red[y*4+x];pixel[1]=green[y*4+x];pixel[2]=0;pixel[3]=255;
                    }
                }
            } else if(compressed) {
                if(const auto error=decodeColorBlocks(linear,width,height,format==18?0:4,decoded,false))return error;
            } else {decoded.width=width;decoded.height=height;decoded.sourceCodec=format;decoded.pixels=linear;}
            // The original resource's component selectors include constants0/1.
            for(size_t i=0;i<decoded.pixels.size();i+=4) {
                const std::array<uint8_t,6> channels{decoded.pixels[i],decoded.pixels[i+1],decoded.pixels[i+2],decoded.pixels[i+3],0,255};
                for(unsigned c=0;c<4;++c) {
                    const auto select=(swizzle>>(1+c*3))&7;
                    if(select>=channels.size())return "unsupported texture component selector";
                    decoded.pixels[i+c]=channels[select];
                }
            }
            image.sourceCodec=decoded.sourceCodec;
            combined.insert(combined.end(),decoded.pixels.begin(),decoded.pixels.end());
        }
        image.faces=faces;
        if(!mip)image.pixels=std::move(combined);else image.mips[mip-1]=std::move(combined);
    }
    if(original)image.originalBC.value=original->finish();
    result=std::move(image);return nullptr;
}

const char* decodeVideoFrame(uint8_t* base, uint32_t frame, VideoFrame& result) {
    if (!frame || uint64_t(frame) + 108 > 0x100000000ull) return "video frame pointer overflow";
    uint8_t time[8];
    if (!copyRenderMemory(base, frame, time, sizeof(time))) return "unreadable video timestamp";
    const double timestamp = std::bit_cast<double>((uint64_t(u32(time)) << 32) | u32(time + 4));
    if (!std::isfinite(timestamp) || timestamp < 0) return "invalid video timestamp";
    AlphaImage y, uv;
    if (const char* error = decodePlane(base, frame + 12, 0x2000, 1, y)) return error;
    if (const char* error = decodePlane(base, frame + 60, 0x20000, 2, uv)) return error;
    if (uv.width * 2 != y.width || uv.height * 2 != y.height) return "video chroma plane size mismatch";
    VideoFrame decoded{y.width, y.height, std::move(y.pixels), std::move(uv.pixels)};
    decoded.timestampSeconds = timestamp;
    result = std::move(decoded);
    return nullptr;
}

void previewObserveVideo(uint8_t* base, uint32_t container, uint32_t localId) {
    if (!active || localId % 3 != 2) return;
    // Every attempted original video selection contributes evidence, including
    // decode failures/cache hits. Invalid owner state is explicitly unknown.
    PreviewVideoCaptureScope evidence{base};
    if(!evidence.captureAllowed())return;
    uint8_t header[64], array[28], video[136];
    if (!copyRenderMemory(base, container, header, sizeof(header))) return;
    // Retail WMV and Theora containers select the same owned Y/VU frame
    // layout. Keep their concrete owner types paired: a shared offset alone
    // is insufficient to identify an unrelated or partially torn-down object.
    const uint32_t ownerType = u32(header) == 0x82097C50 ? 0x82097CF8 :
                               u32(header) == 0x82097D90 ? 0x82097E38 : 0;
    if (!ownerType || !copyRenderMemory(base, u32(header + 56), array, sizeof(array)) ||
        localId / 3 >= u32(array + 4)) return;
    const uint64_t entry = uint64_t(u32(array + 24)) + (localId / 3) * 4ull;
    uint32_t owner = 0;
    if (entry + 4 > 0x100000000ull || !readWord(base, uint32_t(entry), owner) ||
        !copyRenderMemory(base, owner, video, sizeof(video)) || u32(video) != ownerType) return;
    const uint32_t frame = u32(video + 80), key = u32(video + 126);
    std::array<uint8_t, 8> timestamp;
    if (!frame || !u16(video + 126) || !u16(video + 128) ||
        !copyRenderMemory(base, frame, timestamp.data(), timestamp.size())) return;
    evidence.known();
    {
        std::lock_guard lock(queueMutex);
        if (frameLifecycleSource().enabled() && !videoProvenance.observe({owner, ownerType, key}))
            evidence.known(false);
        if (auto it = videos.find(key); it != videos.end() && it->second.owner == owner &&
            it->second.frame == frame && it->second.ownerType == ownerType && it->second.timestamp == timestamp) return;
    }
    auto image = std::make_shared<VideoFrame>();
    if (decodeVideoFrame(base, frame, *image)) return;
    // The original container retains this selected frame until its next
    // update on the engine thread. Only owned plane copies cross threads.
    std::lock_guard lock(queueMutex);
    if (!videos.contains(key) && videos.size() >= 4) videos.erase(videos.begin());
    videos[key] = {owner, frame, ownerType, timestamp, image};
    if (++videoImages == 1) std::printf("[EnginePreview] Copied original YUV video frame %ux%u, texture pair=%08X\n",
                                     image->width, image->height, key);
}

void enableEnginePreview() { active = true; }
bool enginePreviewEnabled() { return active.load(std::memory_order_relaxed)&&!captureAdmissionClosed.load(std::memory_order_acquire); }
void previewPrepareTexture(uint32_t id) {
    if (!active || !id) return;
    std::lock_guard lock(queueMutex);
    alphaColors.erase(id);
    if (auto it = textures.find(id); it != textures.end()) {
        textureBytes -= it->second->pixels.size(); textures.erase(it);
    }
    if (auto it = colorTextures.find(id); it != colorTextures.end()) {
        colorBytes -= it->second.image->bytes(); colorTextures.erase(it);
    }
}
std::shared_ptr<const ColorImage> previewCapturedTexture(uint32_t id,uint32_t resource) {
    std::lock_guard lock(queueMutex);
    const auto it=colorTextures.find(id);
    return it!=colorTextures.end() && it->second.resource==resource?it->second.image:nullptr;
}
void previewPublishTexture(uint32_t id,uint32_t resource,std::shared_ptr<const ColorImage> image) {
    if(!active || !id || !resource || !image || !image->valid())return;
    std::lock_guard lock(queueMutex);
    if(image->bytes()>colorBudget)return;
    if(auto it=colorTextures.find(id);it!=colorTextures.end()) {colorBytes-=it->second.image->bytes();colorTextures.erase(it);}
    if (!makeColorCacheRoom(image->bytes())) return;
    colorBytes+=image->bytes();colorTextures[id]={image,++colorUse,resource};++colorImages;
    if(image->authoredMips && !image->firstMip) {
        if(texturePreloads.size()==texturePreloadLimit) {
            texturePreloads.pop_front();++texturePreloadCounts.overflow;
        }
        texturePreloads.emplace_back(image);++texturePreloadCounts.queued;
    }
    if (TextureUploadTraceEnabled())
        std::fprintf(stderr,"[EngineImageUpload] authored id=%u resource=%08X size=%ux%u faces=%u first=%u levels=%zu bytes=%zu\n",
            id,resource,image->width,image->height,image->faces,image->firstMip,image->mips.size()+1,image->bytes());
}
bool takePreviewTexturePreload(std::shared_ptr<const ColorImage>& image) {
    // A caller's previous selection may own large pixel vectors. Release it
    // before taking the handoff lock, like the frame consumer's retire path.
    image.reset();
    std::lock_guard lock(queueMutex);
    if(texturePreloads.empty())return false;
    image=texturePreloads.front().lock();texturePreloads.pop_front();
    if(image)++texturePreloadCounts.taken;else ++texturePreloadCounts.expired;
    return true;
}
PreviewTexturePreloadCounters previewTexturePreloadCounters() {
    std::lock_guard lock(queueMutex);
    auto counters=texturePreloadCounts;counters.pending=texturePreloads.size();return counters;
}
std::shared_ptr<const ColorImage> promptReplacementFor(uint32_t textureId,
    const std::shared_ptr<const ColorImage>& image, PromptRenderSource source, PromptRenderContext context) {
    const auto nativeSource = source == PromptRenderSource::KeyboardMouse ? Prompts::Source::KeyboardMouse :
        source == PromptRenderSource::PlayStation ? Prompts::Source::PlayStation : Prompts::Source::Controller;
    const auto nativeContext = context == PromptRenderContext::Gameplay ?
        Prompts::Context::Gameplay : Prompts::Context::Menu;
    return Prompts::replacementFor(textureId, image, nativeSource, nativeContext);
}
std::shared_ptr<const ColorImage> promptReplacementForUv(uint32_t textureId,
    const std::shared_ptr<const ColorImage>& image, PromptRenderSource source, PromptRenderContext context,
    float u0, float v0, float u1, float v1) {
    const auto nativeSource = source == PromptRenderSource::KeyboardMouse ? Prompts::Source::KeyboardMouse :
        source == PromptRenderSource::PlayStation ? Prompts::Source::PlayStation : Prompts::Source::Controller;
    const auto nativeContext = context == PromptRenderContext::Gameplay ?
        Prompts::Context::Gameplay : Prompts::Context::Menu;
    return Prompts::replacementForUv(textureId, image, nativeSource, nativeContext, u0, v0, u1, v1);
}
std::atomic<uint64_t> gPromptAttempts{0}, gPromptClassified{0};
void countPromptOriginAttempt(bool classified) {
    const uint64_t attempts = ++gPromptAttempts;
    if (classified) ++gPromptClassified;
    if ((attempts & 255) == 0)
        std::fprintf(stderr, "[PromptOrigin] attempts=%llu classified=%llu\n",
            (unsigned long long)attempts, (unsigned long long)gPromptClassified.load());
}
void printPromptOriginCounters() {
    std::fprintf(stderr, "[PromptOrigin] attempts=%llu classified=%llu\n",
        (unsigned long long)gPromptAttempts.load(), (unsigned long long)gPromptClassified.load());
}
uint64_t promptOriginAttempts() { return gPromptAttempts.load(); }
uint64_t promptOriginClassified() { return gPromptClassified.load(); }
namespace {
struct PromptPending { uint32_t image = 0; uint8_t origin = 0; bool valid = false; };
thread_local PromptPending pendingPrompt;
thread_local PromptPending pendingStack[8];
thread_local unsigned pendingDepth = 0;
thread_local unsigned pendingOverflow = 0;
}
void previewBeginPromptCapture(uint32_t imageAddress) {
    if (pendingDepth < 8) {
        pendingStack[pendingDepth++] = pendingPrompt;
        pendingPrompt.image = imageAddress;
        pendingPrompt.origin = 0;
        pendingPrompt.valid = false;
    } else {
        // Fail closed: leave the saved depth-8 state untouched. Commits and
        // consumes while overflowed yield unknown without storing or clearing.
        ++pendingOverflow;
    }
}
bool previewCommitPromptOrigin(uint32_t imageAddress, uint8_t origin) {
    if (!imageAddress) return false;
    if (!pendingDepth && !pendingOverflow) return false;
    if (pendingOverflow) return false;
    if (!pendingPrompt.valid || pendingPrompt.image == imageAddress || pendingPrompt.image == 0) {
        pendingPrompt.image = imageAddress;
        pendingPrompt.origin = origin;
        pendingPrompt.valid = true;
        return true;
    }
    return false;
}
uint8_t takePromptOriginFor(uint32_t imageAddress) {
    if (pendingOverflow) return 0;
    uint8_t origin = 0;
    if (pendingPrompt.valid && pendingPrompt.image == imageAddress) origin = pendingPrompt.origin;
    pendingPrompt = {};
    return origin;
}
void previewEndPromptCapture() {
    if (pendingOverflow) { --pendingOverflow; return; }
    if (pendingDepth) pendingPrompt = pendingStack[--pendingDepth];
    else pendingPrompt = {};
}
void previewSetPendingPromptOrigin(uint32_t imageAddress, uint8_t origin) {
    previewCommitPromptOrigin(imageAddress, origin);
}
void previewObserveImage(uint8_t* base, uint32_t address, uint32_t id, uint32_t mip) {
    const uint8_t scopedOrigin = takePromptOriginFor(address);
    if (!active || !id || mip) return;
    auto image = std::make_shared<AlphaImage>();
    if (decodeAlphaImage(base, address, *image)) {
        auto color = std::make_shared<ColorImage>();
        if (decodeColorImage(base, address, *color)) { ++rejectedImages; return; }
        color->promptOrigin = scopedOrigin;
        std::lock_guard lock(queueMutex);
        if (auto it = colorTextures.find(id); it != colorTextures.end()) {
            colorBytes -= it->second.image->bytes(); colorTextures.erase(it);
        }
        if (!makeColorCacheRoom(color->bytes())) { ++rejectedImages; return; }
        colorBytes += color->bytes(); colorTextures[id] = {color, ++colorUse}; ++colorImages;
        if (TextureUploadTraceEnabled())
            std::printf("[EnginePreview] Copied original color texture id=%u size=%ux%u codec=%u\n",
                        id, color->width, color->height, color->sourceCodec);
        return;
    }
    std::lock_guard lock(queueMutex);
    if (textureBytes + image->pixels.size() > 32 * 1024 * 1024) { ++rejectedImages; return; }
    if (auto it = textures.find(id); it != textures.end()) textureBytes -= it->second->pixels.size();
    textureBytes += image->pixels.size(); textures[id] = image; alphaColors.erase(id); ++images;
    if (TextureUploadTraceEnabled())
        std::printf("[EnginePreview] Copied original alpha texture id=%u size=%ux%u\n", id, image->width, image->height);
}
std::shared_ptr<const AlphaImage> previewAlphaImageForSubtitleFont(uint32_t id) noexcept {
    try {
        std::lock_guard lock(queueMutex);
        const auto found = textures.find(id);
        return found == textures.end() ? nullptr : found->second;
    } catch (...) { return {}; }
}
std::shared_ptr<const ColorImage> previewColorImageForSubtitleFont(uint32_t id) noexcept {
    try {
        std::lock_guard lock(queueMutex);
        const auto found = colorTextures.find(id);
        return found == colorTextures.end() ? nullptr : found->second.image;
    } catch (...) { return {}; }
}
const char* decodeUploadImage(uint8_t* base,uint32_t address,uint32_t pixels,ColorImage& result) {
    uint8_t header[48]{};
    if (!copyRenderMemory(base,address,header,sizeof(header))) return "unreadable upload CImage";
    const auto width=u32(header+16),height=u32(header+20),format=u32(header+32),flags=u32(header+40);
    if(flags&0x200)return "upload CImage is metadata only";
    const bool alpha=format==0x40000 && u32(header+28)==1 && (flags&0x15800)==0x800;
    const bool luminance=format==0x2000 && u32(header+28)==1 && (flags&0x15800)==0x800;
    const bool luminanceAlpha=format==0x20000 && u32(header+28)==2 && (flags&0x15800)==0x800;
    const bool dxn=format==0x20000 && u32(header+28)==2 && (flags&0x15000)==0x11000;
    const bool rgb=(format==0x40 || format==0x800) && u32(header+28)==4 && (flags&0x15800)==0x800;
    if (!alpha && !luminance && !luminanceAlpha && !dxn && !rgb) {
        if(uint64_t(u32(header+8))+16!=pixels)return "upload pixels do not identify owned BC stream";
        return decodeColorImage(base,address,result);
    }
    if (u32(header)!=0x82097610 || !width || !height || width>2048 || height>2048) return "invalid upload image layout";
    const uint32_t allocation=u32(header+8),storage=u32(header+12);
    const uint32_t pitch=u32(header+24);
    if (!dxn && (pitch<uint64_t(width)*(rgb?4:luminanceAlpha?2:1) || pitch>8192)) return "invalid upload pitch";
    const size_t bytes=dxn?size_t((width+3)/4)*((height+3)/4)*16:size_t(pitch)*height;
    if (pixels<allocation || uint64_t(pixels)+bytes>uint64_t(allocation)+storage || uint64_t(pixels)+bytes>0x100000000ull)
        return "upload pixels escape owned CImage allocation";
    std::vector<uint8_t> input(bytes);
    if (!copyRenderMemory(base,pixels,input.data(),bytes)) return "unreadable upload pixels";
    ColorImage image;image.width=width;image.height=height;image.sourceCodec=alpha?0x40000:dxn?49:luminanceAlpha?10:rgb?format:2;image.pixels.resize(size_t(width)*height*4);
    if (rgb) {
        // 8226977C/B8 map CImage0x40/0x800 to XDK X8R8G8B8/A8R8G8B8.
        // This observer runs before the temporary 82257E8C word byte-swap;
        // original CImage storage is B,G,R,X/A, with row pitch retained.
        for(unsigned y=0;y<height;++y)for(unsigned x=0;x<width;++x) {
            const auto* in=input.data()+size_t(y)*pitch+x*4;auto* out=image.pixels.data()+(size_t(y)*width+x)*4;
            out[0]=in[2];out[1]=in[1];out[2]=in[0];out[3]=format==0x800?in[3]:255;
        }
    } else if (alpha) {
        for(unsigned y=0;y<height;++y)for(unsigned x=0;x<width;++x) {
            const size_t i=size_t(y)*width+x;image.pixels[i*4]=image.pixels[i*4+1]=image.pixels[i*4+2]=255;
            image.pixels[i*4+3]=input[size_t(y)*pitch+x];
        }
    } else if (luminanceAlpha) {
        // Original82269810 maps linear CImage0x20000 to A8L8 (fetch10),
        // distinct from compressed DXN's use of the same CImage format.
        // Before the original upload's byte swap BE A8L8 stores A,L (V,U).
        // Preserve its logical sampler view L,L,L,A for the YUV program.
        for(unsigned y=0;y<height;++y)for(unsigned x=0;x<width;++x) {
            const auto* in=input.data()+size_t(y)*pitch+x*2;
            auto* out=image.pixels.data()+(size_t(y)*width+x)*4;
            out[0]=out[1]=out[2]=in[1];out[3]=in[0];
        }
    } else if (luminance) {
        // 82269700 maps CImage format0x2000 to XDK L8=0x28000102.
        for (unsigned y=0;y<height;++y) for(unsigned x=0;x<width;++x) {
            const size_t i=size_t(y)*width+x;image.pixels[i*4]=image.pixels[i*4+1]=image.pixels[i*4+2]=input[size_t(y)*pitch+x];image.pixels[i*4+3]=255;
        }
    } else {
        auto block=[](const uint8_t* p,std::array<uint8_t,16>& values) {
            uint8_t table[8]{p[0],p[1]};
            if (p[0]>p[1]) for (unsigned k=1;k<=6;++k) table[k+1]=uint8_t(((7-k)*p[0]+k*p[1])/7);
            else {for (unsigned k=1;k<=4;++k)table[k+1]=uint8_t(((5-k)*p[0]+k*p[1])/5);table[6]=0;table[7]=255;}
            uint64_t indices=0;for(unsigned k=0;k<6;++k)indices|=uint64_t(p[k+2])<<(8*k);
            for(unsigned k=0;k<16;++k)values[k]=table[(indices>>(3*k))&7];
        };
        const unsigned blocksX=(width+3)/4;
        for (unsigned by=0;by<(height+3)/4;++by) for(unsigned bx=0;bx<blocksX;++bx) {
            const auto* p=input.data()+(size_t(by)*blocksX+bx)*16;
            std::array<uint8_t,16> luma{},alpha{};block(p,luma);block(p+8,alpha);
            // Original82257450 chooses0x08000171: DXN/BC5 with component
            // selectors0,0,0,1 (bits18,21,24,27). Match its L,L,L,A view.
            for(unsigned y=0;y<4;++y)for(unsigned x=0;x<4;++x)if(bx*4+x<width && by*4+y<height) {
                auto* out=image.pixels.data()+(size_t(by*4+y)*width+bx*4+x)*4;const auto k=y*4+x;
                out[0]=out[1]=out[2]=luma[k];out[3]=alpha[k];
            }
        }
    }
    result=std::move(image);return nullptr;
}
static bool submitTriangles(uint8_t* base, uint32_t indices, uint32_t triangles, PreviewCaptureScope* source = nullptr) {
    if (!active || worldActive) return false;
    PreviewCaptureScope ownSource(source == nullptr,FrameIntegrityReason::capture,{currentContext,base,0,RenderFrameWitness::Kind::legacyGui});
    auto& capture = source ? *source : ownSource;
    if(!capture.captureAllowed())return false;
    ++observed;
    // 65535 describes a list of child requests. Original recursion reaches
    // these wrappers again; the parent must not duplicate its child meshes.
    if (triangles == 65535 || !triangles) { capture.empty(); return false; }
    if (!indices) { capture.rejected(FrameIntegrityReason::missingInput); return false; }
    uint8_t attributes[160], projection[64], model[64], viewport[16];
    uint32_t matrixBase = 0, matrixIndex = 0, descriptor = 0, vbId = 0;
    auto reject = [&](unsigned reason) { ++unsupported; ++rejectionReasons[reason];
        capture.rejected(reason == 9 ? FrameIntegrityReason::budget : FrameIntegrityReason::capture); return false; };
    if (!copyRenderMemory(base, context + 16896, attributes, sizeof(attributes)) ||
        !copyRenderMemory(base, context + 17088, projection, sizeof(projection)) ||
        !copyRenderMemory(base, context + 17152, viewport, sizeof(viewport)) ||
        !readWord(base, context + 8224, matrixBase) || !readWord(base, context + 8232, matrixIndex) ||
        !readWord(base, context + 16512, descriptor) || !readWord(base, context + 12564, vbId) ||
        matrixIndex >= 256 || uint64_t(matrixBase) + matrixIndex * 656ull + 80 > 0x100000000ull ||
        !copyRenderMemory(base, matrixBase + matrixIndex * 656 + 16, model, 64)) return reject(0);
    // Original 8225D780 selects the explicit CPU descriptor before the
    // stored-buffer ID. The ID may remain set while immediate data is active.
    // Inline data is a fallback only when both selectors are absent.
    if (!descriptor && vbId) return reject(1);
    // Initial bring-up supports the captured fixed-function text material:
    // identity model-view, one alpha texture, vertex tint and alpha blending.
    // Other material/pass contracts stay explicitly counted as unsupported.
    const bool textMaterial = !u32(attributes) && !u32(attributes + 4) && u32(attributes + 92) == 0x01100218 &&
                             attributes[144] == 5 && attributes[145] == 6;
    const bool opaqueMaterial = !u32(attributes) && !u32(attributes + 4) && u32(attributes + 92) == 0x01100212 &&
                               attributes[144] == 2 && attributes[145] == 1;
    bool videoMaterial = false;
    if (u32(attributes) && !u32(attributes + 4) && u32(attributes + 92) == 0x01100212 &&
        attributes[144] == 2 && attributes[145] == 1 && u32(attributes + 108) == 0xFFFFFFFF &&
        u32(attributes + 116) == 0xFFFFFFFF) {
        uint8_t program[20];
        constexpr char name[] = "CMWnd_ModTexture_PaintVideo_YUV2RGB";
        char actual[sizeof(name)];
        videoMaterial = copyRenderMemory(base, u32(attributes), program, sizeof(program)) && u32(program) == 5 &&
            !u32(program + 8) && !u32(program + 12) && !u32(program + 16) &&
            copyRenderMemory(base, u32(program + 4), actual, sizeof(actual)) && !std::memcmp(actual, name, sizeof(name));
    }
    if (!textMaterial && !opaqueMaterial && !videoMaterial) return reject(2);
    const auto displayMode = nativeVideoMode();
    const bool originalViewport = u32(viewport + 8) == 1280 && u32(viewport + 12) == 720;
    const bool nativeViewport = u32(viewport + 8) == displayMode.width && u32(viewport + 12) == displayMode.height;
    if (u32(viewport) || u32(viewport + 4) || (!originalViewport && !nativeViewport))
        return reject(3);
    for (unsigned stage = videoMaterial ? 2 : 1; stage < 16; ++stage)
        if (u16(attributes + 8 + stage * 2)) return reject(4);
    for (unsigned i = 0; i < 16; ++i)
        if (f32(model + i * 4) != (i % 5 == 0 ? 1.0f : 0.0f)) return reject(5);
    std::shared_ptr<const AlphaImage> texture;
    std::shared_ptr<const VideoFrame> video;
    std::shared_ptr<const ColorImage> colorTexture;
    {
        std::lock_guard lock(queueMutex);
        if (videoMaterial) {
            auto it = videos.find(u32(attributes + 8));
            if (it != videos.end()) video = it->second.image;
        } else {
            auto it = textures.find(u16(attributes + 8));
            if (textMaterial && it != textures.end()) texture = it->second;
            auto color = colorTextures.find(u16(attributes + 8));
            if (!texture && color != colorTextures.end() && color->second.image->faces==1) {
                colorTexture = color->second.image; color->second.used = ++colorUse;
            }
        }
    }
    if (!texture && !video && !colorTexture) {
        if(profileEngineCpu) {
            static unsigned reports=0;
            if(reports++<64)std::fprintf(stderr,
                "[GuiMissingTexture] id=%u pair=%08X material=%s descriptor=%08X triangles=%u flags=%08X\n",
                unsigned(u16(attributes+8)),u32(attributes+8),videoMaterial?"video":textMaterial?"text":"opaque",
                descriptor,triangles,u32(attributes+92));
        }
        return reject(6);
    }
    SimpleMesh mesh;
    if (!descriptor) descriptor = context + 12480;
    const bool whiteColor = videoMaterial || (colorTexture && u32(attributes + 108) == 0xFFFFFFFF &&
                                             u32(attributes + 116) == 0xFFFFFFFF);
    if (decodeSimpleMesh(base, descriptor, indices, triangles, mesh, whiteColor)) return reject(7);
    for (unsigned i = 0; i < 16; ++i) {
        mesh.projection[i] = f32(projection + i * 4);
        if (!std::isfinite(mesh.projection[i])) return reject(8);
    }
    mesh.texture = texture;
    mesh.video = video;
    mesh.colorTexture = colorTexture;
    mesh.textureId = u16(attributes + 8);
    mesh.opaque = opaqueMaterial;
    mesh.subtitle = currentSubtitleRenderContext();
    std::unique_lock lock(queueMutex);
    ensureFrameLifecycle();
    if (video && frameLifecycleSource().enabled()) {
        notePendingContentMutation();pendingLifecycle.noteVideo();
        if(RenderFrameWitness::enabled())pendingRenderSemanticLifecycle.noteVideo();
    }
    const size_t videoBytes = video ? video->luma.size() + video->chroma.size() : 0;
    auto newColorBytes = colorTexture && std::none_of(pending.begin(), pending.end(),
        [&](const auto& queued) { return queued.colorTexture == colorTexture; }) ? colorTexture->bytes() : 0;
    // World commands must not exhaust the separate UI draw allowance.
    if(liveStreaming() && !pending.empty() && (pending.size()>=livePartCommands ||
       pendingVertices+mesh.vertices.size()>262144 || pendingVideoBytes+videoBytes>32*1024*1024 ||
       pendingColorBytes+newColorBytes>64*1024*1024)) {
        publishPreviewPart(lock,false);newColorBytes=colorTexture?colorTexture->bytes():0;
    }
    if ((!liveStreaming() && pendingGuiDraws >= 512) || !reservePreviewCommand(lock) || pendingVertices + mesh.vertices.size() > 262144 ||
        pendingVideoBytes + videoBytes > 32 * 1024 * 1024 || pendingColorBytes + newColorBytes > 64 * 1024 * 1024) {
        notePendingContentMutation();++pendingCounts.guiDrops;return reject(9);
    }
    notePendingContentMutation();
    pendingVideoBytes += videoBytes;
    pendingColorBytes += newColorBytes;
    if (video) ++videoMeshes;
    if (colorTexture) ++colorMeshes;
    ++pendingGuiDraws;pendingVertices += mesh.vertices.size();appendPreviewCommand(std::move(mesh),capture); ++accepted;
    capture.accepted();
    return true;
}
void previewObserveTriangles(uint8_t* base, uint32_t indices, uint32_t triangles) {
    submitTriangles(base, indices, triangles);
}
template<class Geometry>
static void previewObserveWorldInto(uint8_t* base,Geometry&& geometry,PreviewCaptureScope* source) {
    PreviewCaptureScope ownSource(source == nullptr,FrameIntegrityReason::capture,{currentContext,base,0,RenderFrameWitness::Kind::draw});
    auto& capture = source ? *source : ownSource;
    if(!capture.captureAllowed())return;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    ObserverCpu::Scope observerCpuScope;
#endif
    EngineCpuScope profile(EnginePhase::snapshot);
    if (!active) return;
    worldActive=true;
    try {
        auto draw=captureWorldDrawForQueue(base,std::forward<Geometry>(geometry));
        if(!draw) {capture.rejected(FrameIntegrityReason::capture);return;}
        std::unique_lock lock(queueMutex);
        ensureFrameLifecycle();
        if (frameLifecycleSource().enabled()) {
            const auto evidence = videoProvenance.classify(draw->textureMask, draw->textureIds,
                [&](const VideoOwnerProvenance& owner) {
                    uint8_t current[136];
                    return copyRenderMemory(base, owner.owner, current, sizeof(current)) &&
                        u32(current) == owner.ownerType && u32(current + 126) == owner.texturePair &&
                        u32(current + 80) != 0;
                });
            if (evidence != VideoDrawEvidence::none) {
                notePendingContentMutation();
                pendingLifecycle.noteVideo(evidence == VideoDrawEvidence::video);
                if(RenderFrameWitness::enabled())pendingRenderSemanticLifecycle.noteVideo(evidence == VideoDrawEvidence::video);
            }
        }
        notePendingContentMutation();
        ++pendingCounts.worldDraws;
        // Draws retain shared immutable buffers. Count each retained resource
        // once, not once per depth/light/fog/material pass. UI vertices are
        // copied per mesh and use a separate budget.
        size_t additionalVertices=0,additionalBytes=0;
        // The captured draw owns these resources through
        // publication. Accounting needs identities, not extra shared_ptr copies
        // that contend with resource releases on the render thread.
        const std::array resources{draw->geometry.vertices.get(),draw->geometry.indices.get()};
        auto measureGeometry=[&] {
            additionalVertices=additionalBytes=0;
            for(size_t i=0;i<resources.size();++i) {
                const auto* resource=resources[i];
                if(i && resource==resources[0])continue;
                if(!pendingGeometry.contains(resource)) {
                    additionalVertices+=resource->vertexCount;additionalBytes+=resource->bytes();
                }
            }
        };
        measureGeometry();
        if(liveStreaming() && !pending.empty() && (pending.size()>=livePartCommands ||
           pendingWorldVertices+additionalVertices>4*1024*1024 ||
           pendingGeometryBytes+additionalBytes>worldGeometryByteLimit)) {
            publishPreviewPart(lock,false);measureGeometry();
        }
        if (!reservePreviewCommand(lock) || pendingWorldVertices+additionalVertices>4*1024*1024 ||
            pendingGeometryBytes+additionalBytes>worldGeometryByteLimit) {
            notePendingContentMutation();
            if(pending.size()>=4096)++pendingCounts.commandDrops;else ++pendingCounts.vertexDrops;
            const auto dropped=pending.size()>=4096?++worldCommandBudgetDrops:++worldVertexBudgetDrops;
            capture.rejected(FrameIntegrityReason::budget);
            if(dropped<=8)std::fprintf(stderr,"[EngineWorldQueueDrop] frame=%llu program=%s commands=%zu uniqueVertices=%zu uniqueGeometry=%zu uniqueBytes=%zu additionalVertices=%zu\n",
                frames.load()+1,draw->fragmentName.c_str(),pending.size(),pendingWorldVertices,pendingGeometry.size(),pendingGeometryBytes,additionalVertices);
            return;
        }
        for (uint32_t slots=draw->textureMask;slots;slots&=slots-1) {
            const unsigned s=std::countr_zero(slots);
            if(!draw->textureObjects[s].object || !draw->textureIds[s])continue;
            const auto it=colorTextures.find(draw->textureIds[s]);
            if(it==colorTextures.end())continue;
            const auto& texture=draw->textureObjects[s];const auto& sampler=draw->samplers[s];
            if(it->second.resource && (it->second.resource!=texture.object ||
               it->second.image->width!=texture.width || it->second.image->height!=texture.height ||
               it->second.image->faces!=texture.faces))continue;
            const auto required=(std::max)(texture.firstMip,sampler.lodValid?unsigned(sampler.minLevel):0u);
            if(it->second.image->firstMip>required)continue;
            draw.attachTexture(s,it->second.image);it->second.used=++colorUse;
        }
        for (uint32_t slots=draw->textureMask;slots;slots&=slots-1) {
            const unsigned s=std::countr_zero(slots);
            if(draw->textures[s])continue;
            if(!draw->textureObjects[s].object)continue;
            if(auto it=textures.find(draw->textureIds[s]);draw->textureIds[s] && it!=textures.end()) {
                auto& cached=alphaColors[draw->textureIds[s]];
                if(cached) {draw.attachTexture(s,cached);continue;}
                auto color=std::make_shared<ColorImage>();color->width=it->second->width;color->height=it->second->height;
                color->sourceCodec=2;color->pixels.resize(it->second->pixels.size()*4);
                for(size_t i=0;i<it->second->pixels.size();++i) {
                    color->pixels[i*4]=color->pixels[i*4+1]=color->pixels[i*4+2]=255;color->pixels[i*4+3]=it->second->pixels[i];
                }
                cached=color;draw.attachTexture(s,std::move(color));
            }
            if(!draw->textures[s] && draw->textureObjects[s].object) {
                traceMissingWorldTexture(base,draw->textureIds[s],draw->textureObjects[s].object,draw->textureObjects[s].storage);
                if(draw->material==WorldMaterial::ndsp || draw->material==WorldMaterial::fixed ||
                   draw->fragmentName.starts_with("XRShader_") || draw->fragmentName=="XRUtil_RenderSurface" ||
                   draw->fragmentName=="VBOp_GenEnv2" || draw->fragmentName=="VBOp_Fresnel" ||
                   draw->fragmentName=="CMWnd_ModTexture_PaintVideo_YUV2RGB" ||
                   draw->fragmentName=="GUIRGB2Grey" ||
                   // Water normals and fog maps are authored CPU images.
                   // Planar reflection0 and scene refraction4 are GPU inputs;
                   // CubeWater's reflection0 is its authored environment cube.
                   ((draw->fragmentName=="VBOp_FP20_Water" || draw->fragmentName=="VBOp_FP20_Water2" ||
                     draw->fragmentName=="VBOp_FP20_CubeWater" || draw->fragmentName=="VBOp_FP20_CubeWater2") &&
                    (s==1 || s==2 || s==6 || s==7 || (s==0 &&
                     (draw->fragmentName=="VBOp_FP20_CubeWater" || draw->fragmentName=="VBOp_FP20_CubeWater2")))) ||
                   // Effect shaders mix authored diffuse/distortion/masks
                   // with framebuffer/depth resolves. Recover only the former.
                   (draw->fragmentName=="WModel_FXRenderSurface" && s==1) ||
                   ((draw->fragmentName=="WModel_FXHeatHazeMask" || draw->fragmentName=="WModel_FXBlackHole") &&
                    (s==1 || s==2)) ||
                   // Darkness voice masks/noise are authored CPU images.
                   // Its scene input at slot0 remains a GPU resolve.
                   (draw->fragmentName=="XREngine_RadialBlurInvert" && s>=1 && s<=3) ||
                   // CCFuser texture1 is its original 324x18 RGB lookup map.
                   // Reload the source pixels if its CPU cache entry expired.
                   (draw->fragmentName=="XREngine_CCFuser" && s==1) ||
                   // DV5's pulse and perturbation tables are CPU noise images.
                   // Scene/depth/atlas slots0/1/5 remain GPU resolve inputs.
                   (draw->fragmentName=="WClientMod_DV5_0" && (s==2 || s==4)) ||
                   // Other World's grain uses authored noise at slot1; its
                   // scene0/depth2 and final OW1_2 inputs stay GPU resolves.
                   (draw->fragmentName=="WClientMod_OW1_1" && s==1)) {
                    auto decoded=std::make_shared<ColorImage>();
                    if(!decodeWorldTextureImage(base,draw->textureObjects[s].object,*decoded,draw->textureObjects[s].firstMip)) {
                        // Original82256008 fills video storage directly with
                        // decoder V,U bytes, without the initial upload's
                        // temporary pair swap. Fetch10 endian/selector decoding
                        // already exposes the shader's logical U,U,U,V view.
                        if(auto old=colorTextures.find(draw->textureIds[s]);old!=colorTextures.end()) {
                            colorBytes-=old->second.image->bytes();colorTextures.erase(old);
                        }
                        if (makeColorCacheRoom(decoded->bytes())) {
                            colorBytes+=decoded->bytes();colorTextures[draw->textureIds[s]]={decoded,++colorUse,draw->textureObjects[s].object};
                        }
                        draw.attachTexture(s,decoded);++colorImages;
                        if (TextureUploadTraceEnabled())
                            std::fprintf(stderr,"[EngineStreamedTexture] owned id=%u size=%ux%u format=%u\n",draw->textureIds[s],decoded->width,decoded->height,draw->textureObjects[s].format);
                    }
                }
            }
        }
        // Capture only distinct images used by this draw. Reuse this short
        // list if a budget boundary publishes the pending batch; all image
        // ownership stays in draw while the non-owning list is in use.
        std::array<const ColorImage*,16> images{};
        size_t imageCount=0;
        for(uint32_t slots=draw->textureMask;slots;slots&=slots-1) {
            const auto* image=draw->textures[std::countr_zero(slots)].get();
            if(image && std::find(images.begin(),images.begin()+imageCount,image)==images.begin()+imageCount)
                images[imageCount++]=image;
        }
        size_t additionalImageBytes=0;
        auto measureImages=[&] {
            additionalImageBytes=0;
            for(size_t i=0;i<imageCount;++i)
                if(!pendingWorldImages.contains(images[i]))additionalImageBytes+=images[i]->bytes();
        };
        measureImages();
        if(liveStreaming() && !pending.empty() && pendingWorldImageBytes+additionalImageBytes>worldImageByteLimit) {
            publishPreviewPart(lock,false);measureGeometry();measureImages();
        }
        if(pendingWorldVertices+additionalVertices>4*1024*1024 ||
           pendingGeometryBytes+additionalBytes>worldGeometryByteLimit) {
            notePendingContentMutation();
            ++pendingCounts.vertexDrops;++worldVertexBudgetDrops;capture.rejected(FrameIntegrityReason::budget);return;
        }
        if(pendingWorldImageBytes+additionalImageBytes>worldImageByteLimit) {
            notePendingContentMutation();
            ++pendingCounts.imageDrops;++worldImageBudgetDrops;capture.rejected(FrameIntegrityReason::budget);return;
        }
        notePendingContentMutation();
        for(const auto* resource:resources)if(pendingGeometry.insert(resource))pendingGeometryBytes+=resource->bytes();
        pendingWorldVertices+=additionalVertices;
        for(size_t i=0;i<imageCount;++i)pendingWorldImages.insert(images[i]);
        pendingWorldImageBytes+=additionalImageBytes;
        SimpleMesh command;command.promptContext=draw->promptContext;
        command.world=std::move(draw).publish();appendPreviewCommand(std::move(command),capture);
        ++worldQueued;
        capture.accepted();
    } catch (...) {capture.rejected(FrameIntegrityReason::exception);}
}
void previewObserveWorld(uint8_t* base,const StoredDraw& geometry,PreviewCaptureScope* source) {
    previewObserveWorldInto(base,geometry,source);
}
void previewObserveWorld(uint8_t* base,StoredDraw&& geometry,PreviewCaptureScope* source) {
    previewObserveWorldInto(base,std::move(geometry),source);
}
void previewObserveImmediateWorld(uint8_t* base,uint32_t device,uint32_t indices,uint32_t count,PreviewCaptureScope* source) {
    PreviewCaptureScope ownSource(source == nullptr && active && worldActive,FrameIntegrityReason::capture,{currentContext,base,device,RenderFrameWitness::Kind::draw});
    auto& capture = source ? *source : ownSource;
    if(!capture.captureAllowed())return;
    if (!active || !worldActive || !device || uint64_t(device)+12456>0x100000000ull) {
        capture.rejected(FrameIntegrityReason::invalidState); return;
    }
    if (!count) {capture.empty();return;}
    // Task-59 bounded pre-capture failure diagnostics. diagnose is read once;
    // when false the original path below runs with no extra guest reads,
    // logging, hashing or allocations. Failure collection never stops after
    // successes; only the first 2 smoke successes log a reference line.
    const bool diagnose=profileEngineCpu;
    uint32_t smokeTex0=0;
    if(diagnose) {
        uint8_t idBytes[2]{};
        // File-scope context below (same 0x82A69B00 as the local below).
        if(copyRenderMemory(base,context+16896+8,idBytes,sizeof(idBytes)))smokeTex0=u16(idBytes);
    }
    const bool smoke=smokeTex0==1477 || smokeTex0==1371;
    uint32_t beFlags=0,id=0,boundVal=0,descriptor=0;
    bool haveAttr=false;
    auto fail=[&](unsigned category,const ImmediateCaptureReason* reason=nullptr) {
        capture.rejected(category == 6 ? FrameIntegrityReason::exception : FrameIntegrityReason::capture);
        if(diagnose)reportImmediateCapture(category,smokeTex0,device,indices,count,
            beFlags,id,boundVal,descriptor,reason,haveAttr);
    };
    try {
        constexpr uint32_t context=0x82A69B00;
        std::array<uint8_t,160> attributes{};std::array<uint8_t,24> state{};
        if (!copyRenderMemory(base,context+16896,attributes.data(),attributes.size())) {fail(0);return;}
        haveAttr=true;beFlags=u32(attributes.data()+92);
        if(!copyRenderMemory(base,context+16512,state.data(),state.size())) {fail(1);return;}
        descriptor=u32(state.data());id=u32(state.data()+20);
        std::shared_ptr<const StoredGeometry> stored;
        if (!descriptor && id && id!=0xFFFFFFFF) {
            std::array<uint8_t,4> bound{};
            if (!copyRenderMemory(base,device+12452,bound.data(),4)) {fail(2);return;}
            boundVal=u32(bound.data());
            if(!(stored=storedGeometryCache().vertexStream(base,id,boundVal))) {fail(2);return;}
        } else if (!descriptor) descriptor=context+12480;
        StoredDraw geometry;
        ImmediateCaptureReason reason;
        if (!snapshotImmediateWorldGeometry(base,descriptor,indices,count,std::move(stored),geometry,
            diagnose?&reason:nullptr)) {fail(3,diagnose?&reason:nullptr);return;}
        if(!captureEngineVertexBindings(base,geometry.vertexBindings)) {fail(4);return;}
        if(geometry.vertexBindings->deviceAddress!=device) {fail(5);return;}
        if(diagnose && smoke && immediateSmokeSuccessLogged.fetch_add(1,std::memory_order_relaxed)<2)
            std::fprintf(stderr,"[ImmediateCaptureOk] frame=%llu ms=%llu tex0=%u device=%08X indices=%08X count=%u "
                "descriptor=%08X boundId=%u vcount=%u indexCount=%u beFlags=%08X\n",
                frames.load(std::memory_order_relaxed),GetTickCount64(),smokeTex0,
                device,indices,count,descriptor,id,
                geometry.vertices?geometry.vertices->vertexCount:0u,geometry.indexCount,beFlags);
        previewObserveWorld(base,std::move(geometry),&capture);
    } catch (...) { fail(6); }
}
void previewObserveClear(uint8_t* base,uint32_t device,uint32_t flags,uint32_t color,float depth,uint32_t stencil,const std::array<int32_t,4>& rectangle) {
    if (!active) return;
    PreviewCaptureScope capture(true,FrameIntegrityReason::capture,{currentContext,base,device,RenderFrameWitness::Kind::clear});
    if(!capture.captureAllowed())return;
    try {
        auto clear=std::make_shared<WorldClear>();
        if (!snapshotWorldClear(base,device,flags,color,depth,stencil,*clear)) {capture.rejected(FrameIntegrityReason::capture);return;}
        if(rectangle[2]<rectangle[0] || rectangle[3]<rectangle[1]) {capture.rejected(FrameIntegrityReason::invalidState);return;}
        const bool emptyRectangle=rectangle[2]==rectangle[0] || rectangle[3]==rectangle[1];
        clear->rectangle=rectangle;
        std::unique_lock lock(queueMutex);
        if (!reservePreviewCommand(lock)) {notePendingContentMutation();++pendingCounts.clearDrops;capture.rejected(FrameIntegrityReason::budget);return;}
        SimpleMesh command;command.worldClear=std::move(clear);appendPreviewCommand(std::move(command),capture);
        if(emptyRectangle)capture.empty();else capture.accepted();
    } catch (...) {capture.rejected(FrameIntegrityReason::exception);}
}
void previewObserveDecodedTriangles(uint8_t* base, uint32_t indices, uint32_t capacity, uint32_t produced) {
    if (!active) return;
    PreviewCaptureScope capture(!worldActive);
    if(!capture.captureAllowed())return;
    ++decodedBatches;
    // Original 8225DE78 allocates at most 8192 BE16 indices per chunk and
    // passes the produced count directly to triangle-list DrawIndexed.
    if (!capacity || capacity > 8192 || produced > capacity || produced % 3) {
        ++decodedInvalid;capture.rejected(FrameIntegrityReason::invalidState);return;
    }
    if (!produced) {capture.empty();return;}
    decodedIndices += produced;
    if (submitTriangles(base, indices, produced / 3,&capture)) ++decodedAccepted;
}
bool previewWorldActive() {return worldActive;}
void previewObserveResolve(uint8_t* base,uint32_t device,uint32_t flags,uint32_t rectangle,uint32_t destination,
                           uint32_t offset,uint32_t color,float depth,uint32_t stencil,uint32_t face,uint32_t mip) {
    if(!active || !worldActive) return;
    PreviewCaptureScope capture(true,FrameIntegrityReason::capture,{currentContext,base,device,RenderFrameWitness::Kind::resolve});
    if(!capture.captureAllowed())return;
    try {
        auto resolve=std::make_shared<WorldResolve>();
        if(!snapshotWorldResolve(base,device,flags,rectangle,destination,offset,color,depth,stencil,face,mip,*resolve)) {capture.rejected(FrameIntegrityReason::capture);return;}
        std::unique_lock lock(queueMutex);if(!reservePreviewCommand(lock)) {notePendingContentMutation();++pendingCounts.resolveDrops;capture.rejected(FrameIntegrityReason::budget);return;}
        SimpleMesh command;command.worldResolve=std::move(resolve);appendPreviewCommand(std::move(command),capture);
        capture.accepted();
    }catch(...){capture.rejected(FrameIntegrityReason::exception);}
}
void previewObservePresent(uint8_t* base,uint32_t frontbuffer,uint32_t device) {
    if(!active || !worldActive) return;
    PreviewCaptureScope capture(true,FrameIntegrityReason::capture,{currentContext,base,device,RenderFrameWitness::Kind::present});
    if(!capture.captureAllowed())return;
    try {
        auto texture=std::make_shared<WorldTexture>();
        if(!snapshotWorldTexture(base,frontbuffer,*texture)) {capture.rejected(FrameIntegrityReason::capture);return;}
        std::unique_lock lock(queueMutex);
        if(liveStreaming() && !reservePreviewCommand(lock)) {capture.rejected(FrameIntegrityReason::budget);return;}
        SimpleMesh command;command.worldPresent=std::move(texture);appendPreviewCommand(std::move(command),capture);
        capture.accepted();
    }catch(...){capture.rejected(FrameIntegrityReason::exception);}
}
void previewObserveDisplayGamma(uint8_t* base,uint32_t ramp,bool piecewise,uint32_t device) {
    if(!active)return;
    PreviewCaptureScope capture(true,FrameIntegrityReason::capture,{currentContext,base,device,RenderFrameWitness::Kind::gamma});
    if(!capture.captureAllowed())return;
    try {
        std::array<uint8_t,1536> bytes{};
        if(!copyRenderMemory(base,ramp,bytes.data(),bytes.size())) {capture.rejected(FrameIntegrityReason::capture);return;}
        DisplayGamma gamma;gamma.piecewise=piecewise;
        for(unsigned channel=0;channel<3;++channel) {
            for(unsigned entry=0;entry<(piecewise?128u:256u);++entry) {
                const auto* value=bytes.data()+channel*512+entry*(piecewise?4:2);
                gamma.entries[entry*3+channel]={uint32_t(u16(value)),piecewise?uint32_t(u16(value+2)):0u};
                if(!piecewise)gamma.entries[entry*3+channel][0]&=0xFFC0;
            }
        }
        std::unique_lock lock(queueMutex);
        static std::shared_ptr<const DisplayGamma> previous;
        if(previous && *previous==gamma) {capture.empty();return;}
        if(liveStreaming() && !reservePreviewCommand(lock)) {capture.rejected(FrameIntegrityReason::budget);return;}
        auto table=std::make_shared<DisplayGamma>(std::move(gamma));
        SimpleMesh command;command.displayGamma=table;appendPreviewCommand(std::move(command),capture);
        previous=std::move(table);
        capture.accepted();
    }catch(...){capture.rejected(FrameIntegrityReason::exception);}
}
void setPreviewFrameBackpressure(bool enabled,bool streaming) {
    {std::lock_guard lock(queueMutex);
        notePendingContentMutation();
        if(!enabled && pendingIntegrity.snapshot().epoch) pendingIntegrity.cancel();
        frameBackpressure=enabled;streamLargeFrames=enabled && streaming;}
    if(!enabled)frameConsumed.notify_all();
}
PreviewLifecycleQueueDiagnostic previewLifecycleQueueDiagnostic() {
    std::lock_guard lock(queueMutex);
    return {pendingContentGeneration.value,waitingPublishers,pendingContentGeneration.exhausted};
}
void previewBeginHistogram(unsigned bin,RenderFrameWitness::SourceSpec source) {
    if(!active || !worldActive)return;
    PreviewCaptureScope capture(true,FrameIntegrityReason::capture,source);
    if(!capture.captureAllowed())return;
    if(bin>=histogramResults.size() || activeHistogram || activeFlare) {capture.rejected(FrameIntegrityReason::invalidState);return;}
    std::unique_lock lock(queueMutex);
    if(liveStreaming())reservePreviewCommand(lock);
    auto& result=histogramResults[bin];if(!result)result=std::make_shared<WorldQueryResult>();
    activeHistogram=std::make_shared<WorldQuery>();activeHistogram->result=result;
    SimpleMesh command;command.worldQuery=activeHistogram;command.worldQueryBegin=true;
    appendPreviewCommand(std::move(command),capture);
    capture.accepted();
}
void previewEndHistogram(RenderFrameWitness::SourceSpec source) {
    PreviewCaptureScope capture(active && worldActive,FrameIntegrityReason::capture,source);
    if(!capture.captureAllowed())return;
    if(!activeHistogram) {capture.rejected(FrameIntegrityReason::invalidState);return;}
    std::unique_lock lock(queueMutex);
    if(liveStreaming())reservePreviewCommand(lock);
    SimpleMesh command;command.worldQuery=std::move(activeHistogram);appendPreviewCommand(std::move(command),capture);
    capture.accepted();
}
bool previewReadHistogram(unsigned bin,uint64_t& samples) {
    std::lock_guard lock(queueMutex);
    if(bin>=histogramResults.size() || !histogramResults[bin])return false;
    const auto value=histogramResults[bin]->samples.load(std::memory_order_acquire);
    if(value==UINT64_MAX)return false;
    samples=value;return true;
}
void previewBeginFlare(unsigned id,RenderFrameWitness::SourceSpec source) {
    if(!active || !worldActive)return;
    PreviewCaptureScope capture(true,FrameIntegrityReason::capture,source);
    if(!capture.captureAllowed())return;
    if(id>flareQueryMaximumId || activeHistogram || activeFlare) {capture.rejected(FrameIntegrityReason::invalidState);return;}
    std::unique_lock lock(queueMutex);
    if(liveStreaming())reservePreviewCommand(lock);
    // The u16 key bounds this lazy map to at most 65536 result owners. Keep
    // the previous completion while a newer GPU query is still pending.
    auto& result=flareResults[id];if(!result)result=std::make_shared<WorldQueryResult>();
    activeFlare=std::make_shared<WorldQuery>();activeFlare->result=result;
    SimpleMesh command;command.worldQuery=activeFlare;command.worldQueryBegin=true;
    appendPreviewCommand(std::move(command),capture);
    capture.accepted();
}
void previewEndFlare(RenderFrameWitness::SourceSpec source) {
    PreviewCaptureScope capture(active && worldActive,FrameIntegrityReason::capture,source);
    if(!capture.captureAllowed())return;
    if(!activeFlare) {capture.rejected(FrameIntegrityReason::invalidState);return;}
    std::unique_lock lock(queueMutex);
    if(liveStreaming())reservePreviewCommand(lock);
    SimpleMesh command;command.worldQuery=std::move(activeFlare);appendPreviewCommand(std::move(command),capture);
    capture.accepted();
}
bool previewReadFlare(unsigned id,uint64_t& samples) {
    std::lock_guard lock(queueMutex);
    const auto found=flareResults.find(id);
    if(found==flareResults.end())return false;
    const auto value=found->second->samples.load(std::memory_order_acquire);
    if(value==UINT64_MAX)return false;
    samples=value;return true;
}
namespace {
bool sameIntegrityProof(const FrameIntegrityProof& a,const FrameIntegrityProof& b) noexcept {
    const auto& x=a.counts;const auto& y=b.counts;
    return a.epoch==b.epoch && a.frameId==b.frameId && a.known==b.known && a.sealed==b.sealed &&
        a.cancelled==b.cancelled && a.reasons==b.reasons && x.attempted==y.attempted &&
        x.accepted==y.accepted && x.safeEmpty==y.safeEmpty && x.fallback==y.fallback &&
        x.rejected==y.rejected && x.unknown==y.unknown && x.outstanding==y.outstanding;
}
void publishPreviewPart(std::unique_lock<std::mutex>& lock,bool last,PreviewCaptureBoundary* boundary) {
    ensureFrameLifecycle();
    ensureFrameIntegrity();
    // Freeze only an observation candidate. Payload/proof/part publication keeps
    // its original order after the wait, which releases queueMutex to producers.
    const bool lifecycleEnabled=frameLifecycleSource().enabled();
    auto candidate=pendingLifecycle;
    std::optional<FrameLifecycleAccumulator> renderCandidate;
    if(RenderFrameWitness::enabled())renderCandidate.emplace(pendingRenderSemanticLifecycle);
    const auto observation=lifecycleEnabled?frameLifecycleSource().read():LifecycleObservation{};
    if(lifecycleEnabled)candidate.observe(observation);
    if(lifecycleEnabled&&renderCandidate&&renderCandidate->started())renderCandidate->observe(observation);
    if(renderCandidate&&renderCandidate->started())RenderFrameWitness::observeSemanticIdentity(*renderCandidate,renderSemanticIdentityFirst,observation);
    const auto generation=pendingContentGeneration.value,epoch=integrityCollectionEpoch();
    const auto logicalFrame=frames.load(std::memory_order_relaxed);
    const auto integrity=pendingIntegrity.snapshot();
    const auto partIndex=pendingIntegrityPart;
    const auto previousCompleted=previousFrameCompletedLifecycleSequence;
    const bool first=pendingFirst,backpressure=frameBackpressure,streaming=streamLargeFrames;
    {
        struct WaitingPublisher {
            WaitingPublisher(){++waitingPublishers;}
            ~WaitingPublisher(){--waitingPublishers;}
        } waiting;
        const auto* ctx=currentContext;
        StallProfiler::Scope stallWait(StallProfiler::Section::Wait, "preview frame producer backpressure",
            ctx ? ctx->lastFunction : 0, ctx ? uint32_t(ctx->lr) : 0,
            reinterpret_cast<uint64_t>(&frameConsumed), "frameConsumed condition variable");
        frameConsumed.wait(lock,[]{return !frameBackpressure || !frameReady;});
    }
    uint64_t fallbackReasons=0;
    const auto reason=[&](PreviewLifecycleScopeFallback bit){fallbackReasons|=uint64_t(bit);};
    if(pendingContentGeneration.exhausted)reason(PreviewLifecycleScopeFallback::generationExhausted);
    if(generation!=pendingContentGeneration.value)reason(PreviewLifecycleScopeFallback::contentChanged);
    if(integrity.frameId!=logicalFrame+1 || logicalFrame!=frames.load(std::memory_order_relaxed) || partIndex!=pendingIntegrityPart ||
       first!=pendingFirst || previousCompleted!=previousFrameCompletedLifecycleSequence)
        reason(PreviewLifecycleScopeFallback::identityChanged);
    if(!sameIntegrityProof(integrity,pendingIntegrity.snapshot()))reason(PreviewLifecycleScopeFallback::proofChanged);
    if(!epoch || integrity.epoch!=epoch || epoch!=integrityCollectionEpoch())reason(PreviewLifecycleScopeFallback::epochChanged);
    const auto lifecycleConfiguration=frameLifecycleSource().configuration();
    if(observation.configurationExhausted || lifecycleConfiguration.exhausted ||
       observation.configurationGeneration!=lifecycleConfiguration.value ||
       lifecycleEnabled!=frameLifecycleSource().enabled() || backpressure!=frameBackpressure || streaming!=streamLargeFrames)
        reason(PreviewLifecycleScopeFallback::configurationChanged);
    // No unlock is permitted between this revalidation and packet publication.
    notePendingContentMutation();
    pendingCounts.commands+=pending.size();++pendingCounts.parts;
    for(const auto& command:pending)if(command.world)++pendingCounts.passes[size_t(command.world->material)];
    if(!last)++streamedParts;
    if(last) {
    queueHighWater.store((std::max)(queueHighWater.load(std::memory_order_relaxed),pendingCounts.commands),std::memory_order_relaxed);
    if(pendingCounts.commands>4096 || pendingCounts.commandDrops || pendingCounts.vertexDrops ||
       pendingCounts.clearDrops || pendingCounts.resolveDrops || pendingCounts.guiDrops || pendingCounts.imageDrops) {
        ++oversizedFrames;
        if(queueFrameReports<32) {
            ++queueFrameReports;
            const auto& passes=pendingCounts.passes;
            std::fprintf(stderr,"[EngineQueueFrame] frame=%llu commands=%zu worldAttempts=%zu commandDrops=%zu vertexDrops=%zu clearDrops=%zu resolveDrops=%zu guiDrops=%zu lastPartVertices=%zu lastPartGeometry=%zu lastPartBytes=%zu depth=%zu motion=%zu ndsp=%zu fixed=%zu post=%zu parts=%zu imageDrops=%zu\n",
                frames.load()+1,pendingCounts.commands,pendingCounts.worldDraws,pendingCounts.commandDrops,pendingCounts.vertexDrops,
                pendingCounts.clearDrops,pendingCounts.resolveDrops,pendingCounts.guiDrops,pendingWorldVertices,
                pendingGeometry.size(),pendingGeometryBytes,passes[0],passes[1],passes[2],passes[3],passes[4],pendingCounts.parts,pendingCounts.imageDrops);
        }
    }
    pendingCounts={};pendingGuiDraws=0;++frames;
    }
    if (frameLifecycleSource().enabled()) {
        if(!fallbackReasons) {
            pendingLifecycle=std::move(candidate);
            if(RenderFrameWitness::enabled()&&pendingRenderSemanticLifecycle.started()) {
                pendingRenderSemanticLifecycle=std::move(*renderCandidate);
                renderSemanticIdentityLast=observation.identityChangeGeneration;
                renderSemanticIdentityExhausted|=observation.identityChangeExhausted;
            }
        } else {
            const auto fallback=frameLifecycleSource().read(); // Original conservative fallback.
            pendingLifecycle.observe(fallback);
            if(RenderFrameWitness::enabled()&&pendingRenderSemanticLifecycle.started()) {
                pendingRenderSemanticLifecycle.observe(fallback);
                renderSemanticIdentityLast=fallback.identityChangeGeneration;
                renderSemanticIdentityExhausted|=fallback.identityChangeExhausted;
                RenderFrameWitness::observeSemanticIdentity(pendingRenderSemanticLifecycle,renderSemanticIdentityFirst,fallback);
            }
        }
        pendingLifecycle.noteObservationScope(!fallbackReasons,fallbackReasons);
        if(RenderFrameWitness::enabled()&&pendingRenderSemanticLifecycle.started())
            pendingRenderSemanticLifecycle.noteObservationScope(!fallbackReasons,fallbackReasons);
    } else if(RenderFrameWitness::enabled()&&pendingRenderSemanticLifecycle.started())
        pendingRenderSemanticLifecycle.noteIdentityChange(); // Disabled/reset semantic source is never positive evidence.
    readyPart={pendingFirst,last,pendingLifecycle.snapshot(),pendingIntegrity.part(pendingIntegrityPart++,last),{}};pendingFirst=last;
    if(RenderFrameWitness::enabled()) {
        readyPart.renderWitness=pendingRenderWitness.part(readyPart.integrity.partIndex,last,RenderFrameWitness::terminal());
        readyPart.renderWitness.semanticSafety=pendingRenderSemanticLifecycle.snapshot();
        readyPart.renderWitness.semanticIdentityFirst=renderSemanticIdentityFirst;
        readyPart.renderWitness.semanticIdentityLast=renderSemanticIdentityLast;
        readyPart.renderWitness.semanticIdentityExhausted=renderSemanticIdentityExhausted;
        if(last)RenderFrameWitness::noteTailPublication(readyPart.renderWitness);
    }
    if(last) {
        previousFrameCompletedLifecycleSequence = readyPart.lifecycle.completedSequence;
        pendingLifecycle.reset();
        if(RenderFrameWitness::enabled()) {
            previousRenderSemanticCompleted=readyPart.renderWitness.semanticSafety.completedSequence;
            pendingRenderSemanticLifecycle.reset();pendingRenderWitness.reset();
            renderSemanticIdentityFirst=renderSemanticIdentityLast=0;renderSemanticIdentityExhausted=false;
        }
    }
    ready = std::move(pending); pending.clear();
    // The consumer returns only empty storage. Reuse capacity without moving
    // thousands of commands through the vector's growth stages every frame.
    pending.swap(recycledFrame);
    if(pending.capacity())frameBufferReuses.fetch_add(1,std::memory_order_relaxed);
    pendingVertices = pendingVideoBytes = pendingColorBytes = 0;
    pendingGeometry.clear();pendingGeometryBytes=pendingWorldVertices=0;
    pendingWorldImages.clear();pendingWorldImageBytes=0;frameReady = true;
    if(last)PreviewCaptureBoundaryAccess::bind(boundary);
    lock.unlock();frameAvailable.notify_one();
    lock.lock();
}
}
void previewEndFrame(PreviewCaptureBoundary* boundary) {
    if(captureAdmissionClosed.load(std::memory_order_acquire))return;
    StallProfiler::Scope stallRender(StallProfiler::Section::Rendering, "previewEndFrame");
    EngineCpuScope profile(EnginePhase::handoff);
    recordEngineFrameProcessor();
    if (!active) return;
    PreviewCaptureBoundary publication(PreviewCaptureBoundaryKind::none);
    if(!publication.captureAllowed()||(boundary&&!boundary->captureAllowed()))return;
    std::unique_lock lock(queueMutex,std::defer_lock);
    {
        StallProfiler::Scope stallWait(StallProfiler::Section::Wait, "previewEndFrame queue mutex",
            0,0,reinterpret_cast<uint64_t>(&queueMutex),"preview queue mutex");
        lock.lock();
    }
    publishPreviewPart(lock,true,boundary);
}
bool takePreviewFrame(std::vector<SimpleMesh>& frame,unsigned waitMilliseconds,PreviewFramePart* part) {
    StallProfiler::Scope stallRender(StallProfiler::Section::Rendering, "takePreviewFrame");
    std::unique_lock lock(queueMutex,std::defer_lock);
    {
        StallProfiler::Scope stallWait(StallProfiler::Section::Wait, "takePreviewFrame queue mutex",
            0,0,reinterpret_cast<uint64_t>(&queueMutex),"preview queue mutex");
        lock.lock();
    }
    if(waitMilliseconds && !frameReady) {
        StallProfiler::Scope stallWait(StallProfiler::Section::Wait, "preview frame consumer wait",
            0,0,reinterpret_cast<uint64_t>(&frameAvailable),"frameAvailable condition variable");
        frameAvailable.wait_for(lock,std::chrono::milliseconds(waitMilliseconds),[]{return frameReady;});
    }
    if (!frameReady) return false;
    if(part)*part=readyPart;
    auto completed=std::move(ready);ready.clear();frameReady=false;
    lock.unlock();frameConsumed.notify_one();
    // Retiring thousands of draw snapshots must not hold the producer's
    // queue lock. Their immutable shared resources outlive either frame.
    frame.swap(completed);
    completed.clear();
    // Never destroy retained resources under queueMutex. Publish only the
    // cleared allocation, retaining at most one spare command buffer.
    {std::lock_guard recycleLock(queueMutex);
        if(completed.capacity()>recycledFrame.capacity())completed.swap(recycledFrame);
    }
    return true;
}
void printPreviewCounters() {
    if (!active) return;
    printPromptOriginCounters();
    printStoredGeometryCounters();
    printWorldCounters();
    printWorldBankResetPerformance();
    std::fprintf(stderr,"[EngineWorldQueue] queued=%llu vertexBudgetDrops=%llu commandBudgetDrops=%llu\n",
        worldQueued.load(),worldVertexBudgetDrops.load(),worldCommandBudgetDrops.load());
    std::fprintf(stderr,"[EngineQueueFrames] highWater=%zu oversizedFrames=%zu\n",
        queueHighWater.load(std::memory_order_relaxed),oversizedFrames.load(std::memory_order_relaxed));
    std::fprintf(stderr,"[EngineQueueStreaming] intermediateParts=%llu imageBudgetDrops=%llu partCommandLimit=%zu geometryMiB=%zu imageMiB=%zu\n",
        streamedParts.load(),worldImageBudgetDrops.load(),livePartCommands,worldGeometryByteLimit/(1024*1024),worldImageByteLimit/(1024*1024));
    std::fprintf(stderr,"[EngineFrameBuffers] reused=%llu\n",frameBufferReuses.load(std::memory_order_relaxed));
    printEngineTextureCounters();
    printEngineVertexDescriptorCounters();
    printEnginePaletteCounters();
    printEngineVertexProgramCounters();
    std::fprintf(stderr, "[EnginePreview] observed=%llu accepted=%llu unsupported=%llu frames=%llu alphaImages=%llu rejectedImages=%llu\n",
        observed.load(), accepted.load(), unsupported.load(), frames.load(), images.load(), rejectedImages.load());
    std::fprintf(stderr, "[EnginePreview] nativeRenderedFrames=%llu nativeSubmittedMeshes=%llu\n",
                 renderedFrames.load(), renderedMeshes.load());
    std::fprintf(stderr, "[EnginePreview] videoImages=%llu acceptedVideoMeshes=%llu\n", videoImages.load(), videoMeshes.load());
    std::fprintf(stderr, "[EnginePreview] colorImages=%llu acceptedColorMeshes=%llu\n", colorImages.load(), colorMeshes.load());
    std::fprintf(stderr, "[EnginePreview] decodedBatches=%llu decodedIndices=%llu acceptedDecodedMeshes=%llu invalidDecodedBatches=%llu\n",
        decodedBatches.load(), decodedIndices.load(), decodedAccepted.load(), decodedInvalid.load());
    std::fprintf(stderr, "[EnginePreview] rejectedState=%llu rejectedStoredVB=%llu rejectedMaterial=%llu rejectedViewport=%llu rejectedTextureStages=%llu rejectedModel=%llu rejectedMissingTexture=%llu rejectedStreams=%llu rejectedProjection=%llu rejectedBudget=%llu\n",
        rejectionReasons[0].load(), rejectionReasons[1].load(), rejectionReasons[2].load(), rejectionReasons[3].load(),
        rejectionReasons[4].load(), rejectionReasons[5].load(), rejectionReasons[6].load(), rejectionReasons[7].load(),
        rejectionReasons[8].load(), rejectionReasons[9].load());
}
void recordPreviewRender(size_t meshCount) { ++renderedFrames; renderedMeshes += meshCount; }
}
