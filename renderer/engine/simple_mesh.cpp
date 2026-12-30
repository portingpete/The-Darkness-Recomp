#include "simple_mesh.h"
#include "native_layer.h"
#include "display_gamma.h"
#include "prompt_icons.h"
#include "texture_mip_layout.h"
#include "texture_linearize.h"
#include "texture_demand_history.h"
#include "texture_victims.h"
#include "texture_pixel_decode.h"
#include "texture_block_rows.h"
#include "texture_pixel_storage.h"
#include "engine_performance.h"
#include "stored_geometry.h"
#include "engine_texture_constants.h"
#include "engine_vertex_descriptor.h"
#include "engine_palette.h"
#include "engine_vertex_program.h"
#include "world_mesh.h"
#include "screen_fog.h"
#include "frame_resource_set.h"
#include "thread_counters.h"
#include "scene_work.h"
#include "render_trace.h"
#include "runtime/native/display_mode.h"
#include "runtime/native/runtime.h"
#include "runtime/native/graphics_settings.h"
#include "runtime/native/stall_profiler.h"
#include <windows.h>
#include <intrin.h>
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <cstring>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <thread>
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
// Lock-free guards for the per-draw paths (enqueue, execute, release). Both
// are written only under promptContextMutex. promptContextTracked counts the
// entries of every frame's two sets: while it is zero an erase or a lookup
// cannot find anything, so those calls return before the lock, as if they had
// run before any concurrent insert. promptContextEpoch changes whenever a
// frame's identity or generation changes; a thread may reuse the generation
// it last read for the same manager while the epoch stands.
std::atomic<uint32_t> promptContextTracked{0};
std::atomic<uint64_t> promptContextEpoch{1};
PromptContextFrame* findPromptContextFrame(uint8_t* base, uint32_t manager) noexcept {
    for (auto& frame : promptContextFrames)
        if (frame.base == base && frame.manager == manager) return &frame;
    return nullptr;
}
// Under promptContextMutex.
void clearPromptContextSets(PromptContextFrame& frame) noexcept {
    const auto entries = uint32_t(frame.gameplayDraws.size() + frame.subtitleDraws.size());
    frame.gameplayDraws.clear();
    frame.subtitleDraws.clear();
    if (entries) promptContextTracked.fetch_sub(entries);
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
bool frameBackpressure=false,paceWorldFrames=false,fullPacedSlots=false;
bool streamLargeFrames=false,pendingFirst=true;
std::atomic<int> frameMotionBlur{-1};
// The producer and consumer each own one batch. Published batches in the
// queue have separate resource limits. Charge shared geometry and images
// once per batch, even when several lighting passes use the same data.
constexpr size_t livePartCommands=512,readyPartDepth=previewReadyPartDepth;
constexpr size_t worldGeometryByteLimit=64*1024*1024,worldImageByteLimit=256*1024*1024;
constexpr size_t worldVertexLimit=4*1024*1024,guiVertexLimit=262144;
constexpr size_t videoByteLimit=32*1024*1024,guiColorByteLimit=64*1024*1024;
std::unordered_map<uint32_t, std::shared_ptr<const AlphaImage>> textures;
std::unordered_map<uint32_t, std::shared_ptr<const ColorImage>> alphaColors;
struct CachedColor {
    std::shared_ptr<const ColorImage> image;
    uint64_t used = 0;
    uint32_t resource = 0, pinEpoch = 0;
    TextureReuse<uint64_t> reuse;
    std::weak_ptr<const ColorImage> decoded;
    // A 2D draw can need CPU pixels. Share that
    // conversion while its consumer is alive, without pinning a second cache.
    std::shared_ptr<const ColorImage> rgba() {
        if(!image->blocksOnly)return image;
        if(auto existing=decoded.lock())return existing;
        auto result=std::make_shared<ColorImage>();
        if(!expandWorldImage(*image,*result))return {};
        decoded=result;
        return result;
    }
    void hit(uint64_t serial) noexcept {
        used = serial;
        reuse.hit(frames.load(std::memory_order_relaxed) + 1);
    }
};
std::unordered_map<uint32_t, CachedColor> colorTextures;
TextureVictims colorVictims;
TextureDemandHistory colorDemandHistory;
// NATIVE_LAYER: per-ID generation of colorTextures entries (guarded by queueMutex). An insert,
// replacement or erase of an ID advances only that ID's generation; other entries' node pointers
// stay valid across unordered_map inserts and rehashes. Published images are immutable.
std::array<uint32_t, 65536> colorIdGenerations{};
inline void bumpColorId(uint32_t id) noexcept { ++colorIdGenerations[id & 0xFFFF]; }
struct ColorLookupMemo {
    uint32_t generation = 0, id = 0; // ID 0 never matches: the draw path skips it.
    CachedColor* entry = nullptr;
    uint32_t resource = 0, width = 0, height = 0, faces = 0;
    unsigned firstMip = 0;
};
std::array<ColorLookupMemo, 8192> colorLookupMemo;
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
// Called under queueMutex after removing any old generation of this ID.
void admitColorImage(uint32_t id, CachedColor color) {
    auto& entry = colorTextures[id];
    entry = std::move(color);
    colorBytes += entry.image->bytes();
    bumpColorId(id);
    colorVictims.admitted(id, entry, frames.load(std::memory_order_relaxed) + 1);
}
// Called with queueMutex held. Ordinary textures can be reconstructed from
// resident guest pixels after eviction; verified GUI prompts also carry the
// selected original button name, which a pixel-only decode cannot recover.
// Retain that owned generation until explicit invalidation or replacement.
bool makeColorCacheRoom(size_t bytes) {
    if (bytes > colorBudget) return false;
    const auto frame = frames.load(std::memory_order_relaxed) + 1;
    // A traversal just beyond the budget can otherwise evict its entire
    // working set, in the same order, on every frame. Prefer recent cache
    // hits over a one-time admission. A budget shrink still trims oldest first.
    while (colorBytes > colorBudget - bytes) {
        const auto oldest = colorVictims.oldest(colorTextures, frame, bytes != 0);
        // Keep the cache bounded even if retained prompts fill its budget.
        if (oldest == colorTextures.end()) return false;
        colorBytes -= oldest->second.image->bytes();
        bumpColorId(oldest->first);colorTextures.erase(oldest);
    }
    return true;
}
struct CachedVideo {
    uint32_t owner = 0, frame = 0, ownerType = 0;
    std::array<uint8_t, 8> timestamp{};
    std::shared_ptr<const VideoFrame> image;
};
std::unordered_map<uint32_t, CachedVideo> videos;
std::vector<SimpleMesh> pending;
std::vector<std::vector<SimpleMesh>> recycledFrames;
void returnRecycledFrameLocked(std::vector<SimpleMesh>&& frame) {
    if (!frame.capacity()) return;
    constexpr size_t kMaxRecycledFrames = 3;
    if (recycledFrames.size() < kMaxRecycledFrames) {
        recycledFrames.push_back(std::move(frame));
        return;
    }
    auto smallest = std::min_element(recycledFrames.begin(), recycledFrames.end(),
        [](const auto& a, const auto& b) { return a.capacity() < b.capacity(); });
    if (smallest != recycledFrames.end() && frame.capacity() > smallest->capacity())
        frame.swap(*smallest);
}
struct ReadyPreviewPart {
    std::vector<SimpleMesh> commands;
    PreviewFramePart part;
    unsigned units=2;
};
std::deque<ReadyPreviewPart> readyParts; // published, not yet taken; frameReady == !empty()
std::atomic<uint64_t> frameBufferReuses{};
bool frameReady = false;
size_t pendingVertices = 0, pendingWorldVertices=0;
FrameResourceSet<StoredGeometry> pendingGeometry;
size_t pendingGeometryBytes=0;
FrameResourceSet<ColorImage> pendingWorldImages;
size_t pendingWorldImageBytes=0,pendingGuiDraws=0;
// World draws refer to stored geometry and decoded images without owning them
// (unowned_reference.h). Their owners are kept once per pin epoch instead (an
// epoch is previewPinEpochFrames frames): the geometry cache collects one per
// entry while it hands out references (StoredGeometryCache::drawFast), and
// one per image is added here when a draw that samples it is queued. Every
// part published during the epoch shares the set through its first command
// (SimpleMesh::retained), so a part's draws remain valid for as long as the
// part exists, wherever it is. The set of the epoch before is kept as well: a
// draw captured before an epoch boundary and queued after it takes its owners
// from there. Everything below is guarded by queueMutex.
struct FramePins {
    std::vector<std::shared_ptr<const StoredGeometry>> geometry; // Filled when the epoch ends.
    std::vector<std::shared_ptr<const ColorImage>> images;
};
std::shared_ptr<FramePins> framePins=std::make_shared<FramePins>(),previousFramePins;
// The geometry cache's pin epoch, advanced together with it at the end of
// every previewPinEpochFrames-th frame. CachedColor::pinEpoch equal to it:
// the image's owner is in framePins.
uint32_t framePinEpoch=1;
unsigned framePinAge=0; // Frames ended in this epoch.
std::atomic<uint64_t> stalePinRepins{},stalePinDrops{};
size_t lastFrameGeometryPins=0,lastFrameImagePins=0;
// The draw's geometry is alive (see the callers): own it in this epoch's set.
void repinGeometry(WorldDraw& draw) {
    auto& geometry=draw.geometry;
    framePins->geometry.push_back(ownerOf(geometry.vertices));
    if(geometry.indices!=geometry.vertices)framePins->geometry.push_back(ownerOf(geometry.indices));
    geometry.pinEpoch=framePinEpoch;
}
// A draw arrives with a geometry epoch other than the current one. Zero: it
// owns its geometry. The epoch before: it was captured before an epoch
// boundary and is queued after it, and the previous epoch's set, held above,
// owns the geometry. Anything older cannot be shown to be alive and is not
// drawn.
bool admitUnownedGeometry(WorldDraw& draw) {
    const auto epoch=draw.geometry.pinEpoch;
    if(!epoch)return true;
    if(uint32_t(epoch+1)!=framePinEpoch || !previousFramePins) {
        if(++stalePinDrops<=8)std::fprintf(stderr,"[EngineFramePins] dropped a draw captured in epoch %u at epoch %u\n",epoch,framePinEpoch);
        return false;
    }
    repinGeometry(draw);++stalePinRepins;
    return true;
}
// Repeats (SimpleMesh::repeat). The game queues its draws as records of many
// elements under one set of attributes and one transform. When the game
// applied nothing between two elements of a record (fogEmitter.elementClean,
// no vertex program preparation since), the second draw's captured state
// would be byte for byte the first one's. It is then queued as a command that
// shares the first one's WorldDraw and carries its own geometry, without
// reading the device again. DARK_RECORD_REPEAT=0 captures every element in
// full; 2 does that and compares the prediction with each capture
// (printRecordProbe).
const int recordRepeatMode = [] {
    const char* value = std::getenv("DARK_RECORD_REPEAT");
    return value && *value == '0' ? 0 : value && *value == '2' ? 2 : 1;
}();
uint64_t pendingPartSerial=1; // queueMutex: the part `pending` is building.
uint64_t firstPartSerial=1;   // first part of the same logical frame
// The world draw queueCapturedWorldLocked just queued, if later draws may
// repeat it: where it sits in `pending`, valid while that part is pending.
struct QueuedWorld {
    uint64_t part=0;size_t index=0;const WorldDraw* draw=nullptr;uint32_t epoch=0;
    SampledTextureGenerations textures;
};
thread_local QueuedWorld lastQueuedWorld;
// ...and the record and vertex program preparation it was captured under.
struct RepeatAnchor:QueuedWorld {bool valid=false;uint64_t record=0,prepares=0;};
thread_local RepeatAnchor repeatAnchor;
// Record thread only. One predicted repeat in 64 is captured in full and
// compared with its anchor; a difference turns repeats off for the session.
struct RecordRepeatCounts {uint64_t repeats=0,anchors=0,declined=0,audits=0,agreed=0,streamInvalidated=0,mismatches=0;unsigned audit=0;bool failed=false;};
RecordRepeatCounts recordRepeatCounts;
void printRecordRepeat() {
    const auto& c=recordRepeatCounts;
    if(recordRepeatMode!=1)return;
    std::fprintf(stderr,"[RecordRepeat] active=%d repeats=%llu anchors=%llu declined=%llu audits=%llu agreed=%llu streamInvalidated=%llu mismatches=%llu\n",
        int(!c.failed),static_cast<unsigned long long>(c.repeats),static_cast<unsigned long long>(c.anchors),
        static_cast<unsigned long long>(c.declined),static_cast<unsigned long long>(c.audits),
        static_cast<unsigned long long>(c.agreed),static_cast<unsigned long long>(c.streamInvalidated),
        static_cast<unsigned long long>(c.mismatches));
}
// DARK_DRAW_PIN_CHECK=1: before a part is published, confirm that everything
// its world draws refer to without owning has its owner in this epoch's set
// or among the geometry cache's pins of this epoch.
const bool drawPinCheck=[] {const char* value=std::getenv("DARK_DRAW_PIN_CHECK");return value && *value=='1';}();
struct DrawPinCheckCounts {uint64_t parts=0,draws=0,references=0,owning=0,unpinned=0;};
DrawPinCheckCounts drawPinCheckCounts;
void printFramePins();
void printDrawPinCheck() {
    const auto& c=drawPinCheckCounts;
    std::fprintf(stderr,"[DrawPinCheck] parts=%llu draws=%llu references=%llu owning=%llu unpinned=%llu\n",
        static_cast<unsigned long long>(c.parts),static_cast<unsigned long long>(c.draws),
        static_cast<unsigned long long>(c.references),static_cast<unsigned long long>(c.owning),
        static_cast<unsigned long long>(c.unpinned));
}
uint64_t worldQueued=0; // Protected by queueMutex, alongside pending commands.
std::atomic<uint64_t> worldVertexBudgetDrops{},worldCommandBudgetDrops{};
std::atomic<uint64_t> worldImageBudgetDrops{},streamedParts{};
struct QueueFrameCounts {
    size_t worldDraws=0, commandDrops=0, vertexDrops=0, clearDrops=0, resolveDrops=0, guiDrops=0;
    size_t commands=0,parts=0,imageDrops=0,intermediateUnits=0;
    std::array<size_t,5> passes{};
};
QueueFrameCounts pendingCounts;
// Startup-only opt-in; reads/writes below hold queueMutex. Disabled runs branch
// only at publication, never in a per-draw timer/counter path.
bool frameTimelineEnabled=false;
PreviewFrameDiagnostics pendingTimeline;
Detail::PreviewProducerClock producerTimelineClock;
uint32_t timelinePartThread=0;
int64_t previewTimelineNowNs() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
uint64_t previewTimelineFileTime(FILETIME time) noexcept {return uint64_t(time.dwHighDateTime)<<32|time.dwLowDateTime;}
// GetThreadTimes advances in scheduler ticks (15.6 ms), too coarse for one
// frame. The thread's cycle count is exact; convert it with the time-stamp
// counter rate measured against the steady clock over the first second.
double previewTimelineCyclesPer100ns(int64_t wallNs) noexcept {
    static std::atomic<double> rate{0};
    static const uint64_t startCycles=__rdtsc();
    static const int64_t startNs=wallNs;
    if(const double known=rate.load(std::memory_order_relaxed);known>0)return known;
    const uint64_t cycles=__rdtsc();
    if(wallNs-startNs<1'000'000'000 || cycles<=startCycles)return 0;
    const double measured=double(cycles-startCycles)/(double(wallNs-startNs)/100.0);
    rate.store(measured,std::memory_order_relaxed);
    return measured;
}
Detail::PreviewProducerBoundary previewTimelineBoundary() noexcept {
    FILETIME creation{},exit{},kernel{},user{};
    const bool times=GetThreadTimes(GetCurrentThread(),&creation,&exit,&kernel,&user)!=FALSE;
    ULONG64 cycles=0;
    const bool counted=QueryThreadCycleTime(GetCurrentThread(),&cycles)!=FALSE;
    const int64_t wallNs=previewTimelineNowNs();
    const double rate=previewTimelineCyclesPer100ns(wallNs);
    const bool valid=times && counted && rate>0;
    return {GetCurrentThreadId(),previewTimelineFileTime(creation),
        valid?uint64_t(double(cycles)/rate):0,wallNs,valid};
}
std::atomic<size_t> queueHighWater{0}, oversizedFrames{0};
unsigned queueFrameReports=0;
uint64_t publishPreviewPart(std::unique_lock<std::mutex>& lock,bool last);
bool liveStreaming() {return frameBackpressure && streamLargeFrames;}
bool reservePreviewCommand(std::unique_lock<std::mutex>& lock) {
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
__declspec(noinline) void copyEngineBytes(void* output,const void* input,size_t size) {
    // Draw validation mostly reads scalar words and short register groups.
    // Keep their loads in this SEH-covered call, but avoid the CRT memcpy
    // dispatcher for every word. The two end copies stay inside the requested
    // range, including unaligned reads next to an inaccessible page.
    auto* destination=static_cast<uint8_t*>(output);
    const auto* source=static_cast<const uint8_t*>(input);
    if(size<=32) {
        if(size>=16) {
            std::memcpy(destination,source,16);
            std::memcpy(destination+size-16,source+size-16,16);
        } else if(size>=8) {
            std::memcpy(destination,source,8);
            std::memcpy(destination+size-8,source+size-8,8);
        } else if(size>=4) {
            std::memcpy(destination,source,4);
            std::memcpy(destination+size-4,source+size-4,4);
        } else if(size>=2) {
            std::memcpy(destination,source,2);
            std::memcpy(destination+size-2,source+size-2,2);
        } else if(size) {
            *destination=*source;
        }
        return;
    }
    std::memcpy(output,input,size);
}
__declspec(noinline) bool equalEngineBytes(const void* expected,const void* input,size_t size) {
    return std::memcmp(expected,input,size)==0;
}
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
        clearPromptContextSets(*frame);
        frame->base = base;
        frame->manager = manager;
        frame->generation = promptContextGeneration < UINT64_MAX ? ++promptContextGeneration : 0;
        promptContextEpoch.fetch_add(1);
    } catch (...) {}
}
void retireQueuedPromptContexts() noexcept {
    try {
        std::lock_guard lock(promptContextMutex);
        for (auto& frame : promptContextFrames) {
            clearPromptContextSets(frame);
            frame.base = nullptr;
            frame.manager = 0;
            frame.generation = 0;
        }
        promptContextEpoch.fetch_add(1);
    } catch (...) {}
}
void retireQueuedPromptContexts(uint8_t* base, uint32_t manager) noexcept {
    if (!base || !manager) return;
    try {
        std::lock_guard lock(promptContextMutex);
        if (auto* frame = findPromptContextFrame(base, manager)) {
            clearPromptContextSets(*frame);
            frame->base = nullptr;
            frame->manager = 0;
            frame->generation = 0;
            promptContextEpoch.fetch_add(1);
        }
    } catch (...) {}
}
uint64_t queuedPromptGeneration(uint8_t* base, uint32_t manager) noexcept {
    if (!base || !manager) return 0;
    struct Cached { uint64_t epoch = 0; uint8_t* base = nullptr; uint32_t manager = 0; uint64_t generation = 0; };
    thread_local Cached cached;
    if (cached.base == base && cached.manager == manager && cached.epoch == promptContextEpoch.load())
        return cached.generation;
    try {
        std::lock_guard lock(promptContextMutex);
        const auto* frame = findPromptContextFrame(base, manager);
        cached = {promptContextEpoch.load(), base, manager, frame ? frame->generation : 0};
        return cached.generation;
    } catch (...) {}
    return 0;
}
void forgetQueuedPromptContext(uint8_t* base, uint32_t manager, uint32_t draw) noexcept {
    forgetQueuedPromptContext(base, manager, draw, queuedPromptGeneration(base, manager));
}
void forgetQueuedPromptContext(uint8_t* base, uint32_t manager, uint32_t draw, uint64_t generation) noexcept {
    if (!base || !manager || !draw || !generation) return;
    if (!promptContextTracked.load()) return;
    try {
        std::lock_guard lock(promptContextMutex);
        if (auto* frame = findPromptContextFrame(base, manager); frame && frame->generation == generation) {
            const auto removed = uint32_t(frame->gameplayDraws.erase(draw) + frame->subtitleDraws.erase(draw));
            if (removed) promptContextTracked.fetch_sub(removed);
        }
    } catch (...) {}
}
void recordQueuedPromptContext(uint8_t* base, uint32_t manager, uint32_t draw, PromptRenderContext context) noexcept {
    recordQueuedPromptContext(base, manager, draw, context, queuedPromptGeneration(base, manager));
}
void recordQueuedPromptContext(uint8_t* base, uint32_t manager, uint32_t draw, PromptRenderContext context, uint64_t generation) noexcept {
    if (!base || !manager || !draw || (draw & 3) || !generation) return;
    if (context != PromptRenderContext::Gameplay && !promptContextTracked.load()) return;
    try {
        std::lock_guard lock(promptContextMutex);
        if (auto* frame = findPromptContextFrame(base, manager); frame && frame->generation == generation) {
            // Clear first, including Menu and failed/overflowed replacements.
            if (frame->gameplayDraws.erase(draw)) promptContextTracked.fetch_sub(1);
            if (frame->generation && context == PromptRenderContext::Gameplay && frame->gameplayDraws.size() < promptDrawLimit &&
                frame->gameplayDraws.insert(draw).second) promptContextTracked.fetch_add(1);
        }
    } catch (...) {}
}
PromptRenderContext queuedPromptContext(uint8_t* base, uint32_t manager, uint32_t draw) noexcept {
    return queuedPromptContext(base, manager, draw, queuedPromptGeneration(base, manager));
}
PromptRenderContext queuedPromptContext(uint8_t* base, uint32_t manager, uint32_t draw, uint64_t generation) noexcept {
    if (!base || !manager || !draw || (draw & 3) || !generation) return PromptRenderContext::Menu;
    if (!promptContextTracked.load()) return PromptRenderContext::Menu;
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
    if (!subtitle && !promptContextTracked.load()) return;
    try {
        std::lock_guard lock(promptContextMutex);
        if (auto* frame = findPromptContextFrame(base, manager); frame && frame->generation == generation) {
            if (frame->subtitleDraws.erase(draw)) promptContextTracked.fetch_sub(1);
            if (subtitle && frame->subtitleDraws.size() < promptDrawLimit && frame->subtitleDraws.insert(draw).second)
                promptContextTracked.fetch_add(1);
        }
    } catch (...) {}
}
bool queuedSubtitleContext(uint8_t* base, uint32_t manager, uint32_t draw, uint64_t generation) noexcept {
    if (!base || !manager || !draw || (draw & 3) || !generation) return false;
    if (!promptContextTracked.load()) return false;
    try {
        std::lock_guard lock(promptContextMutex);
        if (const auto* frame = findPromptContextFrame(base, manager);
            frame && frame->generation == generation) return frame->subtitleDraws.contains(draw);
    } catch (...) {}
    return false;
}

bool copyRenderMemory(uint8_t* base, uint64_t address, void* output, size_t size) {
    if (!base || !output || !address || address >= 0x100000000ull || size > 0x100000000ull-address) return false;
#ifndef _WIN32
    return posixSafeCopy(output,base+address,size);
#else
    // The AOT engine shares this process. Avoid a kernel transition for each
    // small draw-state read while still rejecting inaccessible/decommitted
    // ranges, including a decommit that races the copy. Callers publish only
    // complete snapshots and keep their existing source-stability checks.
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
bool copyRenderMemoryBatch(uint8_t* base,std::span<const RenderMemoryRead> reads) {
    if(reads.size()>maxRenderMemoryBatchReads)return false;
#ifndef _WIN32
    for(const auto& read:reads)
        if(!copyRenderMemory(base,read.address,read.output,read.size))return false;
    return true;
#else
    // A fault must retain the failing request's diagnostic attribution. Keep
    // that request visible to the handler while the copy remains noinline,
    // so Clang cannot move faulting loads outside the protected call.
    const RenderMemoryRead* volatile activeRead=nullptr;
    __try {
        for(size_t index=0;index<reads.size();++index) {
            const auto& read=reads[index];
            if(!base || !read.output || !read.address || read.address>=0x100000000ull ||
               read.size>0x100000000ull-read.address)return false;
            activeRead=&read;
            copyEngineBytes(read.output,base+read.address,read.size);
        }
        return true;
    } __except(GetExceptionCode()==EXCEPTION_ACCESS_VIOLATION || GetExceptionCode()==EXCEPTION_IN_PAGE_ERROR
               ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        if(renderMemoryFaults.fetch_add(1,std::memory_order_relaxed)<4) {
            const auto* read=activeRead;
            std::fprintf(stderr,"[RenderMemoryFault] source=%08llX bytes=%zu\n",read->address,read->size);
        }
        return false;
    }
#endif
}
bool equalRenderMemory(uint8_t* base,uint64_t address,const void* expected,size_t size) {
    if(!base || !expected || !address || address>=0x100000000ull || size>0x100000000ull-address)return false;
#ifndef _WIN32
    return posixSafeEqual(expected,base+address,size);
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

static void allocateBlockOutput(ColorImage& image, uint32_t width, uint32_t height, bool reuseStorage) {
    const size_t bytes = size_t(width) * height * 4;
    if (reuseStorage) TexturePixelStorage::acquire(bytes, image.pixels);
    else image.pixels.resize(bytes);
}

static const char* decodeColorBlocks(std::span<const uint8_t> blocks,uint32_t width,uint32_t height,uint32_t codec,ColorImage& decoded,bool reuseStorage);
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
    ColorImage decoded;
    if(const auto error=decodeColorBlocks(blocks,width,height,codec,decoded,false))return error;
    // Retain the exact pre-swap stream for the upload's completion checks.
    // Never infer a compressed representation from decoded RGBA pixels.
    if(captureOriginalBC())try {
        OriginalBCTextureBuilder original;
        original.texture.format=codec==0?OriginalBCFormat::bc1:OriginalBCFormat::bc3;
        original.texture.width=width;original.texture.height=height;
        original.texture.levels.resize(1);
        if(original.append(0,blocks))decoded.originalBC.value=original.finish();
    } catch(...) { /* Optional storage. The RGBA decode is complete. */ }
    result=std::move(decoded);
    return nullptr;
}
// All callers own a private destination and publish it only after success.
// Its pixel buffer can hold scratch data. A complete decode overwrites it.
static const char* decodeColorBlocks(std::span<const uint8_t> blocks,uint32_t width,uint32_t height,uint32_t codec,ColorImage& decoded,bool reuseStorage) {
    const uint32_t blockSize=codec==0?8:16,blocksX=(width+3)/4,blocksY=(height+3)/4;
    if((codec!=0 && codec!=4) || blocks.size()!=uint64_t(blocksX)*blocksY*blockSize)return "invalid block image size";
    auto le32=[](const uint8_t* p){return uint32_t(p[0])|uint32_t(p[1])<<8|uint32_t(p[2])<<16|uint32_t(p[3])<<24;};
    decoded.width = width; decoded.height = height; decoded.sourceCodec = codec;
    allocateBlockOutput(decoded, width, height, reuseStorage);
    const bool vectorRows=width>=4 && height>=4 && TextureBlockRows::supported();
    const bool fastRows=vectorRows && !(width%4) && !(height%4);
    // BC1/BC3 bit layout and interpolation follow the Direct3D block-compression contract:
    // https://learn.microsoft.com/windows/win32/direct3d10/d3d10-graphics-programming-guide-resources-block-compression
    // Decode before the original uploader's temporary byte swap. Cropping only
    // unused edge texels preserves the original non-multiple-of-four dimensions.
    if(!parallelSceneRange(size_t(blocksX)*blocksY,1024,[&](size_t first,size_t end) {
    const auto expand=[&](const uint8_t* in,size_t begin,size_t stop,uint8_t* out) {
        if(codec==4) TextureBlockRows::expand<true>(in,width,begin,stop,out);
        else TextureBlockRows::expand<false>(in,width,begin,stop,out);
    };
    if(fastRows) {
        expand(blocks.data(),first,end,decoded.pixels.data());
        return true;
    }
    for(size_t blockIndex=first;blockIndex<end;++blockIndex) {
        const auto by=uint32_t(blockIndex/blocksX),bx=uint32_t(blockIndex%blocksX);
        if(vectorRows && by<height/4 && bx<width/4) {
            // A cropped row has ceil(width/4) source blocks but only
            // floor(width/4) full blocks. Keep the true destination pitch
            // and stop at either the clipped edge or this worker's boundary.
            const size_t row=blockIndex-bx;
            const size_t stop=(std::min)(end-row,size_t(width/4));
            expand(blocks.data()+row*blockSize,bx,stop,decoded.pixels.data()+size_t(by)*16*width);
            blockIndex=row+stop-1;
            continue;
        }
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
    return nullptr;
}

std::shared_ptr<const ColorImage> compactWorldImage(std::shared_ptr<const ColorImage> image) {
    if(!image || !image->originalBC.value || !image->valid())return image;
    const auto* blocks=image->nativeBlocks();
    if(!blocks || blocks->bytes()>=image->bytes())return image;
    // Do not mutate the published image. A previous frame, a mod or an
    // incremental upload can still own its complete RGBA generation.
    auto packed=std::make_shared<ColorImage>();
    packed->width=image->width;packed->height=image->height;
    packed->faces=image->faces;packed->sourceCodec=image->sourceCodec;
    packed->authoredMips=true;packed->blocksOnly=true;
    packed->mips.resize(image->mips.size());
    packed->originalBC.value=image->originalBC.value;
    return packed;
}

bool expandWorldMip(const ColorImage& source, unsigned mip, std::vector<uint8_t>& rgba,
                    uint64_t available) {
    if (!source.blocksOnly || !source.worldValid() || mip > source.mips.size()) return false;
    const auto& blocks = *source.originalBC.value;
    const auto width = (std::max)(1u, source.width >> mip);
    const auto height = (std::max)(1u, source.height >> mip);
    const auto level = std::span<const uint8_t>(blocks.levels[mip]);
    const auto bytes = blocks.levelFaceBytes(mip);
    const uint64_t faceBytes = uint64_t(width) * height * 4;
    if (faceBytes * (source.faces + (source.faces > 1)) > available) return false;
    std::vector<uint8_t> pixels;
    if (source.faces > 1) pixels.reserve(size_t(faceBytes * source.faces));
    for (unsigned face = 0; face < source.faces; ++face) {
        ColorImage part;
        if (decodeColorBlocks(level.subspan(face * bytes, bytes), width, height, source.sourceCodec,
                              part, false)) return false;
        if (source.faces == 1) pixels = std::move(part.pixels);
        else pixels.insert(pixels.end(), part.pixels.begin(), part.pixels.end());
    }
    rgba = std::move(pixels);
    return true;
}

bool expandWorldImage(const ColorImage& source,ColorImage& rgba) {
    if(!source.blocksOnly || !source.worldValid())return false;
    const auto& blocks=*source.originalBC.value;
    ColorImage result;
    result.width=source.width;result.height=source.height;
    result.faces=source.faces;result.sourceCodec=source.sourceCodec;
    result.authoredMips=true;result.mips.resize(source.mips.size());
    for(unsigned mip=0;mip<blocks.levels.size();++mip) {
        auto& pixels=mip?result.mips[mip-1]:result.pixels;
        if (!expandWorldMip(source, mip, pixels, UINT64_MAX)) return false;
    }
    result.originalBC.value=source.originalBC.value;
    if(!result.valid())return false;
    rgba=std::move(result);
    return true;
}

static const char* readWorldTextureFace(uint8_t* base,const TextureMipLayout& layout,unsigned face,
                                        bool tiled,unsigned endian,std::span<uint8_t> linear) {
    const unsigned bw=layout.blocksWide,bh=layout.blocksHigh,bytes=layout.bytesPerBlock;
    if(face>=layout.faces || uint64_t(layout.faceStrideBytes)*layout.faces>32*1024*1024 ||
       uint64_t(bw)*bh*bytes!=linear.size())return "streamed texture extent mismatch";
    // Fast path: copy the whole face once (single SEH guard) and swizzle
    // from that snapshot without further kernel transitions. Padding gaps
    // can be uncommitted in sparse suballocations; on failure fall back
    // to per-block reads that touch only addressed blocks.
    const uint64_t faceBase=uint64_t(layout.allocationAddress)+layout.surfaceOffsetBytes+
        uint64_t(face)*layout.faceStrideBytes;
    std::vector<uint8_t> faceSnapshot;
    // A successful snapshot overwrites every byte. Reuse the existing
    // bounded free list so large faces avoid allocating fresh pages per mip.
    struct ReturnSnapshot {
        std::vector<uint8_t>& bytes;
        ~ReturnSnapshot() { TexturePixelStorage::retire(bytes); }
    } release{faceSnapshot};
    bool haveSnapshot=false;
    if(layout.faceStrideBytes && layout.faceStrideBytes<=8*1024*1024 &&
       faceBase+layout.faceStrideBytes<=0x100000000ull) {
        TexturePixelStorage::acquire(layout.faceStrideBytes,faceSnapshot);
        if(copyRenderMemory(base,uint32_t(faceBase),faceSnapshot.data(),faceSnapshot.size()))
            haveSnapshot=true;
        else
            faceSnapshot.clear();
    }
    auto readSpan=[&](uint32_t alignedOffset,unsigned span,uint8_t* output)->bool {
        if(uint64_t(alignedOffset)+span>layout.faceStrideBytes || faceBase+alignedOffset+span>0x100000000ull)return false;
        if(haveSnapshot) {
            std::memcpy(output,faceSnapshot.data()+alignedOffset,span);
            return true;
        }
        return copyRenderMemory(base,uint32_t(faceBase+alignedOffset),output,span);
    };
    const bool transferred=haveSnapshot && linearizeTextureSnapshot(layout,tiled,endian,
        faceSnapshot.data(),faceSnapshot.size(),linear.data(),linear.size());
    if (!transferred) for(unsigned y=0;y<bh;++y)for(unsigned x=0;x<bw;++x) {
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
    return nullptr;
}

static const char* decodeTextureResource(uint8_t* base,uint32_t object,ColorImage& result,
                                         unsigned firstMip,bool worldOnly) {
    uint8_t header[64]{};
    if(!copyRenderMemory(base,object,header,sizeof(header)))return "unreadable texture resource";
    uint32_t fetch[6]{};for(unsigned i=0;i<6;++i)fetch[i]=u32(header+28+i*4);
    const uint32_t baseWidth=(fetch[2]&8191)+1,baseHeight=((fetch[2]>>13)&8191)+1;
    const uint32_t format=fetch[1]&63,endian=(fetch[1]>>6)&3,swizzle=fetch[3];
    if(!validAuthoredColorExtent(baseWidth,baseHeight,format==18 && ((fetch[5]>>9)&3)==1))
        return "unsupported streamed texture dimensions";
    const std::array<unsigned,4> selectors{
        (swizzle>>1)&7, (swizzle>>4)&7, (swizzle>>7)&7, (swizzle>>10)&7};
    for (unsigned selector : selectors)
        if (selector >= 6) return "unsupported texture component selector";
    const bool bc5LumaAlpha = format==49 && selectors==std::array<unsigned,4>{0,0,0,1};
    const bool remapChannels = !bc5LumaAlpha && selectors != std::array<unsigned,4>{0,1,2,3};
    const bool compressed=format==18 || format==20 || format==49,tiled=(fetch[0]&0x80000000u)!=0;
    const unsigned lastMip=(std::min)((fetch[4]>>6)&15,unsigned(std::bit_width((std::max)(baseWidth,baseHeight)))-1u);
    if(firstMip>lastMip)return "resident mip range exceeds resource";
    ColorImage image;image.width=baseWidth;image.height=baseHeight;image.authoredMips=true;
    image.firstMip=firstMip;image.mips.resize(lastMip);
    std::optional<OriginalBCTextureBuilder> original;
    if(captureOriginalBC() && (format==18 || format==20) && !remapChannels)try {
        original.emplace();
        original->texture.format=format==18?OriginalBCFormat::bc1:OriginalBCFormat::bc3;
        original->texture.width=baseWidth;original->texture.height=baseHeight;
        original->texture.faces=((fetch[5]>>9)&3)==3?6:1;
        original->texture.firstMip=firstMip;original->texture.levels.resize(lastMip+1);
    } catch(...) {original.reset();}
    if(worldOnly && original && !firstMip && !(baseWidth&3) && !(baseHeight&3)) {
        // A recovered world texture has no CPU consumer yet. Keep the original
        // blocks instead of decoding and immediately discarding all pixels.
        TextureMipLayout layout{};
        const char* error=nullptr;
        const auto faces=original->texture.faces;
        image.originalBC.value=original->fill([&](unsigned mip,unsigned face,std::span<uint8_t> output) {
            if(!face) {
                error=getTextureMipLayout(fetch,0,mip,layout);
                if(!error && layout.faces!=faces)error="streamed texture face count mismatch";
                if(error)return false;
            }
            error=readWorldTextureFace(base,layout,face,tiled,endian,output);
            return !error;
        });
        if(error)return error;
        if(image.originalBC.value) {
            image.faces=faces;image.sourceCodec=format==18?0:4;image.blocksOnly=true;
            if(!image.worldValid())return "incomplete original texture";
            result=std::move(image);
            return nullptr;
        }
        // Reservation or allocation failed before any reads. Use the original
        // decoding path without charging the optional block budget again.
        original.reset();
    }
    for(unsigned mip=firstMip;mip<=lastMip;++mip) {
        TextureMipLayout layout;
        if(const auto error=getTextureMipLayout(fetch,0,mip,layout))return error;
        const unsigned width=layout.width,height=layout.height,faces=layout.faces;
        const unsigned bw=layout.blocksWide,bh=layout.blocksHigh,bytes=layout.bytesPerBlock;
        const uint64_t sourceBytes=uint64_t(layout.faceStrideBytes)*faces;
        if(sourceBytes>32*1024*1024)return "streamed texture extent overflow";
        // The next mip's RGBA buffer can double as input for this level.
        // The decoder consumes the blocks before touching the next output.
        const size_t blockBytes = size_t(bw)*bh*bytes;
        const size_t nextBytes = size_t((std::max)(1u,width/2)) * (std::max)(1u,height/2) * 4;
        const bool reuseNext = compressed && faces == 1 && mip < lastMip && blockBytes <= nextBytes;
        std::vector<uint8_t> scratch;
        auto& storage = reuseNext ? image.mips[mip] : scratch;
        storage.resize(reuseNext ? nextBytes : blockBytes);
        std::span<uint8_t> linear(storage.data(),blockBytes);
        std::vector<uint8_t> combined;
        if (faces > 1) combined.reserve(size_t(width)*height*4*faces);
        for(unsigned face=0;face<faces;++face) {
            if(const auto error=readWorldTextureFace(base,layout,face,tiled,endian,linear))return error;
            ColorImage decoded;
            if (mip && faces == 1) decoded.pixels.swap(image.mips[mip-1]);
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
                decoded.width=width;decoded.height=height;decoded.sourceCodec=49;
                allocateBlockOutput(decoded, width, height, mip==0 && faces==1);
                if(bc5LumaAlpha)decodeBc5LumaAlpha(linear.data(), decoded.pixels.data(), width, height);
                else decodeBc5Rgba(linear.data(), decoded.pixels.data(), width, height);
            } else if(compressed) {
                // The same untiled, endian-correct bytes feed both decoders.
                if(original && !original->append(mip,linear))original.reset();
                if(const auto error=decodeColorBlocks(linear,width,height,format==18?0:4,decoded,mip==0 && faces==1))return error;
            } else {
                decoded.width=width;decoded.height=height;decoded.sourceCodec=format;
                if (face+1==faces) decoded.pixels=std::move(scratch);
                else decoded.pixels=scratch;
            }
            // The original resource's component selectors include constants0/1.
            if (remapChannels) {
                size_t i=0;
                if(decoded.pixels.size()>=16 && TextureBlockRows::supported())
                    i=TextureBlockRows::remapGroups(decoded.pixels.data(),decoded.pixels.size(),selectors);
                for(;i<decoded.pixels.size();i+=4) {
                    const std::array<uint8_t,6> channels{decoded.pixels[i],decoded.pixels[i+1],decoded.pixels[i+2],decoded.pixels[i+3],0,255};
                    for(unsigned c=0;c<4;++c) decoded.pixels[i+c]=channels[selectors[c]];
                }
            }
            image.sourceCodec=decoded.sourceCodec;
            if (faces==1) combined=std::move(decoded.pixels);
            else combined.insert(combined.end(),decoded.pixels.begin(),decoded.pixels.end());
        }
        image.faces=faces;
        if(!mip)image.pixels=std::move(combined);else image.mips[mip-1]=std::move(combined);
    }
    if(original)image.originalBC.value=original->finish();
    result=std::move(image);return nullptr;
}

const char* decodeWorldTextureImage(uint8_t* base,uint32_t object,ColorImage& result,unsigned firstMip) {
    return decodeTextureResource(base,object,result,firstMip,false);
}
const char* recoverWorldTextureImage(uint8_t* base,uint32_t object,ColorImage& result,unsigned firstMip) {
    return decodeTextureResource(base,object,result,firstMip,true);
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
    {
        std::lock_guard lock(queueMutex);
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
bool enginePreviewEnabled() { return active.load(std::memory_order_relaxed); }
bool previewMotionBlurEnabled() {
    auto value=frameMotionBlur.load(std::memory_order_acquire);
    if(value<0) {
        const int requested=graphicsSettings().motionBlur?1:0;
        if(frameMotionBlur.compare_exchange_strong(value,requested,std::memory_order_acq_rel))value=requested;
    }
    return value!=0;
}
void previewPrepareTexture(uint32_t id) {
    if (!active || !id) return;
    std::lock_guard lock(queueMutex);
    alphaColors.erase(id);
    if (auto it = textures.find(id); it != textures.end()) {
        textureBytes -= it->second->pixels.size(); textures.erase(it);bumpColorId(id);
    }
    if (auto it = colorTextures.find(id); it != colorTextures.end()) {
        colorBytes -= it->second.image->bytes(); bumpColorId(it->first);colorTextures.erase(it);
    }
}
std::shared_ptr<const ColorImage> previewUploadSeed(uint32_t id, uint32_t resource) {
    // Hold only the immutable generation. The guest may replace the top
    // levels, so expanding the entire chain here wastes work under the lock.
    std::lock_guard lock(queueMutex);
    const auto it = colorTextures.find(id);
    return it != colorTextures.end() && it->second.resource == resource ? it->second.image : nullptr;
}
std::shared_ptr<const ColorImage> previewCapturedTexture(uint32_t id,uint32_t resource) {
    std::lock_guard lock(queueMutex);
    const auto it=colorTextures.find(id);
    return it!=colorTextures.end() && it->second.resource==resource?it->second.rgba():nullptr;
}
void previewTouchTextureGeneration(uint32_t id) {
    if (!active || !id) return;
    std::lock_guard lock(queueMutex);
    bumpColorId(id);
}
void previewPublishTexture(uint32_t id,uint32_t resource,std::shared_ptr<const ColorImage> image) {
    if(!active || !id || !resource || !image || !image->valid())return;
    image=compactWorldImage(std::move(image));
    std::lock_guard lock(queueMutex);
    if(image->bytes()>colorBudget)return;
    if(auto it=colorTextures.find(id);it!=colorTextures.end()) {colorBytes-=it->second.image->bytes();bumpColorId(it->first);colorTextures.erase(it);}
    if (!makeColorCacheRoom(image->bytes())) return;
    admitColorImage(id, {image, ++colorUse, resource});
    ++colorImages;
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
            colorBytes -= it->second.image->bytes(); bumpColorId(it->first);colorTextures.erase(it);
        }
        if (!makeColorCacheRoom(color->bytes())) { ++rejectedImages; return; }
        admitColorImage(id, {color, ++colorUse});
        ++colorImages;
        if (TextureUploadTraceEnabled())
            std::printf("[EnginePreview] Copied original color texture id=%u size=%ux%u codec=%u\n",
                        id, color->width, color->height, color->sourceCodec);
        return;
    }
    std::lock_guard lock(queueMutex);
    if (textureBytes + image->pixels.size() > 32 * 1024 * 1024) { ++rejectedImages; return; }
    if (auto it = textures.find(id); it != textures.end()) textureBytes -= it->second->pixels.size();
    textureBytes += image->pixels.size(); textures[id] = image; alphaColors.erase(id);bumpColorId(id); ++images;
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
    return previewColorImageForSubtitleFont(id,nullptr);
}
std::shared_ptr<const ColorImage> previewColorImageForSubtitleFont(uint32_t id,const ColorImage* generation) noexcept {
    try {
        std::lock_guard lock(queueMutex);
        const auto found = colorTextures.find(id);
        if(found==colorTextures.end() || (generation && found->second.image.get()!=generation))return {};
        return found->second.rgba();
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
        // Original 82257450 selects DXN 0x08000171 with the L,L,L,A view.
        decodeBc5LumaAlpha(input.data(),image.pixels.data(),width,height);
    }
    result=std::move(image);return nullptr;
}
static bool submitTriangles(uint8_t* base, uint32_t indices, uint32_t triangles) {
    if (!active || worldActive) return false;
    ++observed;
    // 65535 describes a list of child requests. Original recursion reaches
    // these wrappers again; the parent must not duplicate its child meshes.
    if (triangles == 65535 || !triangles || !indices) return false;
    uint8_t attributes[160], projection[64], model[64], viewport[16];
    uint32_t matrixBase = 0, matrixIndex = 0, descriptor = 0, vbId = 0;
    auto reject = [&](unsigned reason) { ++unsupported; ++rejectionReasons[reason]; return false; };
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
                colorTexture = color->second.rgba(); color->second.hit(++colorUse);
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
    const size_t videoBytes = video ? video->luma.size() + video->chroma.size() : 0;
    auto newColorBytes = colorTexture && std::none_of(pending.begin(), pending.end(),
        [&](const auto& queued) { return queued.colorTexture == colorTexture; }) ? colorTexture->bytes() : 0;
    // World commands must not exhaust the separate UI draw allowance.
    if(liveStreaming() && !pending.empty() && (pending.size()>=livePartCommands ||
       pendingVertices+mesh.vertices.size()>guiVertexLimit || pendingVideoBytes+videoBytes>videoByteLimit ||
       pendingColorBytes+newColorBytes>guiColorByteLimit)) {
        publishPreviewPart(lock,false);newColorBytes=colorTexture?colorTexture->bytes():0;
    }
    if ((!liveStreaming() && pendingGuiDraws >= 512) || !reservePreviewCommand(lock) || pendingVertices + mesh.vertices.size() > guiVertexLimit ||
        pendingVideoBytes + videoBytes > videoByteLimit || pendingColorBytes + newColorBytes > guiColorByteLimit) {
        ++pendingCounts.guiDrops;return reject(9);
    }
    pendingVideoBytes += videoBytes;
    pendingColorBytes += newColorBytes;
    if (video) ++videoMeshes;
    if (colorTexture) ++colorMeshes;
    ++pendingGuiDraws;pendingVertices += mesh.vertices.size();pending.push_back(std::move(mesh)); ++accepted;
    return true;
}
void previewObserveTriangles(uint8_t* base, uint32_t indices, uint32_t triangles) {
    submitTriangles(base, indices, triangles);
}
// NATIVE_LAYER: screen-space depth fog (screen_fog.h). A run's first fog draw
// is captured normally and held instead of queued. Later fog draws of the run
// are absorbed before capture when the device state and vertex constants
// match the held reference. The held draw is queued when the run ends, after
// any fog draw that had to stay per object: the original stencil increment
// then keeps the pass off the pixels those draws covered.
// The pass covers the pixels that still hold their prepass depth. Geometry
// that wrote depth later keeps its own fog draw, which finds that depth.
// DARK_SCREEN_FOG=0 keeps the original per-object pass.
namespace {
struct ScreenFogPass {
    uint32_t target = 0;
    bool tracked = false, lateWriter = false, prepassAfterLate = false, snapshot = false;
    // User clip planes of the pass's prepass draws. The fog pass has no
    // geometry to clip; it is exact only when the fog draws would be clipped
    // exactly as the prepass was, so that every surviving fog fragment still
    // finds its own prepass depth.
    bool clipKnown = false, clipMixed = false;
    float clearDepth = 0;
    WorldClipPlanes clip;
    // Geometry keys (screenFogGeometryKey) of the pass's depth writes outside
    // the prepass: open addressing, zero is empty. A full set leaves the
    // pass to the per-object draws.
    bool lateFull = false;
    unsigned lateKeys = 0;
    std::array<uint64_t,1024> late{};
    void insertLate(uint64_t key) noexcept {
        if (lateFull) return;
        size_t slot = size_t(key >> 20) & (late.size() - 1);
        for (; late[slot]; slot = (slot + 1) & (late.size() - 1)) if (late[slot] == key) return;
        if (lateKeys >= late.size() / 2) { lateFull = true; return; }
        late[slot] = key;
        ++lateKeys;
    }
    bool wroteLate(uint64_t key) const noexcept {
        if (!lateKeys) return false;
        for (size_t slot = size_t(key >> 20) & (late.size() - 1); late[slot]; slot = (slot + 1) & (late.size() - 1))
            if (late[slot] == key) return true;
        return false;
    }
};
inline uint64_t screenFogDrawKey(const WorldDraw& draw) noexcept {
    return screenFogGeometryKey(draw.geometry.vertices ? draw.geometry.vertices->id : 0,
                                draw.geometry.indices ? draw.geometry.indices->id : 0,
                                draw.geometry.firstIndex, draw.geometry.indexCount);
}
struct ScreenFogState {
    const bool enabled = [] { const char* value = std::getenv("DARK_SCREEN_FOG"); return !(value && *value == '0'); }();
    // Diagnostic: DARK_SCREEN_FOG_VERIFY=1 absorbs nothing. Every fog draw
    // stays per object; the held draw, queued last, asks the renderer to
    // compare that result with the pass it would have drawn instead.
    const bool verify = [] { const char* value = std::getenv("DARK_SCREEN_FOG_VERIFY"); return value && *value == '1'; }();
    unsigned verifyStay = 0;
    std::atomic<bool> holding{false};
    std::shared_ptr<WorldDraw> held;
    ScreenFogPass* heldPass = nullptr;
    uint8_t* base = nullptr;
    DWORD owner = 0;
    ScreenFogReference reference;
    std::array<ScreenFogPass,8> passes{};
    // Passes are tracked only while fog draws keep arriving (the New York
    // levels have none): the first fog draw starts the watch, 8192 depth
    // clears without one end it and forget every pass. Until a pass's next
    // clear is observed its fog draws stay per object, as when untracked.
    bool watching = false;
    unsigned quietClears = 0;
    unsigned nextPass = 0, snapshotWanted = 0, unsupportedLogged = 0;
    uint64_t clears = 0, runs = 0, absorbed = 0, rebased = 0, perObject = 0, unsupported = 0, untracked = 0,
             lateOrder = 0, awaitingSnapshot = 0, snapshots = 0, constantDepth = 0, lateTwins = 0, lateFull = 0;
};
ScreenFogState screenFog;
void printFogEmitter();
ScreenFogPass* screenFogPass(uint32_t target, bool create) noexcept {
    auto& fog = screenFog;
    for (auto& pass : fog.passes) if (pass.target == target) return &pass;
    if (!create) return nullptr;
    auto& pass = fog.passes[fog.nextPass++ % fog.passes.size()];
    pass = {};
    pass.target = target;
    return &pass;
}
// Only a depth clear of the whole viewport starts a pass. A smaller one
// leaves cleared depth behind, which the fog pass skips like the original.
void screenFogObserveClear(const WorldClear& clear) noexcept {
    auto& fog = screenFog;
    if (!fog.enabled || !fog.watching) return;
    if (++fog.quietClears > 8192 && !fog.holding.load(std::memory_order_relaxed)) {
        fog.watching = false;
        for (auto& pass : fog.passes) pass = {};
        return;
    }
    if (!(clear.flags & 16) || !clear.targets[4]) return;
    if (clear.rectangle) {
        const auto& r = *clear.rectangle;
        const auto& v = clear.viewport;
        if (r[0] > int64_t(v[0]) || r[1] > int64_t(v[1]) || r[2] < int64_t(v[0]) + v[2] || r[3] < int64_t(v[1]) + v[3]) return;
    }
    auto* pass = screenFogPass(clear.targets[4], true);
    *pass = {};
    pass->target = clear.targets[4];
    pass->tracked = true;
    pass->clearDepth = std::clamp(clear.depth, 0.0f, 1.0f);
    if (fog.snapshotWanted) --fog.snapshotWanted;
    if ((++fog.clears & 2047) == 256)
        std::fprintf(stderr, "[ScreenFog] passes=%llu runs=%llu absorbed=%llu rebased=%llu perObject=%llu unsupported=%llu "
            "untracked=%llu lateOrder=%llu awaitingSnapshot=%llu snapshots=%llu constantDepth=%llu lateTwins=%llu lateFull=%llu\n",
            static_cast<unsigned long long>(fog.clears), static_cast<unsigned long long>(fog.runs),
            static_cast<unsigned long long>(fog.absorbed), static_cast<unsigned long long>(fog.rebased),
            static_cast<unsigned long long>(fog.perObject), static_cast<unsigned long long>(fog.unsupported),
            static_cast<unsigned long long>(fog.untracked), static_cast<unsigned long long>(fog.lateOrder),
            static_cast<unsigned long long>(fog.awaitingSnapshot), static_cast<unsigned long long>(fog.snapshots),
            static_cast<unsigned long long>(fog.constantDepth), static_cast<unsigned long long>(fog.lateTwins),
            static_cast<unsigned long long>(fog.lateFull));
    if ((fog.clears & 2047) == 256) printFogEmitter();
}
// The fog draws test depth EQUAL, so a pixel receives fog only while it still
// holds a prepass depth. The prepass writes depth with stencil ALWAYS/REPLACE;
// an EQUAL draw rewrites the stored value. Any other depth write changes the
// eligible pixels: the first one is marked to snapshot the depth target, and
// the fog pass then requires the stored depth to equal that snapshot. A
// prepass draw after it would be missing from the snapshot. Geometry written
// from then on is remembered: where it is the visible surface, only its own
// fog draw matches the stored depth.
inline void screenFogObserveDraw(WorldDraw& draw) noexcept {
    const auto* a = draw.attributes.data();
    if (!screenFog.watching || !(a[95] & 4) || ((a[95] & 2) && a[96] == 3) || !draw.targets[4] || !screenFog.enabled) return;
    auto* pass = screenFogPass(draw.targets[4], false);
    if (!pass || !pass->tracked) return;
    if ((a[94] & 0x40) && (a[120] >> 4) == 8 && (a[121] & 7) == 2) {
        if (pass->lateWriter) pass->prepassAfterLate = true;
        if (!pass->clipKnown) { pass->clip = draw.clipPlanes; pass->clipKnown = true; }
        else if (!pass->clipMixed && !screenFogSameClip(pass->clip, draw.clipPlanes)) pass->clipMixed = true;
        return;
    }
    pass->insertLate(screenFogDrawKey(draw));
    if (pass->lateWriter) return;
    pass->lateWriter = true;
    if (screenFog.snapshotWanted) {
        draw.fogDepthSnapshot = true;
        pass->snapshot = true;
        ++screenFog.snapshots;
    }
}
// The same observation for a repeat of `state` with other geometry. False:
// this draw would be its pass's first late depth writer, which may have to
// carry the depth snapshot request itself; it is captured in full instead.
inline bool screenFogObserveRepeat(const WorldDraw& state, uint64_t geometryKey) noexcept {
    const auto* a = state.attributes.data();
    if (!screenFog.watching || !(a[95] & 4) || ((a[95] & 2) && a[96] == 3) || !state.targets[4] || !screenFog.enabled) return true;
    auto* pass = screenFogPass(state.targets[4], false);
    if (!pass || !pass->tracked) return true;
    if ((a[94] & 0x40) && (a[120] >> 4) == 8 && (a[121] & 7) == 2) {
        if (pass->lateWriter) pass->prepassAfterLate = true;
        if (!pass->clipKnown) { pass->clip = state.clipPlanes; pass->clipKnown = true; }
        else if (!pass->clipMixed && !screenFogSameClip(pass->clip, state.clipPlanes)) pass->clipMixed = true;
        return true;
    }
    if (!pass->lateWriter) return false;
    pass->insertLate(geometryKey);
    return true;
}
inline DWORD currentThreadIdFast() noexcept {
    thread_local const DWORD tid = GetCurrentThreadId();
    return tid;
}
void screenFogFlush() {
    auto& fog = screenFog;
    auto draw = std::move(fog.held);
    fog.held.reset();
    fog.holding.store(false, std::memory_order_relaxed);
    if (draw && fog.verify) draw->fogVerifyStay = uint16_t((std::min)(fog.verifyStay, 65535u));
    if (draw) previewQueueCapturedWorld(fog.base, std::move(draw));
}
// Before another command is queued. A fog draw of the held run's own pass
// goes ahead of the pass; anything else ends the run.
inline void screenFogBeforeQueue(const WorldDraw* next) {
    auto& fog = screenFog;
    if (!fog.holding.load(std::memory_order_relaxed)) [[likely]] return;
    if (fog.owner != currentThreadIdFast()) return;
    if (next && next->material == WorldMaterial::post && next->targets == fog.held->targets &&
        next->viewport == fog.held->viewport && next->fragmentName == "XREngine_DepthFog") return;
    screenFogFlush();
}
// Offered every captured fog draw on the fast path. true: the caller must not
// queue it (it became the held reference, or the held run covers it).
bool screenFogTake(uint8_t* base, const EngineVertexBindingState& binding, std::shared_ptr<WorldDraw>& draw) {
    auto& fog = screenFog;
    if (!fog.enabled || draw->material != WorldMaterial::post || draw->fragmentName != "XREngine_DepthFog") return false;
    fog.watching = true;
    fog.quietClears = 0;
    if (fog.holding.load(std::memory_order_relaxed) && fog.owner == currentThreadIdFast()) {
        if (fog.held->targets == draw->targets && fog.held->viewport == draw->viewport) {
            // Reached capture although a run is held: its geometry wrote
            // depth after the prepass, or its device bytes differ from the
            // reference's. Equivalent decoded state joins the run; anything
            // else is drawn per object ahead of the pass.
            const bool late = fog.heldPass->wroteLate(screenFogDrawKey(*draw));
            if (late) ++fog.lateTwins;
            if (!late && fog.base == base && screenFogRebase(base, binding, *fog.held, *draw, fog.reference)) {
                if (!fog.verify) {
                    ++fog.absorbed; ++fog.rebased;
                    return true;
                }
            } else if (fog.verify) {
                ++fog.verifyStay;
                draw->fogVerifyStay = 1;
            }
            ++fog.perObject;
            if (screenFogConstantDepth(draw->constants)) ++fog.constantDepth;
            return false;
        }
        screenFogFlush();
    }
    auto* pass = draw->targets[4] ? screenFogPass(draw->targets[4], false) : nullptr;
    if (!pass || !pass->tracked) { ++fog.untracked; return false; }
    if (pass->prepassAfterLate) { ++fog.lateOrder; return false; }
    if (pass->lateFull) { ++fog.lateFull; return false; }
    // Late-written geometry cannot stand for the run: its own draw is needed.
    if (pass->wroteLate(screenFogDrawKey(*draw))) {
        ++fog.lateTwins; ++fog.perObject;
        if (fog.verify) draw->fogVerifyStay = 1;
        return false;
    }
    if (pass->lateWriter && !pass->snapshot) {
        // No snapshot was requested for this pass; request them from now on.
        fog.snapshotWanted = 4096;
        ++fog.awaitingSnapshot;
        return false;
    }
    int reason = pass->clipKnown && !pass->clipMixed && screenFogSameClip(pass->clip, draw->clipPlanes) ? 0 : 5;
    if (!reason) reason = screenFogReferenceFrom(base, binding, *draw, fog.reference);
    if (reason) {
        ++fog.unsupported;
        if (fog.unsupportedLogged < 8) {
            ++fog.unsupportedLogged;
            const auto* a = draw->attributes.data();
            std::fprintf(stderr, "[ScreenFogUnsupported] reason=%d flags=%02X%02X%02X%02X depth=%u stencil=%02X%02X clip=%08X "
                "modes=%u,%u matrices=%u,%u fragmentFlags=%u viewport=%ux%u\n", reason, a[92], a[93], a[94], a[95], unsigned(a[96]),
                a[120], a[121], draw->clipPlanes.control, unsigned(draw->options.modes[0]), unsigned(draw->options.modes[1]),
                unsigned(draw->options.matrices[0]), unsigned(draw->options.matrices[1]), draw->fragmentFlags,
                draw->viewport[2], draw->viewport[3]);
        }
        return false;
    }
    if (pass->lateWriter) fog.snapshotWanted = 4096;
    draw->screenFog = uint8_t((pass->lateWriter ? 2 : 1) | (fog.verify ? 4 : 0));
    fog.verifyStay = 0;
    draw->fogClearDepth = pass->clearDepth;
    fog.base = base;
    fog.owner = currentThreadIdFast();
    fog.heldPass = pass;
    fog.held = std::move(draw);
    fog.holding.store(true, std::memory_order_relaxed);
    ++fog.runs;
    return true;
}
}
// DARK_RECORD_PROBE=1 (diagnostic): how the game's queued records are shaped
// and how often two consecutive captured elements of one record differ in
// nothing but their geometry. With it every multi-element record runs through
// the native element loop, also in levels without fog.
namespace {
const bool recordProbe = recordRepeatMode == 2 || [] { const char* value = std::getenv("DARK_RECORD_PROBE"); return value && *value == '1'; }();
struct RecordProbe {
    uint64_t serial = 0, previousSerial = 0;
    uint64_t single = 0, otherShape = 0, multi = 0, multiElements = 0;
    std::array<uint64_t,8> lengths{}; // 2, 3-4, 5-8, 9-16, 17-32, 33-64, 65-256, more
    uint64_t captures = 0, pairs = 0, identical = 0, sameFormats = 0;
    // The prediction "nothing but the geometry changed" (recordElementUnchanged) against the comparison.
    uint64_t predictedIdentical = 0, predictedDifferent = 0, missed = 0, previousPrepares = 0;
    std::array<std::pair<const char*,uint64_t>,24> differences{};
    std::unique_ptr<WorldDraw> previous;
    std::array<uint8_t,16> previousFormats{};
};
RecordProbe recordProbeState;
void printRecordProbe() {
    const auto& p = recordProbeState;
    std::fprintf(stderr, "[RecordProbe] records: single=%llu otherShape=%llu multi=%llu multiElements=%llu lengths 2=%llu 3-4=%llu 5-8=%llu "
        "9-16=%llu 17-32=%llu 33-64=%llu 65-256=%llu more=%llu | captures=%llu pairs=%llu identical=%llu sameFormats=%llu "
        "predictedIdentical=%llu predictedDifferent=%llu missed=%llu differences:",
        static_cast<unsigned long long>(p.single), static_cast<unsigned long long>(p.otherShape),
        static_cast<unsigned long long>(p.multi), static_cast<unsigned long long>(p.multiElements),
        static_cast<unsigned long long>(p.lengths[0]), static_cast<unsigned long long>(p.lengths[1]),
        static_cast<unsigned long long>(p.lengths[2]), static_cast<unsigned long long>(p.lengths[3]),
        static_cast<unsigned long long>(p.lengths[4]), static_cast<unsigned long long>(p.lengths[5]),
        static_cast<unsigned long long>(p.lengths[6]), static_cast<unsigned long long>(p.lengths[7]),
        static_cast<unsigned long long>(p.captures), static_cast<unsigned long long>(p.pairs),
        static_cast<unsigned long long>(p.identical), static_cast<unsigned long long>(p.sameFormats),
        static_cast<unsigned long long>(p.predictedIdentical), static_cast<unsigned long long>(p.predictedDifferent),
        static_cast<unsigned long long>(p.missed));
    for (const auto& [name, count] : p.differences) if (count) std::fprintf(stderr, " %s=%llu", name, static_cast<unsigned long long>(count));
    std::fputc('\n', stderr);
}
bool recordElementUnchanged() noexcept;
// A draw captured on the fast path, before it is queued (its images are not attached yet).
void probeCapturedDraw(const WorldDraw& draw) {
    auto& p = recordProbeState;
    ++p.captures;
    try {
        const auto prepares = engineVertexProgramPrepares();
        if (!p.previous) p.previous = std::make_unique<WorldDraw>();
        else if (p.previousSerial == p.serial && draw.geometry.vertices) {
            ++p.pairs;
            if (p.previousFormats == draw.geometry.vertices->formats) ++p.sameFormats;
            p.previous->geometry = draw.geometry;
            const char* field = nullptr;
            const bool identical = sameCapturedWorldDraw(*p.previous, draw, field);
            const bool predicted = recordElementUnchanged() && prepares == p.previousPrepares;
            if (identical) ++p.identical;
            else for (auto& [name, count] : p.differences) if (!count || name == field) { name = field ? field : "?"; ++count; break; }
            if (predicted) ++(identical ? p.predictedIdentical : p.predictedDifferent);
            else if (identical) ++p.missed;
        }
        *p.previous = draw;
        p.previousSerial = p.serial;
        p.previousPrepares = prepares;
        if (draw.geometry.vertices) p.previousFormats = draw.geometry.vertices->formats;
    } catch (...) {}
}
}
// NATIVE_LAYER: fog records decided at the game's own emitter (native_layer.h).
// DARK_FOG_EMITTER=0 executes every element as before; 2 executes them all
// and compares each prediction with the decision made at the draw. Otherwise
// a predicted element is not executed, except one in 64, which is executed
// and compared: a single disagreement ends the skipping for the session.
namespace {
struct FogEmitter {
    const int mode = [] {
        const char* value = std::getenv("DARK_FOG_EMITTER");
        return value && *value == '0' ? 0 : value && *value == '2' ? 2 : 1;
    }();
    bool failed = false;
    unsigned audit = 0;
    // The record being executed (fog owner thread only).
    bool executing = false, covered = false, late = false, predicted = false, armed = false, observed = false, absorbed = false;
    // The element being executed by the native loop: nothing was waiting to
    // be applied when the game began to prepare it (82249488: attribute dirty
    // word beyond 0x1800, constants, clip planes).
    bool elementActive = false, elementClean = false;
    // This record may skip fog elements (the fog conditions held when it began).
    bool fogActive = false;
    uint64_t recordSerial = 0; // Records the native loop has begun.
    uint64_t coveredRun = 0;
    DWORD thread = 0;
    uint8_t* base = nullptr;
    uint64_t records = 0, elements = 0, skipped = 0, executed = 0, lateTwins = 0, compared = 0, agreed = 0, noDraw = 0,
             mismatches = 0, otherRecords = 0;
    std::array<ScreenFogQueuedElement,4096> chain{};
};
FogEmitter fogEmitter;
void printFogEmitter() {
    const auto& e = fogEmitter;
    if (!e.records && !e.otherRecords) return;
    std::fprintf(stderr, "[ScreenFogEmitter] mode=%d active=%d records=%llu otherRecords=%llu elements=%llu skipped=%llu executed=%llu "
        "lateTwins=%llu compared=%llu agreed=%llu noDraw=%llu mismatches=%llu\n",
        e.mode, int(!e.failed), static_cast<unsigned long long>(e.records), static_cast<unsigned long long>(e.otherRecords),
        static_cast<unsigned long long>(e.elements), static_cast<unsigned long long>(e.skipped),
        static_cast<unsigned long long>(e.executed), static_cast<unsigned long long>(e.lateTwins),
        static_cast<unsigned long long>(e.compared), static_cast<unsigned long long>(e.agreed),
        static_cast<unsigned long long>(e.noDraw), static_cast<unsigned long long>(e.mismatches));
}
}
bool screenFogEmitterBegin(uint8_t* base, uint32_t record, const ScreenFogQueuedElement*& elements, size_t& count) noexcept {
    auto& fog = screenFog;
    auto& emitter = fogEmitter;
    // Fog elements are decided here only while fog draws keep arriving (the
    // New York levels have none). A run usually begins inside a record: its
    // first element is captured and held, the next one is absorbed, the rest
    // are predicted. Repeats use the same loop in every level.
    const bool fogWanted = emitter.mode && !emitter.failed && !fog.verify && fog.watching;
    if (recordProbe) [[unlikely]] ++recordProbeState.serial;
    else if (!fogWanted && recordRepeatMode != 1) return false;
    if (nativeLayerMode() != NativeLayerMode::on) return false;
    const DWORD thread = currentThreadIdFast();
    if (emitter.thread != thread) {
        // One thread executes the game's render queue. Another one would share the scratch chain below.
        if (emitter.thread) return false;
        emitter.thread = thread;
    }
    // A record executed from inside another one would overwrite the scratch chain.
    if (emitter.executing) return false;
    if (!screenFogQueuedElements(base, record, emitter.chain.data(), emitter.chain.size(), count) || count < 2) {
        ++emitter.otherRecords;
        if (recordProbe) ++(count == 1 ? recordProbeState.single : recordProbeState.otherShape);
        return false;
    }
    if (recordProbe) {
        auto& p = recordProbeState;
        ++p.multi; p.multiElements += count;
        ++p.lengths[count <= 2 ? 0 : count <= 4 ? 1 : count <= 8 ? 2 : count <= 16 ? 3 : count <= 32 ? 4 : count <= 64 ? 5 : count <= 256 ? 6 : 7];
    }
    emitter.executing = true;
    emitter.fogActive = fogWanted;
    ++emitter.recordSerial;
    ++emitter.records;
    emitter.elements += count;
    emitter.covered = false;
    emitter.base = base;
    elements = emitter.chain.data();
    return true;
}
void screenFogEmitterEnd() noexcept { fogEmitter.executing = false; }
bool screenFogEmitterSkip(const ScreenFogQueuedElement& element) noexcept {
    auto& fog = screenFog;
    auto& emitter = fogEmitter;
    const bool held = fog.holding.load(std::memory_order_relaxed) && fog.owner == emitter.thread && fog.base == emitter.base;
    // Geometry that wrote depth after the prepass keeps its own fog draw; its
    // decision says nothing about the record's state.
    emitter.late = held && fog.heldPass->wroteLate(screenFogGeometryKey(element.vertices, element.indices, element.first,
                                                                          uint32_t(element.triangles) * 3));
    emitter.predicted = emitter.fogActive && emitter.covered && held && fog.runs == emitter.coveredRun && !emitter.late && !emitter.failed;
    if (emitter.late) ++emitter.lateTwins;
    if (emitter.predicted && emitter.mode == 1 && (++emitter.audit & 63)) {
        ++emitter.skipped; ++fog.absorbed;
        return true;
    }
    emitter.armed = true; emitter.observed = false; emitter.absorbed = false;
    const uint8_t* guest = emitter.base;
    emitter.elementClean = !(nativeGuest32(guest, context + 340) & ~0x1800u) && !nativeGuest32(guest, context + 8228) &&
                           !nativeGuest32(guest, context + 8344);
    // What the game applies for this element is not in an earlier element's capture.
    if (!emitter.elementClean) repeatAnchor.valid = false;
    emitter.elementActive = true;
    return false;
}
namespace {
// Fog owner thread, inside the indexed draw of an element the native loop is
// executing: the game applied nothing for this element before the draw.
bool recordElementUnchanged() noexcept {
    const auto& emitter = fogEmitter;
    return emitter.elementActive && emitter.elementClean && emitter.thread == currentThreadIdFast();
}
}
void screenFogEmitterObserved(bool absorbed) noexcept {
    auto& emitter = fogEmitter;
    if (!emitter.armed) [[likely]] return;
    if (emitter.thread != currentThreadIdFast()) return;
    emitter.observed = true; emitter.absorbed = absorbed;
}
void screenFogEmitterExecuted() noexcept {
    auto& fog = screenFog;
    auto& emitter = fogEmitter;
    emitter.armed = false;
    emitter.elementActive = false;
    ++emitter.executed;
    if (emitter.predicted) {
        ++emitter.compared;
        if (!emitter.observed) ++emitter.noDraw; // The game issued no draw: nothing to absorb or to show.
        else if (emitter.absorbed) ++emitter.agreed;
        else {
            if (++emitter.mismatches <= 16)
                std::fprintf(stderr, "[ScreenFogEmitter] MISMATCH: an element predicted to join the held run was not absorbed at its draw\n");
            if (emitter.mode == 1 && !emitter.failed) {
                emitter.failed = true;
                std::fprintf(stderr, "[ScreenFogEmitter] prediction disagreed with the draw; every fog element is executed again\n");
            }
        }
    }
    if (emitter.late || !emitter.observed) return;
    emitter.covered = emitter.absorbed && fog.holding.load(std::memory_order_relaxed) && fog.owner == emitter.thread;
    emitter.coveredRun = fog.runs;
}
bool screenFogAbsorb(uint8_t* base, uint32_t vertices, uint32_t indices, uint32_t first, uint32_t count) noexcept {
    auto& fog = screenFog;
    if (!fog.holding.load(std::memory_order_relaxed)) [[likely]] return false;
    if (fog.verify) return false;
    if (fog.base != base || fog.owner != currentThreadIdFast() || !screenFogRawMatches(base, fog.reference)) return false;
    if (fog.heldPass->wroteLate(screenFogGeometryKey(vertices, indices, first, count))) return false;
    EngineVertexBindingState binding;
    if (currentEngineVertexBindingFast(base, binding) != NativeLayerResult::ok ||
        !screenFogMatches(base, binding, fog.reference)) return false;
    ++fog.absorbed;
    return true;
}
static void queueCapturedWorldInto(uint8_t* base,std::shared_ptr<WorldDraw> draw);
static void queueCapturedWorldLocked(uint8_t* base,std::shared_ptr<WorldDraw> draw,std::unique_lock<std::mutex>& lock);
template<class Geometry>
static void previewObserveWorldInto(uint8_t* base,Geometry&& geometry) {
    EngineCpuScope profile(EnginePhase::snapshot);
    if (!active) return;
    if(!worldActive.load(std::memory_order_relaxed))worldActive.store(true,std::memory_order_relaxed);
    try {
        auto draw=captureWorldDraw(base,std::forward<Geometry>(geometry));
        if(!draw)return;
        queueCapturedWorldInto(base,std::move(draw));
    } catch (...) {}
}
void previewQueueCapturedWorld(uint8_t* base,std::shared_ptr<WorldDraw> draw) {
    EngineCpuScope profile(EnginePhase::snapshot);
    if (!active) return;
    if(!worldActive.load(std::memory_order_relaxed))worldActive.store(true,std::memory_order_relaxed);
    try {
        // Retain images and preserve queue order before observation returns.
        // Another resource worker may replace a texture immediately afterward.
        queueCapturedWorldInto(base,std::move(draw));
    } catch (...) {}
}
__attribute__((hot)) static void queueCapturedWorldInto(uint8_t* base,std::shared_ptr<WorldDraw> draw) {
    screenFogBeforeQueue(draw.get());
    std::unique_lock<std::mutex> lock(queueMutex);
    // Before anything reads the geometry: its owner must be known to be held.
    if(draw->geometry.pinEpoch!=framePinEpoch && !admitUnownedGeometry(*draw)) [[unlikely]] return;
    screenFogObserveDraw(*draw);
    queueCapturedWorldLocked(base,std::move(draw),lock);
}
__attribute__((hot)) static void queueCapturedWorldLocked(uint8_t* base,std::shared_ptr<WorldDraw> draw,std::unique_lock<std::mutex>& lock) {
    {
        ++pendingCounts.worldDraws;
        // Draws retain shared immutable buffers. Count each retained resource
        // once, not once per depth/light/fog/material pass. UI vertices are
        // copied per mesh and use a separate budget.
        size_t additionalVertices=0,additionalBytes=0;
        // The captured draw owns these resources through
        // publication. Accounting needs identities, not extra shared_ptr copies
        // that contend with resource releases on the render thread.
        const std::array resources{draw->geometry.vertices.get(),draw->geometry.indices.get()};
        const bool sameGeom = resources[1] == resources[0];
        const size_t maxAddVertices = resources[0]->vertexCount + (sameGeom ? 0 : resources[1]->vertexCount);
        const size_t maxAddBytes = resources[0]->bytes() + (sameGeom ? 0 : resources[1]->bytes());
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
        const bool streaming = liveStreaming();
        // Publishing a part releases queueMutex for a moment. Hold this
        // epoch's owners across it; if another thread ended the epoch in that
        // moment, the draw's references move to the new epoch's set below.
        std::shared_ptr<FramePins> pinsBeforePublish;
        uint32_t unownedImages=0;
        auto publishPart=[&] {
            if(!pinsBeforePublish)pinsBeforePublish=framePins;
            publishPreviewPart(lock,false);
        };
        bool geometryMeasured = false;
        if(streaming || pendingWorldVertices+maxAddVertices>worldVertexLimit ||
           pendingGeometryBytes+maxAddBytes>worldGeometryByteLimit) {
            measureGeometry();
            geometryMeasured = true;
            if(streaming && !pending.empty() && (pending.size()>=livePartCommands ||
               pendingWorldVertices+additionalVertices>worldVertexLimit ||
               pendingGeometryBytes+additionalBytes>worldGeometryByteLimit)) {
                publishPart();measureGeometry();
            }
        }
        // As reservePreviewCommand(), publishing through publishPart().
        if(liveStreaming() && pending.size()>=livePartCommands)publishPart();
        if (pending.size()>=4096 ||
            (geometryMeasured && (pendingWorldVertices+additionalVertices>worldVertexLimit ||
                                  pendingGeometryBytes+additionalBytes>worldGeometryByteLimit))) {
            if(pending.size()>=4096)++pendingCounts.commandDrops;else ++pendingCounts.vertexDrops;
            const auto dropped=pending.size()>=4096?++worldCommandBudgetDrops:++worldVertexBudgetDrops;
            if(dropped<=8)std::fprintf(stderr,"[EngineWorldQueueDrop] frame=%llu program=%s commands=%zu uniqueVertices=%zu uniqueGeometry=%zu uniqueBytes=%zu additionalVertices=%zu\n",
                frames.load()+1,draw->fragmentName.c_str(),pending.size(),pendingWorldVertices,pendingGeometry.size(),pendingGeometryBytes,additionalVertices);
            return;
        }
        std::array<const ColorImage*,16> images{};
        size_t imageCount=0;
        size_t maxAddImageBytes=0;
        auto recordImage=[&](const ColorImage* image) noexcept {
            for(size_t i=0;i<imageCount;++i)if(images[i]==image)return;
            images[imageCount++]=image;
            // The exact streaming budget counts each new image once below;
            // do not rescan its mip chain for an unused maximum on every pass.
            if(!streaming)maxAddImageBytes+=image->bytes();
        };
        uint32_t unresolvedSlots=0;
        SampledTextureGenerations sampledTextures;
        for (uint32_t slots=draw->textureMask;slots;slots&=slots-1) {
            const unsigned s=std::countr_zero(slots);
            if(!draw->textureObjects[s].object)continue;
            const auto id=draw->textureIds[s];
            if(!id) {unresolvedSlots|=(1u<<s);continue;}
            // NATIVE_LAYER: memoized map lookup and immutable image fields.
            auto& memo=colorLookupMemo[id&(colorLookupMemo.size()-1)];
            const auto generation=colorIdGenerations[id];
            sampledTextures.sample(s,generation);
            if(memo.id!=id || memo.generation!=generation) {
                const auto it=colorTextures.find(id);
                memo.id=id;memo.generation=generation;
                memo.entry=it==colorTextures.end()?nullptr:&it->second;
                if(memo.entry) {
                    const auto& image=*memo.entry->image;
                    memo.resource=memo.entry->resource;memo.width=image.width;memo.height=image.height;
                    memo.faces=image.faces;memo.firstMip=image.firstMip;
                }
            }
            if(!memo.entry) {unresolvedSlots|=(1u<<s);continue;}
            const auto& texture=draw->textureObjects[s];const auto& sampler=draw->samplers[s];
            if(memo.resource && (memo.resource!=texture.object ||
               memo.width!=texture.width || memo.height!=texture.height ||
               memo.faces!=texture.faces)) {unresolvedSlots|=(1u<<s);continue;}
            const auto required=(std::max)(texture.firstMip,sampler.lodValid?unsigned(sampler.minLevel):0u);
            if(memo.firstMip>required) {unresolvedSlots|=(1u<<s);continue;}
            memo.entry->hit(++colorUse);
            if(drawReferencesOwned) [[unlikely]] draw->textures[s]=memo.entry->image;
            else {
                // One owner per image and epoch instead of a reference count
                // per draw and slot. The owner is in place before anything
                // below can replace or evict the cache entry.
                if(memo.entry->pinEpoch!=framePinEpoch) {
                    framePins->images.push_back(memo.entry->image);memo.entry->pinEpoch=framePinEpoch;
                }
                draw->textures[s]=unownedReference(memo.entry->image.get());unownedImages|=1u<<s;
            }
            recordImage(memo.entry->image.get());
        }
        uint32_t recoveredSlots = 0;
        for (uint32_t slots=unresolvedSlots;slots;slots&=slots-1) {
            const unsigned s=std::countr_zero(slots);
            if(auto it=textures.find(draw->textureIds[s]);draw->textureIds[s] && it!=textures.end()) {
                auto& cached=alphaColors[draw->textureIds[s]];
                if(cached) {draw->textures[s]=cached;recordImage(cached.get());continue;}
                auto color=std::make_shared<ColorImage>();color->width=it->second->width;color->height=it->second->height;
                color->sourceCodec=2;color->pixels.resize(it->second->pixels.size()*4);
                for(size_t i=0;i<it->second->pixels.size();++i) {
                    color->pixels[i*4]=color->pixels[i*4+1]=color->pixels[i*4+2]=255;color->pixels[i*4+3]=it->second->pixels[i];
                }
                cached=color;draw->textures[s]=std::move(color);
                recordImage(draw->textures[s].get());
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
                    // Two samplers can miss before either has populated the cache.
                    // Share only a successful decode from this locked draw, after
                    // each slot has independently passed the CPU recovery rules.
                    const auto id = draw->textureIds[s];
                    for (auto prior = recoveredSlots; prior && id;) {
                        const auto other = std::bit_width(prior) - 1;
                        prior &= ~(1u << other);
                        if (draw->textureIds[other] != id) continue;
                        if (draw->textureObjects[other] == draw->textureObjects[s]) {
                            draw->textures[s] = draw->textures[other];
                            const auto it = colorTextures.find(id);
                            if (it != colorTextures.end() && it->second.image == draw->textures[s])
                                it->second.hit(++colorUse);
                        }
                        break; // A different binding for this ID supersedes earlier ones.
                    }
                    if (draw->textures[s]) continue; // The earlier slot already charged it.
                    auto decoded=std::make_shared<ColorImage>();
                    if(!recoverWorldTextureImage(base,draw->textureObjects[s].object,*decoded,draw->textureObjects[s].firstMip)) {
                        // Original82256008 fills video storage directly with
                        // decoder V,U bytes, without the initial upload's
                        // temporary pair swap. Fetch10 endian/selector decoding
                        // already exposes the shader's logical U,U,U,V view.
                        if(auto old=colorTextures.find(draw->textureIds[s]);old!=colorTextures.end()) {
                            colorBytes-=old->second.image->bytes();bumpColorId(old->first);colorTextures.erase(old);
                        }
                        auto stored=compactWorldImage(std::move(decoded));
                        if (makeColorCacheRoom(stored->bytes())) {
                            const auto frame=frames.load(std::memory_order_relaxed)+1;
                            CachedColor entry{stored, ++colorUse, draw->textureObjects[s].object};
                            if (colorDemandHistory.repeated(frame,id)) entry.reuse.hit(frame);
                            admitColorImage(id, std::move(entry));
                        }
                        draw->textures[s]=stored;++colorImages;
                        recoveredSlots |= 1u << s;
                        recordImage(stored.get());
                        if (TextureUploadTraceEnabled())
                            std::fprintf(stderr,"[EngineStreamedTexture] owned id=%u size=%ux%u format=%u\n",draw->textureIds[s],stored->width,stored->height,draw->textureObjects[s].format);
                    }
                }
            }
        }
        FrameResourceCharge imageCharge(pendingWorldImages,images,imageCount);
        const bool measureImages=streaming || pendingWorldImageBytes+maxAddImageBytes>worldImageByteLimit;
        if(measureImages) {
            size_t additionalImageBytes=imageCharge.measure();
            if(streaming && !pending.empty() && pendingWorldImageBytes+additionalImageBytes>worldImageByteLimit) {
                publishPart();measureGeometry();geometryMeasured=true;
                additionalImageBytes=imageCharge.measure();
            }
            if(geometryMeasured && (pendingWorldVertices+additionalVertices>worldVertexLimit ||
               pendingGeometryBytes+additionalBytes>worldGeometryByteLimit)) {
                ++pendingCounts.vertexDrops;++worldVertexBudgetDrops;return;
            }
            if(pendingWorldImageBytes+additionalImageBytes>worldImageByteLimit) {
                ++pendingCounts.imageDrops;++worldImageBudgetDrops;return;
            }
        }
        if(pendingGeometry.insert(resources[0])) {
            pendingGeometryBytes+=resources[0]->bytes();
            pendingWorldVertices+=resources[0]->vertexCount;
        }
        if(!sameGeom && pendingGeometry.insert(resources[1])) {
            pendingGeometryBytes+=resources[1]->bytes();
            pendingWorldVertices+=resources[1]->vertexCount;
        }
        if(measureImages) {
            imageCharge.commit(pendingWorldImageBytes);
        } else {
            for(size_t i=0;i<imageCount;++i) {
                if(pendingWorldImages.insert(images[i]))
                    pendingWorldImageBytes+=images[i]->bytes();
            }
        }
        if(pinsBeforePublish && pinsBeforePublish!=framePins) [[unlikely]] {
            // The epoch ended while this draw waited to be queued. What it
            // refers to is alive (pinsBeforePublish, or the cache's pins that
            // joined it); the epoch it is queued into must own it as well.
            if(draw->geometry.pinEpoch)repinGeometry(*draw);
            for(uint32_t slots=unownedImages;slots;slots&=slots-1)
                framePins->images.push_back(ownerOf(draw->textures[std::countr_zero(slots)]));
            ++stalePinRepins;
        }
        // Later elements of the same record may repeat this draw; never a
        // fog draw (each one is offered to screenFogTake) or one that carries
        // fog requests of its own.
        const bool repeatable=!draw->screenFog && !draw->fogDepthSnapshot && !draw->fogVerifyStay &&
                              draw->fragmentName!="XREngine_DepthFog";
        auto& command=pending.emplace_back();command.promptContext=draw->promptContext; // NATIVE_LAYER: in place
        command.world=std::move(draw);
        lastQueuedWorld=repeatable?QueuedWorld{pendingPartSerial,pending.size()-1,command.world.get(),framePinEpoch,sampledTextures}:QueuedWorld{};
        ++worldQueued;
    }
}
// The command and its sampled images must still be current (queueMutex held).
static bool repeatAnchorPending() noexcept {
    const auto& anchor=repeatAnchor;
    return anchor.part==pendingPartSerial && anchor.index<pending.size() && pending[anchor.index].world.get()==anchor.draw &&
           anchor.epoch==framePinEpoch && anchor.textures.current(anchor.draw->textureIds,colorIdGenerations);
}
// Queue `geometry` as a repeat of repeatAnchor. False, with nothing changed,
// whenever the ordinary path has a decision to make instead: the anchor's
// part was published, a budget is reached, or the fog pass needs this draw's
// own flags.
namespace {
const int fastRepeatEmitterMode = [] {
    const char* value = std::getenv("DARK_FAST_REPEAT_EMITTER");
    int mode = (value && *value) ? std::atoi(value) : 1;
    if (mode < 0 || mode > 2) mode = 1;
    std::fprintf(stderr, "[FastRepeatEmitter] mode=%d (0=off, 1=batch, 2=check)\n", mode);
    return mode;
}();
struct FastRepeatEmitterCounts {
    uint64_t batches = 0, batched = 0, checked = 0, mismatches = 0;
};
FastRepeatEmitterCounts fastRepeatEmitterCounts;
struct FastRepeatCheckOutcome {
    bool valid = false;
    bool queued = false;
    const StoredGeometry* vertices = nullptr;
    const StoredGeometry* indices = nullptr;
    uint32_t firstIndex = 0;
    uint32_t indexCount = 0;
};
thread_local FastRepeatCheckOutcome lastRepeatCheckOutcome{};
inline void writeNativeGuest32(uint8_t* base, uint32_t address, uint32_t value) noexcept {
    const uint32_t be = _byteswap_ulong(value);
    std::memcpy(base + address, &be, 4);
}
}
static bool queueRepeatedWorld(StoredDraw& geometry) {
    if(!active)return false;
    try {
        screenFogBeforeQueue(nullptr); // A repeat is never a fog draw: it ends a held run.
        std::unique_lock<std::mutex> lock(queueMutex);
        if(!repeatAnchorPending() || !geometry || (geometry.pinEpoch && geometry.pinEpoch!=framePinEpoch))return false;
        if((liveStreaming() && pending.size()>=livePartCommands) || pending.size()>=4096)return false;
        const std::array resources{geometry.vertices.get(),geometry.indices.get()};
        size_t additionalVertices=0,additionalBytes=0;
        for(size_t i=0;i<resources.size();++i) {
            if(i && resources[i]==resources[0])continue;
            if(!pendingGeometry.contains(resources[i])) {
                additionalVertices+=resources[i]->vertexCount;additionalBytes+=resources[i]->bytes();
            }
        }
        if(pendingWorldVertices+additionalVertices>worldVertexLimit || pendingGeometryBytes+additionalBytes>worldGeometryByteLimit)return false;
        const WorldDraw& state=*repeatAnchor.draw;
        if(!screenFogObserveRepeat(state,screenFogGeometryKey(resources[0]->id,resources[1]->id,geometry.firstIndex,geometry.indexCount)))
            return false;
        auto& command=pending.emplace_back();
        command.promptContext=state.promptContext;command.world=unownedReference(repeatAnchor.draw);
        for(size_t i=0;i<resources.size();++i) {
            if(i && resources[i]==resources[0])continue;
            if(pendingGeometry.insert(resources[i])) {
                pendingGeometryBytes+=resources[i]->bytes();pendingWorldVertices+=resources[i]->vertexCount;
            }
        }
        if (lastRepeatCheckOutcome.valid) {
            lastRepeatCheckOutcome.queued = true;
            lastRepeatCheckOutcome.vertices = resources[0];
            lastRepeatCheckOutcome.indices = resources[1];
            lastRepeatCheckOutcome.firstIndex = geometry.firstIndex;
            lastRepeatCheckOutcome.indexCount = geometry.indexCount;
        }
        command.repeat={std::move(geometry.vertices),std::move(geometry.indices),geometry.firstIndex,geometry.indexCount,geometry.pinEpoch};
        ++pendingCounts.worldDraws;++worldQueued;
        return true;
    } catch(...) {return false;}
}
size_t screenFogEmitterTryRepeatBatch(uint8_t* base, const ScreenFogQueuedElement* elements, size_t remaining,
                                      FastRepeatCheckState& checkState) noexcept {
    checkState.active = false;
    lastRepeatCheckOutcome.valid = false;
    if (!fastRepeatEmitterMode || !active || !remaining || !elements ||
        nativeLayerMode() != NativeLayerMode::on || recordProbe ||
        !fogEmitter.executing || fogEmitter.thread != currentThreadIdFast())
        return 0;
    if (screenFog.holding.load(std::memory_order_relaxed)) return 0;
    if (recordRepeatCounts.failed || !repeatAnchor.valid ||
        repeatAnchor.record != fogEmitter.recordSerial ||
        repeatAnchor.prepares != engineVertexProgramPrepares() ||
        !fogEmitter.elementClean)
        return 0;
    const uint32_t boundVertex = nativeGuest32(base, context + 16532);
    const uint32_t pendingPrepare = nativeGuest32(base, context + 16512);
    const uint32_t device = nativeGuest32(base, context + 15748);
    if (!boundVertex || pendingPrepare || !device || uint64_t(device) + 12432 > 0x100000000ull)
        return 0;
    if (!elements[0].vertices || elements[0].vertices != boundVertex || !elements[0].indices || !elements[0].triangles)
        return 0;
    if (!nativeGuestRange(context + 17180, 4) || !nativeGuestRange(device + 12428, 4))
        return 0;
    const unsigned tillAudit = 63u - (recordRepeatCounts.audit & 63u);
    if (!tillAudit) return 0;
    const size_t maxElements = (std::min)(remaining, (std::min)(size_t(tillAudit), size_t(64)));
    if (fastRepeatEmitterMode == 2) {
        StoredGeometryCache::FastBatchInput in{elements[0].vertices, elements[0].indices,
                                              elements[0].first, uint32_t(elements[0].triangles) * 3u};
        StoredGeometryCache::FastBatchOutput out;
        if (storedGeometryCache().drawFastBatch(base, boundVertex, &in, 1, &out) != 1) return 0;
        checkState.active = true;
        checkState.expectedBoundIB = out.boundIndexBuffer;
        checkState.device = device;
        checkState.vertices = out.vertices;
        checkState.indices = out.indices;
        checkState.firstIndex = out.firstIndex;
        checkState.indexCount = out.indexCount;
        lastRepeatCheckOutcome.valid = true;
        lastRepeatCheckOutcome.queued = false;
        return 0;
    }
    size_t scan = 1;
    while (scan < maxElements && elements[scan].vertices == boundVertex &&
           elements[scan].indices && elements[scan].triangles) {
        ++scan;
    }
    std::array<StoredGeometryCache::FastBatchInput, 64> inputs;
    std::array<StoredGeometryCache::FastBatchOutput, 64> outputs;
    for (size_t j = 0; j < scan; ++j) {
        inputs[j] = {elements[j].vertices, elements[j].indices, elements[j].first,
                     uint32_t(elements[j].triangles) * 3u};
    }
    const size_t verified = storedGeometryCache().drawFastBatch(base, boundVertex, inputs.data(), scan, outputs.data());
    if (!verified) return 0;
    size_t queued = 0;
    uint32_t lastBoundIB = 0;
    try {
        std::lock_guard<std::mutex> lock(queueMutex);
        if (!active || !repeatAnchorPending()) return 0;
        const WorldDraw& state = *repeatAnchor.draw;
        if (state.material == WorldMaterial::post && state.fragmentName == "XREngine_DepthFog") return 0;
        const size_t maxQueue = liveStreaming() ? livePartCommands : size_t(4096);
        const size_t availQueue = pending.size() < maxQueue ? (maxQueue - pending.size()) : 0;
        const size_t maxProcess = (std::min)(verified, availQueue);
        if (!maxProcess) return 0;
        const auto* firstV = outputs[0].vertices;
        if (!firstV || (outputs[0].pinEpoch && outputs[0].pinEpoch != framePinEpoch)) return 0;
        bool vInserted = pendingGeometry.contains(firstV);
        const size_t vExtraVerts = vInserted ? 0 : firstV->vertexCount;
        const size_t vExtraBytes = vInserted ? 0 : firstV->bytes();
        if (pendingWorldVertices + vExtraVerts > worldVertexLimit ||
            pendingGeometryBytes + vExtraBytes > worldGeometryByteLimit) return 0;
        if (pending.capacity() < pending.size() + maxProcess) pending.reserve(pending.size() + maxProcess);
        const auto* stateAttr = state.attributes.data();
        const bool needFogObserve = screenFog.watching && (stateAttr[95] & 4) &&
                                    !((stateAttr[95] & 2) && stateAttr[96] == 3) && state.targets[4] && screenFog.enabled;
        const auto* unownedWorld = repeatAnchor.draw;
        const StoredGeometry* prevTrackedI = nullptr;
        for (; queued < maxProcess; ++queued) {
            const auto& item = outputs[queued];
            const auto* iPtr = item.indices;
            if (!iPtr) break;
            const bool iAlreadyTracked = (iPtr == firstV) ? vInserted : (iPtr == prevTrackedI || pendingGeometry.contains(iPtr));
            size_t additionalVertices = vInserted ? 0 : vExtraVerts;
            size_t additionalBytes = vInserted ? 0 : vExtraBytes;
            bool needInsertI = false;
            if (!iAlreadyTracked && iPtr != firstV) {
                additionalVertices += iPtr->vertexCount;
                additionalBytes += iPtr->bytes();
                needInsertI = true;
            }
            if (pendingWorldVertices + additionalVertices > worldVertexLimit ||
                pendingGeometryBytes + additionalBytes > worldGeometryByteLimit) break;
            if (needFogObserve && !screenFogObserveRepeat(state, screenFogGeometryKey(firstV->id, iPtr->id,
                                                                                        item.firstIndex, item.indexCount)))
                break;
            auto& command = pending.emplace_back();
            command.promptContext = state.promptContext;
            command.world = unownedReference(unownedWorld);
            if (!vInserted) {
                if (pendingGeometry.insert(firstV)) {
                    pendingGeometryBytes += firstV->bytes();
                    pendingWorldVertices += firstV->vertexCount;
                }
                vInserted = true;
            }
            if (needInsertI && pendingGeometry.insert(iPtr)) {
                pendingGeometryBytes += iPtr->bytes();
                pendingWorldVertices += iPtr->vertexCount;
            }
            prevTrackedI = iPtr;
            command.repeat = {unownedReference(firstV), unownedReference(iPtr),
                              item.firstIndex, item.indexCount, item.pinEpoch};
            lastBoundIB = item.boundIndexBuffer;
        }
        pendingCounts.worldDraws += queued;
        worldQueued += queued;
    } catch (...) { return 0; }
    if (!queued) return 0;
    writeNativeGuest32(base, context + 17180, nativeGuest32(base, context + 17180) & 0x3FFFFFFFu);
    writeNativeGuest32(base, device + 12428, lastBoundIB);
    recordRepeatCounts.audit += uint32_t(queued);
    recordRepeatCounts.repeats += queued;
    fogEmitter.armed = false;
    fogEmitter.elementActive = false;
    fogEmitter.executed += queued;
    ++fastRepeatEmitterCounts.batches;
    fastRepeatEmitterCounts.batched += queued;
    return queued;
}
void screenFogEmitterVerifyRepeatCheck(uint8_t* base, const FastRepeatCheckState& checkState) noexcept {
    if (!checkState.active) return;
    ++fastRepeatEmitterCounts.checked;
    if (!fogEmitter.observed || fogEmitter.absorbed) return;
    const uint32_t actualIB = nativeGuest32(base, checkState.device + 12428);
    const uint32_t actualCtxFlags = nativeGuest32(base, context + 17180) & 0xC0000000u;
    bool mismatch = (actualIB != checkState.expectedBoundIB) || (actualCtxFlags != 0);
    if (lastRepeatCheckOutcome.valid && lastRepeatCheckOutcome.queued) {
        if (lastRepeatCheckOutcome.vertices != checkState.vertices ||
            lastRepeatCheckOutcome.indices != checkState.indices ||
            lastRepeatCheckOutcome.firstIndex != checkState.firstIndex ||
            lastRepeatCheckOutcome.indexCount != checkState.indexCount)
            mismatch = true;
    }
    if (mismatch && ++fastRepeatEmitterCounts.mismatches <= 16) {
        std::fprintf(stderr, "[FastRepeatEmitter] MISMATCH actualIB=%08X expectedIB=%08X ctxHi=%08X queued=%d\n",
            actualIB, checkState.expectedBoundIB, actualCtxFlags, int(lastRepeatCheckOutcome.queued));
    }
    lastRepeatCheckOutcome.valid = false;
}
// A predicted repeat that was captured in full instead: it must equal its anchor in everything but geometry.
static void auditRepeatedWorld(const WorldDraw& fresh) {
    auto& counts=recordRepeatCounts;
    std::lock_guard<std::mutex> lock(queueMutex);
    if(!repeatAnchorPending())return;
    ++counts.audits;
    const char* field=nullptr;
    if(sameCapturedWorldDraw(*repeatAnchor.draw,fresh,field,true)) {++counts.agreed;return;}
    if(field && std::strcmp(field,"textureObjects")==0 &&
       repeatAnchor.draw->textureIds==fresh.textureIds &&
       sameCapturedWorldDraw(*repeatAnchor.draw,fresh,field,true,true)) {
        // A background streaming worker updated a guest texture's residency
        // header between the anchor and this repeat without going through a
        // completed publish; invalidate the anchor's texture generations and
        // let this full capture become the new anchor instead of disabling repeats.
        for(unsigned s=0;s<16;++s) {
            const auto& a=repeatAnchor.draw->textureObjects[s];
            const auto& b=fresh.textureObjects[s];
            if(a.object!=b.object || a.storage!=b.storage || a.firstMip!=b.firstMip ||
               a.width!=b.width || a.height!=b.height || a.format!=b.format ||
               a.exponent!=b.exponent || a.faces!=b.faces || a.mipLevels!=b.mipLevels) {
                if(fresh.textureIds[s])bumpColorId(fresh.textureIds[s]);
            }
        }
        ++counts.streamInvalidated;
        return;
    }
    ++counts.mismatches;
    if(!counts.failed) {
        counts.failed=true;
        std::fprintf(stderr,"[RecordRepeat] MISMATCH field=%s: a predicted repeat differs from its anchor; every draw is captured in full again\n",
            field?field:"?");
    }
}
void previewObserveWorld(uint8_t* base,const StoredDraw& geometry) {
    previewObserveWorldInto(base,geometry);
}
void previewObserveWorld(uint8_t* base,StoredDraw&& geometry) {
    previewObserveWorldInto(base,std::move(geometry));
}
// NATIVE_LAYER_BEGIN: stored-draw observation through the native layer, with exact fallback to
// the original sequence (resolve, captureEngineVertexBindings, previewObserveWorld) whenever the
// fast path cannot decide. Check mode runs both and queues the original result.
namespace {
struct NativeLayerCounters {
    ThreadCounters<3> hot; // 0=fast, 1=empty, 2=immediateFast
    void addFast() noexcept { thread_local const auto w = hot.acquireWriter(); w.increment(0); }
    void addEmpty() noexcept { thread_local const auto w = hot.acquireWriter(); w.increment(1); }
    void addImmediateFast() noexcept { thread_local const auto w = hot.acquireWriter(); w.increment(2); }
    std::atomic<uint64_t> resolveFallback{}, bindingFallback{}, snapshotFallback{};
    std::atomic<uint64_t> checked{}, mismatches{}, resolveMismatches{}, bindingMismatches{}, presenceMismatches{};
    std::atomic<uint64_t> immediateFallback{}, immediateChecked{}, immediateMismatches{};
    std::atomic<uint64_t> retainChecked{}, retainMismatches{};
    std::atomic<uint64_t> frames{};
};
NativeLayerCounters nativeLayerCounts;
}
NativeLayerMode nativeLayerMode() noexcept {
    static const NativeLayerMode mode = [] {
        const char* value = std::getenv("DARK_NATIVE_LAYER");
        unsigned selected = value && *value ? unsigned(std::strtoul(value, nullptr, 10)) : 1u;
        if (selected > 2) selected = 1;
        std::fprintf(stderr, "[NativeLayer] mode=%u (0=original capture, 1=native layer, 2=check: run both, queue original)\n", selected);
        return NativeLayerMode(selected);
    }();
    return mode;
}
void printNativeLayerCounters() {
    auto& c = nativeLayerCounts;
    const auto hot = c.hot.snapshot();
    std::fprintf(stderr, "[NativeLayer] frames=%llu fast=%llu empty=%llu resolveFallback=%llu bindingFallback=%llu snapshotFallback=%llu checked=%llu mismatches=%llu resolveMismatches=%llu bindingMismatches=%llu presenceMismatches=%llu immediateFast=%llu immediateFallback=%llu immediateChecked=%llu immediateMismatches=%llu retainChecked=%llu retainMismatches=%llu\n",
        c.frames.load(), hot[0], hot[1], c.resolveFallback.load(), c.bindingFallback.load(), c.snapshotFallback.load(),
        c.checked.load(), c.mismatches.load(), c.resolveMismatches.load(), c.bindingMismatches.load(), c.presenceMismatches.load(),
        hot[2], c.immediateFallback.load(), c.immediateChecked.load(), c.immediateMismatches.load(),
        c.retainChecked.load(), c.retainMismatches.load());
    std::fprintf(stderr, "[FastRepeatEmitter] mode=%d batches=%llu batched=%llu checked=%llu mismatches=%llu\n",
        fastRepeatEmitterMode, static_cast<unsigned long long>(fastRepeatEmitterCounts.batches),
        static_cast<unsigned long long>(fastRepeatEmitterCounts.batched),
        static_cast<unsigned long long>(fastRepeatEmitterCounts.checked),
        static_cast<unsigned long long>(fastRepeatEmitterCounts.mismatches));
}
namespace {
void nativeLayerFrame() noexcept {
    if (nativeLayerMode() == NativeLayerMode::off) return;
    if (nativeLayerCounts.frames.fetch_add(1, std::memory_order_relaxed) % 1000 == 999) {
        printNativeLayerCounters();
        printFramePins();
        printRecordRepeat();
        if (recordProbe) printRecordProbe();
    }
}
void reportNativeLayerMismatch(const char* kind, const char* field, const StoredDraw* geometry, const WorldDraw* draw) {
    static std::atomic<unsigned> reports{};
    if (reports.fetch_add(1, std::memory_order_relaxed) >= 48) return;
    std::fprintf(stderr, "[NativeLayerMismatch] kind=%s field=%s frame=%llu geometry=%08X program=%s material=%u\n",
        kind, field ? field : "-", nativeLayerCounts.frames.load(),
        geometry && geometry->vertices ? geometry->vertices->address : 0u,
        draw ? draw->fragmentName.c_str() : "-", draw ? unsigned(draw->material) : 0u);
}
// The exact original sequence after a resolve.
void originalAfterResolve(uint8_t* base, StoredDraw&& owned) {
    if (owned) captureEngineVertexBindings(base, owned.vertexBindings);
    if (owned) previewObserveWorld(base, std::move(owned));
}
}
void nativeLayerReportCheck(const char* kind, bool same) noexcept {
    auto& counts = nativeLayerCounts;
    counts.retainChecked.fetch_add(1, std::memory_order_relaxed);
    if (same) return;
    counts.retainMismatches.fetch_add(1, std::memory_order_relaxed);
    counts.mismatches.fetch_add(1, std::memory_order_relaxed);
    reportNativeLayerMismatch(kind, nullptr, nullptr, nullptr);
}
__attribute__((hot)) void nativeLayerObserveStoredDraw(uint8_t* base, const StoredDrawRequest& request, uint32_t returnAddress,
                                  uint32_t primitive, uint32_t baseVertex, uint32_t first, uint32_t count,
                                  uint32_t boundVertexId, uint32_t boundIndexBuffer) noexcept {
    auto& counts = nativeLayerCounts;
    const bool check = nativeLayerMode() == NativeLayerMode::check;
    StoredDraw owned;
    auto resolved = resolveStoredDrawFast(request, storedGeometryCache(), base, returnAddress, primitive, baseVertex,
                                          first, count, boundVertexId, boundIndexBuffer, owned);
    if (resolved == NativeLayerResult::fallback) {
        counts.resolveFallback.fetch_add(1, std::memory_order_relaxed);
        owned = {};
        try { owned = request.resolve(storedGeometryCache(), base, returnAddress, primitive, baseVertex, first, count,
                                      boundVertexId, boundIndexBuffer); } catch (...) {}
        try { originalAfterResolve(base, std::move(owned)); } catch (...) {}
        return;
    }
    if (check) {
        // Original resolve for comparison (diagnostic: cache statistics count it twice).
        StoredDraw slow;
        try { slow = request.resolve(storedGeometryCache(), base, returnAddress, primitive, baseVertex, first, count,
                                     boundVertexId, boundIndexBuffer); } catch (...) {}
        counts.checked.fetch_add(1, std::memory_order_relaxed);
        if (bool(slow) != bool(owned) || slow.vertices.get() != owned.vertices.get() || slow.indices.get() != owned.indices.get() ||
            slow.firstIndex != owned.firstIndex || slow.indexCount != owned.indexCount) {
            counts.mismatches.fetch_add(1, std::memory_order_relaxed);
            counts.resolveMismatches.fetch_add(1, std::memory_order_relaxed);
            reportNativeLayerMismatch("resolve", nullptr, &slow, nullptr);
        }
        if (!slow) return;
        EngineVertexBindingState binding;
        const auto fastBinding = owned ? currentEngineVertexBindingFast(base, binding) : NativeLayerResult::empty;
        try { captureEngineVertexBindings(base, slow.vertexBindings); } catch (...) {}
        const bool slowBinding = slow.vertexBindings.has_value();
        if ((fastBinding == NativeLayerResult::ok) != slowBinding ||
            (slowBinding && !(static_cast<const EngineVertexBindingState&>(*slow.vertexBindings) == binding))) {
            if (fastBinding != NativeLayerResult::fallback) {
                counts.mismatches.fetch_add(1, std::memory_order_relaxed);
                counts.bindingMismatches.fetch_add(1, std::memory_order_relaxed);
                reportNativeLayerMismatch("binding", nullptr, &slow, nullptr);
            }
        }
        std::shared_ptr<WorldDraw> fastDraw;
        if (fastBinding == NativeLayerResult::ok && owned) fastDraw = captureWorldDrawFast(base, binding, owned);
        std::shared_ptr<WorldDraw> slowDraw;
        try { slowDraw = captureWorldDraw(base, std::move(slow)); } catch (...) {}
        if (fastDraw && !slowDraw) {
            counts.mismatches.fetch_add(1, std::memory_order_relaxed);
            counts.presenceMismatches.fetch_add(1, std::memory_order_relaxed);
            reportNativeLayerMismatch("fast-only", nullptr, nullptr, fastDraw.get());
        } else if (fastDraw && slowDraw) {
            const char* field = nullptr;
            if (!sameCapturedWorldDraw(*fastDraw, *slowDraw, field)) {
                counts.mismatches.fetch_add(1, std::memory_order_relaxed);
                reportNativeLayerMismatch("draw", field, nullptr, slowDraw.get());
            } else counts.addFast();
        } else if (slowDraw) counts.snapshotFallback.fetch_add(1, std::memory_order_relaxed);
        fastDraw.reset();
        if (slowDraw) previewQueueCapturedWorld(base, std::move(slowDraw));
        return;
    }
    if (resolved == NativeLayerResult::empty) { counts.addEmpty(); return; }
    // A repeat: same record as the anchor, nothing applied for this element,
    // no vertex program preparation since the anchor was captured.
    bool auditRepeat = false;
    if (repeatAnchor.valid) {
        auto& repeat = recordRepeatCounts;
        if (!repeat.failed && recordElementUnchanged() && repeatAnchor.record == fogEmitter.recordSerial &&
            repeatAnchor.prepares == engineVertexProgramPrepares()) {
            if (!(++repeat.audit & 63)) auditRepeat = true;
            else if (queueRepeatedWorld(owned)) { ++repeat.repeats; return; }
            else ++repeat.declined;
        }
        repeatAnchor.valid = false; // The full capture below becomes the anchor.
    }
    EngineVertexBindingState binding;
    if (currentEngineVertexBindingFast(base, binding) != NativeLayerResult::ok) {
        counts.bindingFallback.fetch_add(1, std::memory_order_relaxed);
        try { originalAfterResolve(base, std::move(owned)); } catch (...) {}
        return;
    }
    auto draw = captureWorldDrawFast(base, binding, owned);
    if (!draw) {
        counts.snapshotFallback.fetch_add(1, std::memory_order_relaxed);
        try { originalAfterResolve(base, std::move(owned)); } catch (...) {}
        return;
    }
    counts.addFast();
    if (recordProbe) [[unlikely]] probeCapturedDraw(*draw);
    if (auditRepeat) [[unlikely]] auditRepeatedWorld(*draw);
    try { if (screenFogTake(base, binding, draw)) return; } catch (...) {}
    lastQueuedWorld = {};
    previewQueueCapturedWorld(base, std::move(draw));
    if (recordRepeatMode == 1 && lastQueuedWorld.draw && fogEmitter.elementActive && fogEmitter.thread == currentThreadIdFast()) {
        static_cast<QueuedWorld&>(repeatAnchor) = lastQueuedWorld;
        repeatAnchor.record = fogEmitter.recordSerial;
        repeatAnchor.prepares = engineVertexProgramPrepares();
        repeatAnchor.valid = true;
        ++recordRepeatCounts.anchors;
    }
}
// Immediate world draws after their original geometry snapshot (non-diagnostic runs only).
// true: the draw was fully handled; false: the caller continues with the original sequence.
bool nativeLayerObserveImmediate(uint8_t* base, uint32_t device, StoredDraw& geometry) noexcept {
    const auto mode = nativeLayerMode();
    if (mode == NativeLayerMode::off) return false;
    auto& counts = nativeLayerCounts;
    try {
        if (mode == NativeLayerMode::check) {
            EngineVertexBindingState binding;
            const auto fastBinding = currentEngineVertexBindingFast(base, binding);
            StoredDraw references = geometry;
            std::shared_ptr<WorldDraw> fastDraw;
            if (fastBinding == NativeLayerResult::ok && binding.deviceAddress == device)
                fastDraw = captureWorldDrawFast(base, binding, references);
            // The original non-diagnostic sequence: bindings, device check, capture, queue.
            std::shared_ptr<WorldDraw> slowDraw;
            if (captureEngineVertexBindings(base, geometry.vertexBindings) && geometry.vertexBindings->deviceAddress == device)
                slowDraw = captureWorldDraw(base, std::move(geometry));
            counts.immediateChecked.fetch_add(1, std::memory_order_relaxed);
            const char* field = nullptr;
            const bool same = fastBinding == NativeLayerResult::fallback ||
                (fastDraw ? slowDraw && sameCapturedWorldDraw(*fastDraw, *slowDraw, field) : true);
            if (!same) {
                counts.immediateMismatches.fetch_add(1, std::memory_order_relaxed);
                counts.mismatches.fetch_add(1, std::memory_order_relaxed);
                reportNativeLayerMismatch("immediate", field, nullptr, slowDraw ? slowDraw.get() : fastDraw.get());
            }
            fastDraw.reset();
            if (slowDraw) previewQueueCapturedWorld(base, std::move(slowDraw));
            return true;
        }
        EngineVertexBindingState binding;
        if (currentEngineVertexBindingFast(base, binding) != NativeLayerResult::ok || binding.deviceAddress != device) {
            counts.immediateFallback.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        auto draw = captureWorldDrawFast(base, binding, geometry);
        if (!draw) { counts.immediateFallback.fetch_add(1, std::memory_order_relaxed); return false; }
        counts.addImmediateFast();
        previewQueueCapturedWorld(base, std::move(draw));
        return true;
    } catch (...) {}
    return false;
}
// NATIVE_LAYER_END
void previewObserveImmediateWorld(uint8_t* base,uint32_t device,uint32_t indices,uint32_t count) {
    if (!active || !worldActive || !device || uint64_t(device)+12456>0x100000000ull) return;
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
        if(!diagnose && nativeLayerObserveImmediate(base,device,geometry))return; // NATIVE_LAYER
        if(!captureEngineVertexBindings(base,geometry.vertexBindings)) {fail(4);return;}
        if(geometry.vertexBindings->deviceAddress!=device) {fail(5);return;}
        if(diagnose && smoke && immediateSmokeSuccessLogged.fetch_add(1,std::memory_order_relaxed)<2)
            std::fprintf(stderr,"[ImmediateCaptureOk] frame=%llu ms=%llu tex0=%u device=%08X indices=%08X count=%u "
                "descriptor=%08X boundId=%u vcount=%u indexCount=%u beFlags=%08X\n",
                frames.load(std::memory_order_relaxed),GetTickCount64(),smokeTex0,
                device,indices,count,descriptor,id,
                geometry.vertices?geometry.vertices->vertexCount:0u,geometry.indexCount,beFlags);
        previewObserveWorld(base,std::move(geometry));
    } catch (...) { fail(6); }
}
void previewObserveClear(uint8_t* base,uint32_t device,uint32_t flags,uint32_t color,float depth,uint32_t stencil,const std::array<int32_t,4>& rectangle) {
    if (!active) return;
    screenFogBeforeQueue(nullptr);
    try {
        auto clear=std::make_shared<WorldClear>();
        if (!snapshotWorldClear(base,device,flags,color,depth,stencil,*clear)) return;
        if(rectangle[2]<rectangle[0] || rectangle[3]<rectangle[1])return;
        clear->rectangle=rectangle;
        screenFogObserveClear(*clear);
        std::unique_lock lock(queueMutex);
        if (!reservePreviewCommand(lock)) {++pendingCounts.clearDrops;return;}
        SimpleMesh command;command.worldClear=std::move(clear);pending.push_back(std::move(command));
    } catch (...) {}
}
void previewObserveDecodedTriangles(uint8_t* base, uint32_t indices, uint32_t capacity, uint32_t produced) {
    if (!active) return;
    ++decodedBatches;
    // Original 8225DE78 allocates at most 8192 BE16 indices per chunk and
    // passes the produced count directly to triangle-list DrawIndexed.
    if (!capacity || capacity > 8192 || produced > capacity || produced % 3) { ++decodedInvalid; return; }
    if (!produced) return;
    decodedIndices += produced;
    if (submitTriangles(base, indices, produced / 3)) ++decodedAccepted;
}
bool previewWorldActive() {return worldActive;}
void previewObserveResolve(uint8_t* base,uint32_t device,uint32_t flags,uint32_t rectangle,uint32_t destination,
                           uint32_t offset,uint32_t color,float depth,uint32_t stencil,uint32_t face,uint32_t mip) {
    if(!active || !worldActive) return;
    screenFogBeforeQueue(nullptr);
    try {
        auto resolve=std::make_shared<WorldResolve>();
        if(!snapshotWorldResolve(base,device,flags,rectangle,destination,offset,color,depth,stencil,face,mip,*resolve)) return;
        std::unique_lock lock(queueMutex);if(!reservePreviewCommand(lock)) {++pendingCounts.resolveDrops;return;}
        SimpleMesh command;command.worldResolve=std::move(resolve);pending.push_back(std::move(command));
    }catch(...){}
}
void previewObservePresent(uint8_t* base,uint32_t frontbuffer) {
    if(!active || !worldActive) return;
    screenFogBeforeQueue(nullptr);
    try {
        auto texture=std::make_shared<WorldTexture>();
        if(!snapshotWorldTexture(base,frontbuffer,*texture)) return;
        std::unique_lock lock(queueMutex);
        if(liveStreaming())reservePreviewCommand(lock);
        SimpleMesh command;command.worldPresent=std::move(texture);pending.push_back(std::move(command));
    }catch(...){}
}
void previewObserveDisplayGamma(uint8_t* base,uint32_t ramp,bool piecewise) {
    if(!active)return;
    screenFogBeforeQueue(nullptr);
    try {
        std::array<uint8_t,1536> bytes{};
        if(!copyRenderMemory(base,ramp,bytes.data(),bytes.size()))return;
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
        if(previous && *previous==gamma)return;
        if(liveStreaming())reservePreviewCommand(lock);
        auto table=std::make_shared<DisplayGamma>(std::move(gamma));
        SimpleMesh command;command.displayGamma=table;pending.push_back(std::move(command));
        previous=std::move(table);
    }catch(...){}
}
namespace {
struct PreviewRetireWorker {
    std::mutex mutex;
    std::condition_variable cv;
    std::condition_variable drainedCv;
    std::deque<std::vector<SimpleMesh>> queue;
    bool busy=false;
    bool stop=false;
    std::thread thread;

    void ensureStarted() {
        if(!thread.joinable())thread=std::thread([this]{run();});
    }
    void run() {
        for(;;) {
            std::vector<SimpleMesh> batch;
            {
                std::unique_lock lock(mutex);
                cv.wait(lock,[this]{return stop || !queue.empty();});
                if(queue.empty()) {
                    if(stop)return;
                    continue;
                }
                batch=std::move(queue.front());
                queue.pop_front();
                busy=true;
            }
            batch.clear();
            {
                std::lock_guard recycleLock(queueMutex);
                returnRecycledFrameLocked(std::move(batch));
            }
            {
                std::lock_guard lock(mutex);
                busy=false;
                if(queue.empty())drainedCv.notify_all();
            }
        }
    }
    void enqueue(std::vector<SimpleMesh>&& batch) {
        {
            std::lock_guard lock(mutex);
            ensureStarted();
            if(queue.size()<2) {
                queue.push_back(std::move(batch));
                cv.notify_one();
                return;
            }
        }
        batch.clear();
        std::lock_guard recycleLock(queueMutex);
        returnRecycledFrameLocked(std::move(batch));
    }
    void drain() {
        std::unique_lock lock(mutex);
        drainedCv.wait(lock,[this]{return queue.empty() && !busy;});
    }
    ~PreviewRetireWorker() {
        {
            std::lock_guard lock(mutex);
            stop=true;
        }
        cv.notify_all();
        if(thread.joinable())thread.join();
    }
};
PreviewRetireWorker& previewRetireWorker() {
    static PreviewRetireWorker worker;
    return worker;
}
}
void setPreviewFrameBackpressure(bool enabled,bool streaming,PreviewFrameQueue mode) {
    {
        std::lock_guard lock(queueMutex);
        frameBackpressure=enabled;
        streamLargeFrames=enabled && streaming;
        paceWorldFrames=streamLargeFrames && mode==PreviewFrameQueue::Paced;
        fullPacedSlots=false;
        pendingCounts.intermediateUnits=0;
    }
    frameConsumed.notify_all();
    if(!enabled || !streaming)previewRetireWorker().drain();
}
void setPreviewFrameTimelineEnabled(bool enabled) {
    std::lock_guard lock(queueMutex);
    if(!pending.empty() || frameReady)throw std::logic_error("Configure frame timeline before guest entry");
    frameTimelineEnabled=enabled;pendingTimeline={};producerTimelineClock={};timelinePartThread=0;
}
void previewBeginHistogram(unsigned bin) {
    if(!active || !worldActive || bin>=histogramResults.size() || activeHistogram || activeFlare)return;
    screenFogBeforeQueue(nullptr);
    std::unique_lock lock(queueMutex);
    if(liveStreaming())reservePreviewCommand(lock);
    auto& result=histogramResults[bin];if(!result)result=std::make_shared<WorldQueryResult>();
    activeHistogram=std::make_shared<WorldQuery>();activeHistogram->result=result;
    SimpleMesh command;command.worldQuery=activeHistogram;command.worldQueryBegin=true;
    pending.push_back(std::move(command));
}
void previewEndHistogram() {
    if(!activeHistogram)return;
    screenFogBeforeQueue(nullptr);
    std::unique_lock lock(queueMutex);
    if(liveStreaming())reservePreviewCommand(lock);
    SimpleMesh command;command.worldQuery=std::move(activeHistogram);pending.push_back(std::move(command));
}
bool previewReadHistogram(unsigned bin,uint64_t& samples) {
    std::lock_guard lock(queueMutex);
    if(bin>=histogramResults.size() || !histogramResults[bin])return false;
    const auto value=histogramResults[bin]->samples.load(std::memory_order_acquire);
    if(value==UINT64_MAX)return false;
    samples=value;return true;
}
void previewBeginFlare(unsigned id) {
    if(!active || !worldActive || id>flareQueryMaximumId || activeHistogram || activeFlare)return;
    screenFogBeforeQueue(nullptr);
    std::unique_lock lock(queueMutex);
    if(liveStreaming())reservePreviewCommand(lock);
    // The u16 key bounds this lazy map to at most 65536 result owners. Keep
    // the previous completion while a newer GPU query is still pending.
    auto& result=flareResults[id];if(!result)result=std::make_shared<WorldQueryResult>();
    activeFlare=std::make_shared<WorldQuery>();activeFlare->result=result;
    SimpleMesh command;command.worldQuery=activeFlare;command.worldQueryBegin=true;
    pending.push_back(std::move(command));
}
void previewEndFlare() {
    if(!activeFlare)return;
    screenFogBeforeQueue(nullptr);
    std::unique_lock lock(queueMutex);
    if(liveStreaming())reservePreviewCommand(lock);
    SimpleMesh command;command.worldQuery=std::move(activeFlare);pending.push_back(std::move(command));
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
void printFramePins() {
    size_t geometry=0,images=0;uint32_t epoch=0;
    {std::lock_guard lock(queueMutex);geometry=lastFrameGeometryPins;images=lastFrameImagePins;epoch=framePinEpoch;}
    std::fprintf(stderr,"[EngineFramePins] owned=%u epoch=%u lastFrameGeometry=%zu lastFrameImages=%zu staleRepins=%llu staleDrops=%llu\n",
        unsigned(drawReferencesOwned),epoch,geometry,images,stalePinRepins.load(),stalePinDrops.load());
    if(drawPinCheck)printDrawPinCheck();
}
void checkDrawPins() {
    std::vector<const StoredGeometry*> cachePins;
    storedGeometryCache().pinnedNow(cachePins);
    std::unordered_set<const void*> pinned(cachePins.begin(),cachePins.end());
    for(const auto& owner:framePins->geometry)pinned.insert(owner.get());
    for(const auto& owner:framePins->images)pinned.insert(owner.get());
    auto& counts=drawPinCheckCounts;
    const auto check=[&](const auto& reference,const char* kind,const WorldDraw& draw) {
        if(!reference)return;
        ++counts.references;
        if(reference.use_count()) {++counts.owning;return;}
        if(pinned.contains(reference.get()))return;
        if(++counts.unpinned<=16)std::fprintf(stderr,"[DrawPinCheck] UNPINNED %s program=%s drawEpoch=%u epoch=%u\n",
            kind,draw.fragmentName.c_str(),draw.geometry.pinEpoch,framePinEpoch);
    };
    for(const auto& command:pending)if(command.world) {
        const auto& draw=*command.world;++counts.draws;
        check(draw.geometry.vertices,"vertices",draw);check(draw.geometry.indices,"indices",draw);
        check(command.repeat.vertices,"repeat vertices",draw);check(command.repeat.indices,"repeat indices",draw);
        for(const auto& image:draw.textures)check(image,"image",draw);
    }
    if((++counts.parts&8191)==4096)printDrawPinCheck();
}
// Paced waits for the first dequeue at frame end. A fourth intermediate
// batch can still block the producer for a whole display interval before
// it reaches the final batch. Let light batches share slots without
// raising the aggregate byte or vertex limits. The command
// count remains bounded by previewPacedPartDepth * livePartCommands.
unsigned pendingPartUnits() {
    return pendingVertices<=guiVertexLimit/2 && pendingWorldVertices<=worldVertexLimit/2 &&
           pendingGeometryBytes<=worldGeometryByteLimit/2 && pendingWorldImageBytes<=worldImageByteLimit/2 &&
           pendingColorBytes<=guiColorByteLimit/2 && pendingVideoBytes<=videoByteLimit/2 ? 1 : 2;
}
bool canPublishPreviewPart() {
    if(!frameBackpressure || readyParts.size()<readyPartDepth)return true;
    if(!paceWorldFrames || fullPacedSlots || readyParts.size()>=previewPacedPartDepth ||
       !worldActive.load(std::memory_order_relaxed))return false;
    unsigned units=pendingPartUnits();
    for(const auto& part:readyParts)units+=part.units;
    return units<=previewPacedPartDepth;
}
// If the intermediate batches cannot all fit, the producer has to wait
// for this frame's first dequeue. Keep that timing for subsequent large
// frames even when their image or vertex counts fluctuate. A frame with
// at most three intermediate batches fits under either policy.
bool needFullPacedSlots(size_t parts,size_t intermediateUnits,bool previous) {
    return parts>readyPartDepth+1 && (previous || intermediateUnits>previewPacedPartDepth);
}
uint64_t publishPreviewPart(std::unique_lock<std::mutex>& lock,bool last) {
    const auto publishStart=frameTimelineEnabled?previewTimelineNowNs():0;
    {
        const auto* ctx=currentContext;
        StallProfiler::Scope stallWait(StallProfiler::Section::Wait, "preview frame producer backpressure",
            ctx ? ctx->lastFunction : 0, ctx ? uint32_t(ctx->lr) : 0,
            reinterpret_cast<uint64_t>(&frameConsumed), "frameConsumed condition variable");
        frameConsumed.wait(lock,canPublishPreviewPart);
    }
    if(frameTimelineEnabled) {
        const auto afterWait=previewTimelineNowNs();
        pendingTimeline.publishWaitNs+=uint64_t((std::max)(int64_t(0),afterWait-publishStart));
        const auto tid=GetCurrentThreadId();
        if(!timelinePartThread)timelinePartThread=tid;
        else if(timelinePartThread!=tid)pendingTimeline.mixedProducerThreads=true;
        uint64_t run=0;
        for(const auto& command:pending) {
            using K=PreviewCommandKind;K kind=K::Gui;
            // Match the consumer's command precedence exactly, including the
            // false query-end marker. Ordinary queued kinds are exclusive.
            if(command.displayGamma)kind=K::Gamma;
            else if(command.worldQuery)kind=command.worldQueryBegin?K::QueryBegin:K::QueryEnd;
            else if(command.worldClear)kind=K::Clear;
            else if(command.worldResolve)kind=K::Resolve;
            else if(command.worldPresent)kind=K::Present;
            else if(command.world)kind=K::World;
            ++pendingTimeline.kinds[unsigned(kind)];
            if(kind==K::World) {
                if(!run)++pendingTimeline.worldRuns;
                pendingTimeline.maxWorldRun=(std::max)(pendingTimeline.maxWorldRun,++run);
            } else run=0;
        }
    }
    pendingCounts.commands+=pending.size();++pendingCounts.parts;
    unsigned units=2;
    if(paceWorldFrames && worldActive.load(std::memory_order_relaxed)) {
        units=pendingPartUnits();
        if(last)fullPacedSlots=needFullPacedSlots(pendingCounts.parts,pendingCounts.intermediateUnits,fullPacedSlots);
        else pendingCounts.intermediateUnits+=units;
    }
    for(const auto& command:pending)if(command.world)++pendingCounts.passes[size_t(command.world->material)];
    if(!last)++streamedParts;
    if(frameTimelineEnabled && last) {
        pendingTimeline.producerReadyNs=publishStart;
        pendingTimeline.logicalFrame=frames.load()+1;
        pendingTimeline.commands=pendingCounts.commands;pendingTimeline.worldAttempts=pendingCounts.worldDraws;
        pendingTimeline.parts=pendingCounts.parts;
    }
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
    // The part's draws rely on this epoch's owners for as long as the part exists.
    if(drawPinCheck) [[unlikely]] {try {checkDrawPins();} catch(...) {}}
    if(!pending.empty())pending.front().retained=framePins;
    std::shared_ptr<FramePins> retiredPins;
    if(last && ++framePinAge>=previewPinEpochFrames) {
        // Close the epoch's set: the owners the geometry cache collected join
        // it, and both sides start the next epoch. The set of the epoch
        // before the one that just ended is released below, outside the lock;
        // its parts were retired long ago unless the consumer is far behind.
        framePinAge=0;
        try {
            framePinEpoch=storedGeometryCache().takePins(framePins->geometry);
            lastFrameGeometryPins=framePins->geometry.size();lastFrameImagePins=framePins->images.size();
            auto next=std::make_shared<FramePins>();
            next->geometry.reserve(framePins->geometry.size());next->images.reserve(framePins->images.size());
            retiredPins=std::move(previousFramePins);previousFramePins=std::move(framePins);framePins=std::move(next);
        } catch(...) {}
    }
    // Without backpressure the newest publication replaces unconsumed ones.
    if(!frameBackpressure)readyParts.clear();
    auto& readyPart=readyParts.emplace_back();
    readyPart.units=units;
    if(pendingFirst)firstPartSerial=pendingPartSerial;
    const uint64_t first=firstPartSerial;
    readyPart.part={pendingFirst,last,previewMotionBlurEnabled()};pendingFirst=last;
    readyPart.commands=std::move(pending); pending.clear();
    ++pendingPartSerial;
    // The consumer returns only empty storage. Reuse capacity without moving
    // thousands of commands through the vector's growth stages every frame.
    if (!recycledFrames.empty()) {
        auto best = std::max_element(recycledFrames.begin(), recycledFrames.end(),
            [](const auto& a, const auto& b) { return a.capacity() < b.capacity(); });
        pending.swap(*best);
        if (best + 1 != recycledFrames.end()) *best = std::move(recycledFrames.back());
        recycledFrames.pop_back();
    }
    if(pending.capacity())frameBufferReuses.fetch_add(1,std::memory_order_relaxed);
    pendingVertices = pendingVideoBytes = pendingColorBytes = 0;
    pendingGeometry.clear();pendingGeometryBytes=pendingWorldVertices=0;
    pendingWorldImages.clear();pendingWorldImageBytes=0;frameReady = true;
    if(frameTimelineEnabled) {
        if(last) {
            // Last DELIVERED replay time belongs to this producer publication,
            // not a later frame being built while the display presents it.
            pendingTimeline.producerReplayUs=-1; // No replay clock is configured here.
            const auto boundary=previewTimelineBoundary();
            pendingTimeline.publishWallNs+=uint64_t((std::max)(int64_t(0),boundary.wallNs-publishStart));
            producerTimelineClock.finish(pendingTimeline,boundary);
            readyPart.part.diagnostics=pendingTimeline;pendingTimeline={};timelinePartThread=0;
        } else pendingTimeline.publishWallNs+=uint64_t((std::max)(int64_t(0),previewTimelineNowNs()-publishStart));
    }
    lock.unlock();frameAvailable.notify_one();
    retiredPins.reset();
    lock.lock();
    return first;
}
}
void previewEndFrame() {
    StallProfiler::Scope stallRender(StallProfiler::Section::Rendering, "previewEndFrame");
    EngineCpuScope profile(EnginePhase::handoff);
    recordEngineFrameProcessor();
    nativeLayerFrame(); // NATIVE_LAYER: periodic counter report
    if (!active) return;
    std::unique_lock lock(queueMutex,std::defer_lock);
    {
        StallProfiler::Scope stallWait(StallProfiler::Section::Wait, "previewEndFrame queue mutex",
            0,0,reinterpret_cast<uint64_t>(&queueMutex),"preview queue mutex");
        lock.lock();
    }
    const uint64_t first=publishPreviewPart(lock,true);
    frameMotionBlur.store(-1,std::memory_order_release);

    // In paced mode release the producer once the display has taken this
    // frame's first part. Publish the tail before waiting so a
    // single-part frame can always be consumed. No Present or GPU wait here.
    const auto started=[first] {
        // Outstanding parts form the contiguous suffix ending just before
        // pendingPartSerial. Unsigned subtraction also works across wrap.
        return !paceWorldFrames || pendingPartSerial-first>readyParts.size();
    };
    if(!started() && worldActive.load(std::memory_order_relaxed)) {
        const auto begin=frameTimelineEnabled?previewTimelineNowNs():0;
        StallProfiler::Scope stallWait(StallProfiler::Section::Wait, "preview frame start",
            0,0,reinterpret_cast<uint64_t>(&frameConsumed),"frameConsumed condition variable");
        frameConsumed.wait(lock,started);
        // The finished frame's timing has already travelled with its tail.
        // This wait belongs to the next producer interval.
        if(frameTimelineEnabled) {
            const auto elapsed=uint64_t((std::max)(int64_t(0),previewTimelineNowNs()-begin));
            pendingTimeline.publishWaitNs+=elapsed;
            pendingTimeline.publishWallNs+=elapsed;
        }
    }
}
bool takePreviewFrame(std::vector<SimpleMesh>& frame,unsigned waitMilliseconds,PreviewFramePart* part) {
    StallProfiler::Scope stallRender(StallProfiler::Section::Rendering, "takePreviewFrame");
    std::unique_lock lock(queueMutex,std::defer_lock);
    {
        StallProfiler::Scope stallWait(StallProfiler::Section::Wait, "takePreviewFrame queue mutex",
            0,0,reinterpret_cast<uint64_t>(&queueMutex),"preview queue mutex");
        lock.lock();
    }
    if(waitMilliseconds && readyParts.empty()) {
        StallProfiler::Scope stallWait(StallProfiler::Section::Wait, "preview frame consumer wait",
            0,0,reinterpret_cast<uint64_t>(&frameAvailable),"frameAvailable condition variable");
        frameAvailable.wait_for(lock,std::chrono::milliseconds(waitMilliseconds),[]{return !readyParts.empty();});
    }
    if (readyParts.empty()) return false;
    const bool asyncRetire = frameBackpressure && streamLargeFrames;
    const bool startsPacedFrame=paceWorldFrames && readyParts.front().part.first;
    if(part)*part=std::move(readyParts.front().part);
    auto completed=std::move(readyParts.front().commands);
    readyParts.pop_front();frameReady=!readyParts.empty();
    lock.unlock();
    if(startsPacedFrame)frameConsumed.notify_all();
    else frameConsumed.notify_one();
    // Retiring thousands of draw snapshots must not hold the producer's
    // queue lock. Their immutable shared resources outlive either frame.
    frame.swap(completed);
    if(asyncRetire && completed.size()>=256) {
        previewRetireWorker().enqueue(std::move(completed));
        return true;
    }
    completed.clear();
    // Never destroy retained resources under queueMutex. Publish only the
    // cleared allocation, retaining a small pool of spare command buffers.
    {std::lock_guard recycleLock(queueMutex);
        returnRecycledFrameLocked(std::move(completed));
    }
    return true;
}
void printPreviewCounters() {
    if (!active) return;
    uint64_t queued=0;
    {std::lock_guard lock(queueMutex);queued=worldQueued;}
    printPromptOriginCounters();
    printStoredGeometryCounters();
    printWorldCounters();
    std::fprintf(stderr,"[EngineWorldQueue] queued=%llu vertexBudgetDrops=%llu commandBudgetDrops=%llu\n",
        queued,worldVertexBudgetDrops.load(),worldCommandBudgetDrops.load());
    std::fprintf(stderr,"[EngineQueueFrames] highWater=%zu oversizedFrames=%zu\n",
        queueHighWater.load(std::memory_order_relaxed),oversizedFrames.load(std::memory_order_relaxed));
    std::fprintf(stderr,"[EngineQueueStreaming] intermediateParts=%llu imageBudgetDrops=%llu partCommandLimit=%zu geometryMiB=%zu imageMiB=%zu\n",
        streamedParts.load(),worldImageBudgetDrops.load(),livePartCommands,worldGeometryByteLimit/(1024*1024),worldImageByteLimit/(1024*1024));
    std::fprintf(stderr,"[EngineFrameBuffers] reused=%llu\n",frameBufferReuses.load(std::memory_order_relaxed));
    printFramePins();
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
