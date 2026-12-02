#pragma once
#include "metal_unused_depth_tests.h"
#include "renderer/metal/vertex_constant_arena_test_access.h"
#include "runtime/native/frame_integrity.h"
#include <algorithm>
#include <cstring>
#include <string>

namespace DarkRecomp::MetalVertexConstantArenaRegression {
using Access = MetalVertexConstantArenaTestAccess;
namespace U = MetalUnusedDepthRegression;
inline void require(bool value, const char *message) {
    if (!value) throw std::runtime_error(message);
}
struct Policy {
    bool existed = std::getenv("DARK_METAL_VERTEX_CONSTANT_ARENA") != nullptr;
    std::string saved = existed ? std::getenv("DARK_METAL_VERTEX_CONSTANT_ARENA") : "";
    explicit Policy(const char *value) { setenv("DARK_METAL_VERTEX_CONSTANT_ARENA", value, 1); }
    ~Policy() {
        if (existed) setenv("DARK_METAL_VERTEX_CONSTANT_ARENA", saved.c_str(), 1);
        else unsetenv("DARK_METAL_VERTEX_CONSTANT_ARENA");
    }
};
struct CachePolicy {
    bool existed = std::getenv("DARK_METAL_VERTEX_CONSTANT_ARENA_CACHE") != nullptr;
    std::string saved = existed ? std::getenv("DARK_METAL_VERTEX_CONSTANT_ARENA_CACHE") : "";
    explicit CachePolicy(const char *value) { setenv("DARK_METAL_VERTEX_CONSTANT_ARENA_CACHE", value, 1); }
    ~CachePolicy() {
        if (existed) setenv("DARK_METAL_VERTEX_CONSTANT_ARENA_CACHE", saved.c_str(), 1);
        else unsetenv("DARK_METAL_VERTEX_CONSTANT_ARENA_CACHE");
    }
};
inline Access::Bank bank(uint32_t seed) {
    Access::Bank result;
    for (uint32_t word = 0; word != result.size(); ++word)
        result[word] = (word * 0x9e3779b9u) ^ (seed * 0x85ebca6bu);
    result[0] = 0x80000000u; // Signed zero and NaN/Inf payloads stay raw uints.
    result[1] = 0x7fc12345u ^ seed;
    result[2] = 0xff800000u;
    result[3] = 0x00000001u;
    result[1023] = 0xa5710025u ^ seed; // Includes final byte4095/vector255.
    return result;
}
inline void check(const Access::Capture &capture, const std::vector<Access::Bank> &expected) {
    require(capture.rows == expected.size(), "Arena transport row count");
    auto *actual = static_cast<const uint8_t *>(capture.bytes.contents);
    for (size_t row = 0; row != expected.size(); ++row) {
        if (std::memcmp(actual + row * sizeof(Access::Bank), expected[row].data(), sizeof(Access::Bank))) {
            auto *words = reinterpret_cast<const uint32_t *>(actual + row * sizeof(Access::Bank));
            for (size_t word = 0; word != 1024; ++word)
                if (words[word] != expected[row][word]) {
                    std::fprintf(stderr, "Arena row%zu word%zu got=%08x expected=%08x\n",
                                 row, word, words[word], expected[row][word]);
                    break;
                }
            throw std::runtime_error("Actual production-bound vertex bank changed raw GPU bytes");
        }
    }
}
inline void ledger(const MetalVertexConstantArenaInfo &i) {
    require(i.ownedBytes == i.activeBytes + i.inFlightBytes + i.poolBytes &&
                i.ownedBytes <= i.capBytes && i.peakOwnedBytes <= i.capBytes,
            "Arena active/inflight/pool ownership exceeds bounded ledger");
}
inline void transport(const char *policy) {
    Policy setting(policy);
    NSView *view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 16, 16)];
    EnginePreviewMetal renderer((__bridge void *)view, 16, 16);
    const bool enabled = !std::strcmp(policy, "1");
    require(renderer.constantArenaInfo().requested == enabled, "Arena constructor exact1 policy");
    const char *cache = std::getenv("DARK_METAL_VERTEX_CONSTANT_ARENA_CACHE");
    require(renderer.constantArenaInfo().cacheRequested == (cache && !std::strcmp(cache, "1")) &&
                renderer.constantArenaInfo().cacheEffective == (enabled && cache && !std::strcmp(cache, "1")),
            "Cache exact1 constructor policy requires requested arena");
    setenv("DARK_METAL_VERTEX_CONSTANT_ARENA", enabled ? "0" : "1", 1);
    Access::configure(renderer, 32768, 8192);
    std::vector<Access::Bank> input{bank(1), bank(1), bank(2), bank(3), bank(4), bank(5), bank(6)};
    const auto expected = input;
    const auto capture = Access::encode(renderer, input, {0, 0, 3, 1, 2, 0, 0});
    for (auto &b : input) b.fill(0xccccccccu); // Neither transport may retain caller bytes.
    const auto encoded = renderer.constantArenaInfo();
    ledger(encoded);
    if (enabled) {
        require(encoded.appliedBindings == 7 && encoded.copyBytes == 7 * 4096 &&
                    encoded.pagesAllocated == 4 && !encoded.legacyCalls,
                "Arena every repeated/changed bank uses one fresh slice; helpers do not reset cursor");
        for (size_t n = 0; n != capture.offsets.size(); ++n)
            require(capture.offsets[n] == (n % 2) * 4096 && capture.offsets[n] % 256 == 0,
                    "Arena slice offsets remain aligned and advance across helpers/encoders");
    } else {
        require(!encoded.appliedBindings && !encoded.pagesAllocated && encoded.legacyHits == 1 &&
                    encoded.legacyUploads == 6,
                "Disabled/invalid arena retains real legacy large-bank cache hits/uploads");
    }
    renderer.submitToGpu();
    renderer.waitForGpu();
    check(capture, expected);
    ledger(renderer.constantArenaInfo());
    std::vector<MetalFrameTimings> completed;
    renderer.takeCompletedTimings(completed);
    require(completed.empty(), "Raw transport must not invent guest frame IDs/proofs");
}
inline void staleShadowAndCap() {
    Policy setting("1");
    NSView *view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 16, 16)];
    EnginePreviewMetal renderer((__bridge void *)view, 16, 16);
    Access::configure(renderer, 4096, 4096, 1);
    const std::vector<Access::Bank> expected{bank(11), bank(22), bank(11), bank(11)};
    auto capture = Access::encode(renderer, expected);
    auto info = renderer.constantArenaInfo();
    require(info.appliedBindings == 1 && info.allocationFallbacks == 1 && info.capFallbacks == 2 &&
                info.legacyCalls == 3 && info.legacyUploads == 2 && info.legacyHits == 1 &&
                capture.offsets == std::vector<uint64_t>{UINT64_MAX, 0, UINT64_MAX, UINT64_MAX},
            "Same encoder legacyC/arenaB/fallbackC/repeatedC must invalidate stale large shadow");
    renderer.submitToGpu();
    renderer.waitForGpu();
    check(capture, expected);
    ledger(renderer.constantArenaInfo());
}
struct ReleaseEvent {
    id<MTLSharedEvent> event;
    ~ReleaseEvent() { signal(); }
    void signal() noexcept { if (event) event.signaledValue = 1; }
};
inline void threeInFlight(bool identical = false) {
    Policy setting("1");
    NSView *view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 16, 16)];
    EnginePreviewMetal renderer((__bridge void *)view, 16, 16);
    Access::configure(renderer, 3 * 4096, 4096);
    ReleaseEvent release{Access::makeEvent(renderer)}; // Destroy/release before renderer on any exception.
    require(release.event, "Arena shared event capability");
    Access::holdCommand(renderer, release.event, 1);
    std::vector<Access::Capture> captures;
    std::vector<std::vector<Access::Bank>> expected;
    for (unsigned frame = 0; frame != 3; ++frame) {
        std::vector<Access::Bank> input{bank(identical ? 100 : 100 + frame)};
        if (frame == 2) input.push_back(bank(200)); // Global owned cap, not per-command cap.
        expected.push_back(input);
        captures.push_back(Access::encode(renderer, input));
        for (auto &b : input) b.fill(0xdeadbeefu);
        renderer.submitToGpu();
    }
    const auto held = renderer.constantArenaInfo();
    ledger(held);
    require(held.pagesAllocated == 3 && held.inFlightBytes == 3 * 4096 && !held.activeBytes &&
                !held.poolBytes && !held.completedPages && !held.pagesReused && held.capFallbacks == 1,
            "Three genuinely held commands keep distinct pages and never recycle or evade global cap");
    release.signal(); // Release before any fourth ensureCommand or blocking readback.
    renderer.waitForGpu();
    for (size_t n = 0; n != captures.size(); ++n) check(captures[n], expected[n]);
    const auto done = renderer.constantArenaInfo();
    require(!done.inFlightBytes && done.poolBytes == 3 * 4096 && done.completedPages == 3,
            "Only actual successful retirement returns pages to pool");
    const std::vector<Access::Bank> next{bank(300)};
    auto reused = Access::encode(renderer, next);
    require(renderer.constantArenaInfo().pagesReused == 1 && reused.offsets[0] == 0,
            "Completed page alone can reset cursor and reenter active command");
    renderer.submitToGpu();
    renderer.waitForGpu();
    check(reused, next);
    ledger(renderer.constantArenaInfo());
}
inline void partialWorld(const char *policy, unsigned scale, bool fallback = false) {
    Policy setting(policy);
    struct Collection {
        Collection() { require(!Native::integrityCollectionEpoch(), "Arena integrity epoch isolation");
                       Native::setFrameIntegrityCollectionEnabled(true); }
        ~Collection() { Native::setFrameIntegrityCollectionEnabled(false); }
    } collection;
    NSView *view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, U::extent, U::extent)];
    EnginePreviewMetal renderer((__bridge void *)view, U::extent * scale, U::extent * scale, scale);
    Access::configure(renderer, fallback ? 4096 : 16384, fallback ? 4096 : 16384, fallback ? 1 : 0);
    Native::FrameIntegrityAccumulator source;
    source.begin(Native::integrityCollectionEpoch(), 1);
    auto red = U::probe({1, 0, 0, 1}, .25f, 3);
    U::scissor(red, 0, 0, U::extent / 2, U::extent);
    std::vector<SimpleMesh> first{U::clear(U::extent, .25f, 3), U::command(red)};
    for (auto &m : first) source.record(Native::FrameIntegrityOutcome::accepted);
    Native::PreviewFramePart part;
    part.first = true; part.last = false; part.integrity = source.part(0, false);
    renderer.render(first, part);
    const auto active = renderer.constantArenaInfo();
    U::Batch last;
    auto green = U::probe({0, 1, 0, 1}, .25f, 3);
    green.constants.references[0][2] = 255;
    green.constants.vectors[255] = {0, 1, 0, 1};
    U::scissor(green, U::extent / 2, 0, U::extent, U::extent);
    U::query(last, fallback ? std::vector<Native::WorldDraw>{green, green}
                           : std::vector<Native::WorldDraw>{green},
             (fallback ? 2 : 1) * U::extent * U::extent / 2);
    U::present(last);
    for (auto &m : last.commands) source.record(Native::FrameIntegrityOutcome::accepted);
    part.first = false; part.last = true; part.integrity = source.part(1, true);
    renderer.render(last.commands, part);
    const auto final = renderer.constantArenaInfo();
    if (!std::strcmp(policy, "1") && !fallback)
        require(active.activeBytes == 16384 && final.activeBytes == 16384 && final.pagesAllocated == 1 &&
                    final.appliedBindings == 2 && final.copyBytes == 8192,
                "Partial packets must share actual command arena without resetting its cursor");
    if (fallback)
        require(final.appliedBindings == 1 && final.allocationFallbacks == 1 &&
                    final.capFallbacks == (final.cacheEffective ? 0 : 1) &&
                    final.legacyUploads == (final.cacheEffective ? 1 : 2) &&
                    final.arenaReuseHits == (final.cacheEffective ? 1 : 0),
                "Actual world commands use allocation and cap equivalent fallbacks");
    renderer.submitToGpu();
    renderer.waitForGpu();
    U::verify(last);
    std::vector<MetalFrameTimings> completed;
    renderer.takeCompletedTimings(completed);
    require(completed.size() == 1 && completed[0].completedFrameId == 1 && completed[0].gpuSucceeded &&
                completed[0].completedIntegrity.complete() && !completed[0].completedIntegrity.reasons,
            "Arena transport retains real complete-frame GPU proof and ordered identity");
    if (fallback)
        require(completed[0].completedIntegrity.counts.fallback == (final.cacheEffective ? 1 : 2),
                "Requested arena failures must retain complete equivalent-fallback GPU receipt");
    const auto pixels = Access::captureTarget(renderer);
    renderer.submitToGpu();
    renderer.waitForGpu();
    for (unsigned y = 0; y != U::extent * scale; ++y)
        for (unsigned x = 0; x != U::extent * scale; ++x) {
            const auto *p = static_cast<const uint8_t *>(pixels.bytes.contents) + y * pixels.rowBytes + x * 4;
            require(p[0] == (x < U::extent * scale / 2 ? 255 : 0) &&
                        p[1] == (x < U::extent * scale / 2 ? 0 : 255) && !p[2] && p[3] == 255,
                    "Partial packet transport must preserve red first bank and green tail255 second bank");
        }
    ledger(renderer.constantArenaInfo());
}
inline void threeWorldMatrices() {
    Policy setting("1");
    struct Collection {
        Collection() { require(!Native::integrityCollectionEpoch(), "Held world epoch isolation");
                       Native::setFrameIntegrityCollectionEnabled(true); }
        ~Collection() { Native::setFrameIntegrityCollectionEnabled(false); }
    } collection;
    NSView *view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 16, 16)];
    EnginePreviewMetal renderer((__bridge void *)view, 16, 16);
    Access::configure(renderer, 3 * 4096, 4096);
    ReleaseEvent release{Access::makeEvent(renderer)};
    require(release.event, "Held world shared event");
    Access::holdCommand(renderer, release.event, 1);
    std::vector<Access::ColorCapture> pixels;
    std::vector<U::Batch> frames;
    constexpr float xScales[]{.5f, 1, .25f}, yScales[]{1, .5f, .25f};
    for (unsigned n = 0; n != 3; ++n) {
        U::Batch batch;
        batch.commands.push_back(U::clear(16, .25f, 3));
        Native::EngineVector color{};
        color[n] = color[3] = 1;
        auto draw = U::probe(color, .25f, 3);
        draw.constants.vectors[0][0] = xScales[n];
        draw.constants.vectors[1][1] = yScales[n];
        draw.constants.references[0][2] = 255;
        draw.constants.vectors[255] = color;
        U::query(batch, {draw}, n == 2 ? 16 : 128);
        U::present(batch);
        Native::FrameIntegrityAccumulator source;
        source.begin(Native::integrityCollectionEpoch(), n + 1);
        for (auto &m : batch.commands) source.record(Native::FrameIntegrityOutcome::accepted);
        Native::PreviewFramePart packet;
        packet.integrity = source.part(0, true);
        renderer.render(batch.commands, packet);
        pixels.push_back(Access::captureTarget(renderer));
        frames.push_back(std::move(batch));
        renderer.submitToGpu();
    }
    const auto held = renderer.constantArenaInfo();
    require(held.inFlightBytes == 3 * 4096 && !held.poolBytes && !held.completedPages &&
                held.appliedBindings == 3 && !held.pagesReused,
            "Three original world matrix frames must really overlap without page reuse");
    release.signal();
    renderer.waitForGpu();
    std::vector<MetalFrameTimings> complete;
    renderer.takeCompletedTimings(complete);
    require(complete.size() == 3, "Three world arena GPU completion records");
    for (unsigned n = 0; n != 3; ++n) {
        U::verify(frames[n]);
        require(complete[n].completedFrameId == n + 1 && complete[n].gpuSucceeded &&
                    complete[n].completedIntegrity.complete(), "Held world ordered complete GPU proofs");
        for (unsigned y = 0; y != 16; ++y)
            for (unsigned x = 0; x != 16; ++x) {
                const bool covered = n == 0 ? (x >= 4 && x < 12)
                                   : n == 1 ? (y >= 4 && y < 12)
                                            : (x >= 6 && x < 10 && y >= 6 && y < 10);
                const auto *p = static_cast<const uint8_t *>(pixels[n].bytes.contents) + y * pixels[n].rowBytes + x * 4;
                for (unsigned c = 0; c != 4; ++c)
                    require(p[c] == ((c == 3 || (covered && c == n)) ? 255 : 0),
                            "Held original vertex matrices/colors/tail255 must remain unique per actual command");
            }
    }
    ledger(renderer.constantArenaInfo());
}
inline void run() {
    CachePolicy cache("0");
    for (const char *policy : {"0", "invalid", "1"}) transport(policy);
    staleShadowAndCap();
    threeInFlight();
    threeWorldMatrices();
    for (unsigned scale : {1u, 2u})
        for (const char *policy : {"0", "1"}) partialWorld(policy, scale);
    partialWorld("1", 1, true);
}
inline void cacheTransport() {
    CachePolicy cache("1");
    Policy setting("1");
    NSView *view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 16, 16)];
    EnginePreviewMetal renderer((__bridge void *)view, 16, 16);
    Access::configure(renderer, 32768, 8192);
    setenv("DARK_METAL_VERTEX_CONSTANT_ARENA_CACHE", "0", 1); // Factory snapshot remains effective.
    std::vector<Access::Bank> expected{bank(400), bank(400)};
    auto next = expected.back(); next[0] ^= 0x80000000u; // Only +0/-0 changes.
    expected.push_back(next); expected.push_back(next);
    next[1] ^= 1; // Only a NaN payload bit changes.
    expected.push_back(next); expected.push_back(next);
    next[1023] ^= 0xff000000u; // Only final byte4095 changes.
    expected.push_back(next); expected.push_back(next);
    for (unsigned n = 0; n != 4; ++n) expected.push_back(next);
    const auto capture = Access::encode(renderer, expected, {0,0,0,0,0,0,0,0,3,1,2,0});
    const auto info = renderer.constantArenaInfo();
    require(info.cacheRequested && info.cacheEffective && info.appliedBindings == 7 &&
                info.arenaReuseHits == 5 && info.copyBytes == 7 * 4096 && info.pagesAllocated == 4 &&
                info.cacheCompareBytes == info.cacheComparisons * 4096 && !info.legacyCalls &&
                capture.offsets == std::vector<uint64_t>{0,0,4096,4096,0,0,4096,4096,0,4096,0,0},
            "Fresh full-bit cache must reuse identical NaNs but upload sign/payload/final-byte changes and invalidate boundaries");
    renderer.submitToGpu(); renderer.waitForGpu();
    check(capture, expected); ledger(renderer.constantArenaInfo());
}
inline void cacheLegacyTransitions() {
    CachePolicy cache("1");
    Policy setting("1");
    NSView *view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 16, 16)];
    EnginePreviewMetal renderer((__bridge void *)view, 16, 16);
    Access::configure(renderer, 4096, 4096, 1);
    const std::vector<Access::Bank> expected{bank(11),bank(11),bank(22),bank(11),bank(22),bank(22)};
    const auto capture = Access::encode(renderer, expected);
    const auto info = renderer.constantArenaInfo();
    require(info.appliedBindings == 1 && !info.arenaReuseHits && info.legacyReuseHits == 2 &&
                info.allocationFallbacks == 1 && info.capFallbacks == 2 && info.legacyUploads == 3 &&
                info.legacyHits == 2 && capture.offsets == std::vector<uint64_t>{UINT64_MAX,UINT64_MAX,0,UINT64_MAX,UINT64_MAX,UINT64_MAX},
            "Cache must preserve actual legacy hits and never reuse arenaB after legacyC overwrites slot0");
    renderer.submitToGpu(); renderer.waitForGpu();
    check(capture, expected); ledger(renderer.constantArenaInfo());
}
inline void recycledCache() {
    CachePolicy cache("1");
    Policy setting("1");
    NSView *view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 16, 16)];
    EnginePreviewMetal renderer((__bridge void *)view, 16, 16);
    Access::configure(renderer, 4096, 4096);
    for (unsigned command = 0; command != 3; ++command) {
        const std::vector<Access::Bank> expected{bank(command == 2 ? 501 : 500)};
        const auto capture = Access::encode(renderer, expected);
        require(renderer.constantArenaInfo().appliedBindings == command + 1 &&
                    !renderer.constantArenaInfo().arenaReuseHits && capture.offsets[0] == 0,
                "New command must upload/rebind even identical prior bank before recycled-page reuse");
        renderer.submitToGpu(); renderer.waitForGpu();
        check(capture, expected);
    }
    require(renderer.constantArenaInfo().pagesAllocated == 1 && renderer.constantArenaInfo().pagesReused == 2,
            "Recycled cache witness really reuses one completed resource");
    ledger(renderer.constantArenaInfo());
}
inline void runCache() {
    CachePolicy cache("1");
    transport("0"); transport("invalid"); // Cache requires an enabled arena.
    { CachePolicy invalid("invalid"); transport("1"); }
    cacheTransport();
    cacheLegacyTransitions();
    recycledCache();
    threeInFlight(true); // Identical banks across three genuinely held commands.
    threeWorldMatrices();
    for (unsigned scale : {1u, 2u}) partialWorld("1", scale);
    partialWorld("1", 1, true);
}
} // namespace DarkRecomp::MetalVertexConstantArenaRegression
