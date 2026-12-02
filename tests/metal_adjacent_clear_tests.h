#pragma once
#include "metal_unused_depth_tests.h"
#include "renderer/engine/display_gamma.h"
#include "runtime/native/frame_integrity.h"
#include "runtime/native/graphics_settings.h"
#include <map>
#include <optional>

namespace DarkRecomp::MetalAdjacentClearRegression {
using namespace Native;
namespace U = MetalUnusedDepthRegression;
constexpr unsigned extent = U::extent, screen = extent * 2;
constexpr uint32_t red = 0xff0000ffu, green = 0xff00ff00u, blue = 0xffff0000u;
inline WorldSurfaceBinding colorBinding(unsigned tile = 0x61) { return {0x80, tile, true}; }
inline WorldSurfaceBinding depthBinding() { return {0x80, 0x62, true}; }
struct Environment {
    struct Entry { const char *key; std::optional<std::string> value; };
    std::array<Entry, 3> entries{{{"DARK_METAL_ADJACENT_CLEAR_FUSION", {}},
                                  {"DARK_METAL_OMIT_UNUSED_DEPTH", {}},
                                  {"DARK_METAL_RETAIN_DEPTH_COLOR", {}}}};
    Environment() {
        for (auto &e : entries)
            if (const auto *s = std::getenv(e.key)) e.value = s;
        setenv("DARK_METAL_OMIT_UNUSED_DEPTH", "0", 1);
        setenv("DARK_METAL_RETAIN_DEPTH_COLOR", "0", 1);
    }
    ~Environment() {
        for (const auto &e : entries)
            if (e.value) setenv(e.key, e.value->c_str(), 1); else unsetenv(e.key);
    }
};
struct Collection {
    explicit Collection(bool enabled) {
        U::require(!integrityCollectionEpoch(), "Adjacent-clear fixture needs an isolated epoch");
        setFrameIntegrityCollectionEnabled(enabled);
    }
    ~Collection() { setFrameIntegrityCollectionEnabled(false); }
};
struct Assets {
    std::map<float, std::shared_ptr<StoredGeometry>> geometries;
    WorldDraw draw(EngineVector color, float depth = .25f, bool probe = false, uint8_t stencil = 3) {
        auto d = probe ? U::probe(color, depth, stencil) : U::draw(color, depth);
        auto &g = geometries[depth];
        if (!g) g = U::geometry(depth);
        d.geometry = {g, g, 0, 6};
        d.surfaceBindings[0] = colorBinding();
        d.surfaceBindings[4] = depthBinding();
        return d;
    }
};
inline SimpleMesh clear(unsigned flags = 49, unsigned size = extent, float depth = .75f,
                        uint32_t stencil = 7, EngineVector color = {1, 0, 0, 1}) {
    auto c = std::make_shared<WorldClear>(*U::clear(size, depth, stencil).worldClear);
    c->flags = flags;
    c->color = color;
    c->surfaceBindings[0] = colorBinding();
    c->surfaceBindings[4] = depthBinding();
    c->rectangle = std::array<int32_t, 4>{0, 0, int32_t(size), int32_t(size)};
    SimpleMesh m;
    m.worldClear = c;
    return m;
}
inline SimpleMesh resolve(unsigned size = extent, unsigned object = 9290,
                          WorldSurfaceBinding binding = colorBinding()) {
    auto r = std::make_shared<WorldResolve>();
    r->targets[0] = U::colorTarget;
    r->surfaceBindings[0] = binding;
    r->viewport = r->rectangle = {0, 0, size, size};
    r->destination = {object, object + 1, size, size, 6, 0};
    SimpleMesh m;
    m.worldResolve = r;
    return m;
}
inline SimpleMesh display(const SimpleMesh &r) {
    SimpleMesh m;
    m.worldPresent = std::make_shared<WorldTexture>(r.worldResolve->destination);
    return m;
}
inline void finish(U::Batch &b, unsigned size = extent) {
    auto r = resolve(size);
    b.commands.push_back(r);
    b.commands.push_back(display(r));
}
inline void startQuery(U::Batch &b, uint64_t expected, SimpleMesh &end) {
    auto q = std::make_shared<WorldQuery>();
    q->result = std::make_shared<WorldQueryResult>();
    SimpleMesh begin;
    begin.worldQuery = end.worldQuery = q;
    begin.worldQueryBegin = true;
    b.commands.push_back(begin);
    b.queries.push_back({q->result, expected});
}
inline U::Batch probeBatch(Assets &assets, unsigned flags) {
    U::Batch b;
    SimpleMesh end;
    startQuery(b, extent * extent / 2, end);
    b.commands.push_back(clear(flags));
    const float depth = flags & 16 ? .75f : .25f;
    const uint8_t stencil = flags & 32 ? 7 : 3;
    auto d = assets.draw({0, 0, 1, 1}, depth, true, stencil);
    U::scissor(d, extent / 2, 0, extent, extent);
    b.commands.push_back(U::command(d));
    b.commands.push_back(end);
    // Independent negative witnesses: neither a lost depth clear nor a lost
    // stencil clear may accidentally pass the positive probe.
    U::query(b, {assets.draw({1, 1, 0, 1}, .125f, true, stencil)}, 0);
    U::query(b, {assets.draw({1, 1, 0, 1}, depth, true, stencil ^ 1)}, 0);
    finish(b);
    return b;
}
struct Pair {
    std::unique_ptr<EnginePreviewMetal> legacy, fused;
    uint64_t epoch = integrityCollectionEpoch(), nextFrame = 1;
    std::vector<FrameIntegrityProof> expectedA, expectedB;
    std::vector<U::Expected> legacyQueries;
    explicit Pair(unsigned scale, bool retainedColor = false) {
        const auto physical = screen * scale;
        NSView *a = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, physical, physical)];
        NSView *b = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, physical, physical)];
        setenv("DARK_METAL_RETAIN_DEPTH_COLOR", retainedColor ? "1" : "0", 1);
        setenv("DARK_METAL_ADJACENT_CLEAR_FUSION", "0", 1);
        legacy = std::make_unique<EnginePreviewMetal>((__bridge void *)a, physical, physical, scale);
        setenv("DARK_METAL_ADJACENT_CLEAR_FUSION", "1", 1);
        fused = std::make_unique<EnginePreviewMetal>((__bridge void *)b, physical, physical, scale);
        U::require(!legacy->adjacentClearInfo().requested && fused->adjacentClearInfo().requested,
                   "Adjacent-clear policy must be captured per renderer, independently of epoch");
    }
    PreviewFramePart part(FrameIntegrityAccumulator &source, unsigned index, bool first, bool last) {
        PreviewFramePart p;
        p.first = first;
        p.last = last;
        if (epoch) p.integrity = source.part(index, last);
        return p;
    }
    FrameIntegrityProof send(EnginePreviewMetal &r, const U::Batch &batch, bool complete) {
        FrameIntegrityAccumulator source;
        if (epoch) {
            source.begin(epoch, nextFrame);
            for (size_t i = 0; i < batch.commands.size(); ++i)
                source.record(FrameIntegrityOutcome::accepted);
        }
        r.render(batch.commands, part(source, 0, true, true));
        if (epoch)
            U::require(!r.frameIntegrity().sealed, "Unsubmitted clear/draw tail must remain unsealed");
        r.submitToGpu();
        const auto proof = r.frameIntegrity();
        if (epoch)
            U::require(proof.epoch == epoch && proof.frameId == nextFrame && proof.sealed &&
                           proof.counts.balanced() && !proof.counts.outstanding && proof.complete() == complete,
                       "Adjacent clear lost work, a ticket, or its exact logical frame receipt");
        return proof;
    }
    void send(const U::Batch &a, const U::Batch &b, bool complete = true) {
        expectedA.push_back(send(*legacy, a, complete));
        expectedB.push_back(send(*fused, b, complete));
        if (epoch) {
            const auto &x = expectedA.back(), &y = expectedB.back();
            U::require(x.reasons == y.reasons && x.counts.attempted == y.counts.attempted &&
                           x.counts.accepted == y.counts.accepted && x.counts.rejected == y.counts.rejected &&
                           x.counts.unknown == y.counts.unknown && x.counts.safeEmpty == y.counts.safeEmpty,
                       "Fusion changed intended operation accounting rather than only encoder placement");
        }
        ++nextFrame;
    }
    U::Batch independentQueries(const U::Batch &b) {
        U::Batch clone = b;
        clone.queries.clear();
        std::map<const WorldQuery *, std::shared_ptr<WorldQuery>> queries;
        std::map<const WorldQueryResult *, std::shared_ptr<WorldQueryResult>> results;
        for (auto &m : clone.commands)
            if (m.worldQuery) {
                auto &q = queries[m.worldQuery.get()];
                if (!q) {
                    q = std::make_shared<WorldQuery>();
                    q->result = std::make_shared<WorldQueryResult>();
                    results.emplace(m.worldQuery->result.get(), q->result);
                }
                m.worldQuery = q;
            }
        for (const auto &e : b.queries)
            clone.queries.push_back({results.at(e.result.get()), e.samples});
        return clone;
    }
    void send(const U::Batch &b, bool complete = true) {
        auto a = independentQueries(b);
        legacyQueries.insert(legacyQueries.end(), a.queries.begin(), a.queries.end());
        send(a, b, complete);
    }
    void pixels(const U::Batch &a, const U::Batch &b, std::optional<uint32_t> left = {},
                std::optional<uint32_t> right = {}) {
        legacy->waitForGpu();
        fused->waitForGpu();
        U::verify(a);
        U::verify(b);
        for (const auto &q : legacyQueries)
            U::require(q.result->samples.load() == q.samples,
                       "Original-path query control must be independently observed");
        for (unsigned y = 0; y < legacy->renderHeight(); ++y)
            for (unsigned x = 0; x < legacy->renderWidth(); ++x) {
                const auto pa = legacy->readPixel(x, y), pb = fused->readPixel(x, y);
                U::require(pa == pb, "Adjacent full-clear changed an actual resolved RGBA8 byte/edge");
                if (left && right) {
                    const unsigned lx = x / legacy->renderScale(), ly = y / legacy->renderScale();
                    const auto expected = lx >= extent || ly >= extent ? 0xff000000u
                                        : lx < extent / 2 ? *left : *right;
                    U::require(pb == expected, "Clear/depth/stencil pixel witness did not execute correctly");
                }
            }
    }
    void pixels(const U::Batch &b, std::optional<uint32_t> left = {}, std::optional<uint32_t> right = {}) {
        pixels(b, b, left, right);
    }
    void completions() {
        for (auto pair : {std::pair{legacy.get(), &expectedA}, std::pair{fused.get(), &expectedB}}) {
            pair.first->waitForGpu();
            std::vector<MetalFrameTimings> done;
            pair.first->takeCompletedTimings(done);
            U::require(done.size() == pair.second->size(), "Clear helpers invented/lost logical GPU completions");
            for (size_t i = 0; i < done.size(); ++i) {
                const auto &expected = (*pair.second)[i];
                const auto &actual = done[i].completedIntegrity;
                U::require(done[i].completedFrameId == i + 1 && done[i].submittedFrameId == i + 1 &&
                               done[i].gpuSucceeded && !done[i].droppedCompletionRecords,
                           "Adjacent-clear GPU completion order/status changed");
                U::require(actual.epoch == expected.epoch && actual.frameId == expected.frameId &&
                               actual.complete() == expected.complete() && actual.reasons == expected.reasons &&
                               actual.counts.attempted == expected.counts.attempted &&
                               actual.counts.outstanding == expected.counts.outstanding,
                           "Submitted clear proof changed after asynchronous GPU completion");
            }
        }
    }
    void split(const U::Batch &batch, size_t boundary) {
        auto first = independentQueries(batch);
        legacyQueries.insert(legacyQueries.end(), first.queries.begin(), first.queries.end());
        const auto splitOne = [&](EnginePreviewMetal &r, const U::Batch &b) {
            FrameIntegrityAccumulator source;
            if (epoch) source.begin(epoch, nextFrame);
            if (epoch)
                for (size_t i = 0; i < boundary; ++i) source.record(FrameIntegrityOutcome::accepted);
            r.render({b.commands.begin(), b.commands.begin() + boundary}, part(source, 0, true, false));
            U::require(r.frameInProgress() && !r.frameIntegrity().sealed &&
                           !r.frameIntegrity().counts.outstanding,
                       "A batch-ending clear must already be encoded, without cross-part pending work");
            if (epoch)
                for (size_t i = boundary; i < b.commands.size(); ++i)
                    source.record(FrameIntegrityOutcome::accepted);
            r.render({b.commands.begin() + boundary, b.commands.end()}, part(source, 1, false, true));
            r.submitToGpu();
            const auto proof = r.frameIntegrity();
            if (epoch)
                U::require(proof.complete() && proof.frameId == nextFrame,
                           "Split clear/draw lost its original packet order/receipt");
            return proof;
        };
        expectedA.push_back(splitOne(*legacy, first));
        expectedB.push_back(splitOne(*fused, batch));
        ++nextFrame;
    }
    void exception(Assets &assets) {
        const auto one = [&](EnginePreviewMetal &r) {
            FrameIntegrityAccumulator source;
            if (epoch) source.begin(epoch, nextFrame);
            auto d = assets.draw({0, 0, 1, 1}, .75f);
            d.fragmentName = "__DarkAdjacentClearUnsupportedFixture";
            const std::vector<SimpleMesh> head{clear(), U::command(d)};
            if (epoch)
                for (const auto &m : head) { (void)m; source.record(FrameIntegrityOutcome::accepted); }
            bool caught = false;
            try { r.render(head, part(source, 0, true, false)); }
            catch (const std::runtime_error &) { caught = true; }
            U::require(caught && !r.frameIntegrity().complete(),
                       "Exceptional world draw must never certify its unperformed work");
            U::Batch tail;
            finish(tail);
            if (epoch)
                for (const auto &m : tail.commands) { (void)m; source.record(FrameIntegrityOutcome::accepted); }
            r.render(tail.commands, part(source, 1, false, true));
            r.submitToGpu();
            const auto proof = r.frameIntegrity();
            if (epoch)
                U::require(!proof.complete() && proof.counts.unknown && !proof.counts.outstanding &&
                               proof.frameId == nextFrame,
                           "A successful tail must not erase a thrown draw or strand a clear ticket");
            return proof;
        };
        expectedA.push_back(one(*legacy));
        expectedB.push_back(one(*fused));
        ++nextFrame;
    }
};
inline void poison(Pair &p) {
    U::Batch b;
    b.commands.push_back(clear(49, extent, .25f, 3, {0, 1, 0, 1}));
    finish(b); // No adjacent draw: retain actual poisoned color/depth/stencil.
    p.send(b);
}
inline void runMode(bool collection, unsigned scale) {
    Collection epoch(collection);
    Pair p(scale);
    Assets assets;
    U::Batch warm;
    warm.commands.push_back(clear(49, extent, .25f, 3, {0, 1, 0, 1}));
    // Initialize/cache every intended positive vertex source before testing
    // fusion; a cache miss is deliberately an original-path barrier.
    for (float depth : {.125f, .25f, .5f, .75f})
        warm.commands.push_back(U::command(assets.draw({0, 1, 0, 1}, depth)));
    auto alternate = clear(1);
    auto alternateClear = std::make_shared<WorldClear>(*alternate.worldClear);
    alternateClear->surfaceBindings[0] = colorBinding(0x63);
    alternate.worldClear = alternateClear;
    warm.commands.push_back(alternate);
    finish(warm);
    p.send(warm);
    p.pixels(warm, green, green);

    for (unsigned flags : {1u, 16u, 32u, 17u, 33u, 48u, 49u}) {
        poison(p);
        const auto before = p.fused->adjacentClearInfo();
        auto a = probeBatch(assets, flags), b = probeBatch(assets, flags);
        p.send(a, b);
        p.pixels(a, b, flags & 1 ? red : green, blue);
        const auto after = p.fused->adjacentClearInfo();
        U::require(after.fusedEvents == before.fusedEvents + 1 &&
                       after.fallbackEvents == before.fallbackEvents &&
                       after.fusedColor == before.fusedColor + unsigned(bool(flags & 1)) &&
                       after.fusedDepth == before.fusedDepth + unsigned(bool(flags & 16)) &&
                       after.fusedStencil == before.fusedStencil + unsigned(bool(flags & 32)) &&
                       after.lastFrameId == p.nextFrame - 1,
                   "A known clear aspect was not fused exactly once, independently of integrity enablement");
    }
    // A real fragment-less depth caster uses only the depth/stencil resource;
    // later Equal probes independently inspect written and untouched halves.
    poison(p);
    U::Batch depthOnly;
    SimpleMesh depthEnd;
    startQuery(depthOnly, extent * extent / 2, depthEnd);
    depthOnly.commands.push_back(clear(48));
    auto caster = assets.draw({}, .5f);
    caster.material = WorldMaterial::depth;
    caster.fragmentName.clear();
    U::put(caster.attributes.data() + 92, 4);
    U::scissor(caster, 0, 0, extent / 2, extent);
    depthOnly.commands.push_back(U::command(caster));
    depthOnly.commands.push_back(depthEnd);
    auto written = assets.draw({0, 0, 1, 1}, .5f, true, 7);
    U::scissor(written, 0, 0, extent / 2, extent);
    U::query(depthOnly, {written}, extent * extent / 2);
    auto untouched = assets.draw({1, 0, 0, 1}, .75f, true, 7);
    U::scissor(untouched, extent / 2, 0, extent, extent);
    U::query(depthOnly, {untouched}, extent * extent / 2);
    finish(depthOnly);
    auto depthBefore = p.fused->adjacentClearInfo();
    p.send(depthOnly);
    p.pixels(depthOnly, blue, red);
    U::require(p.fused->adjacentClearInfo().fusedEvents == depthBefore.fusedEvents + 1,
               "A full depth/stencil clear should fuse with the actual noFS attachment");

    // Check the clear-store/load precision boundary, not only overwrites.
    // HDR cancellation magnifies a hypothetical unquantized tile-clear value;
    // the ordinary normalized case also probes nonbinary clear/blend values.
    for (bool hdr : {false, true}) {
        poison(p);
        U::Batch blend;
        SimpleMesh end;
        startQuery(blend, extent * extent / 2, end);
        const EngineVector clearColor = hdr ? EngineVector{256.12553f, 128.06277f, 64.03139f, .33339f}
                                            : EngineVector{.100031f, .33339f, .50027f, .71737f};
        blend.commands.push_back(clear(1, extent, .25f, 3, clearColor));
        auto d = assets.draw(hdr ? EngineVector{-256, -128, -64, .125f}
                                 : EngineVector{.07113f, .17319f, .03137f, .11713f}, .25f, true, 3);
        U::put(d.attributes.data() + 92, 0x110400a); // RGB/alpha writes, stencil/depth tests, Add blend.
        d.attributes[96] = 3;
        d.attributes[144] = d.attributes[145] = 2; // One*source + One*destination.
        U::scissor(d, extent / 2, 0, extent, extent);
        blend.commands.push_back(U::command(d));
        blend.commands.push_back(end);
        finish(blend);
        auto stats = p.fused->adjacentClearInfo();
        p.send(blend);
        p.pixels(blend);
        U::require(p.fused->adjacentClearInfo().fusedEvents == stats.fusedEvents + 1,
                   "Nonbinary clear followed by blending did not exercise actual fusion");
        const auto x = (extent * 3 / 4) * scale, y = (extent / 2) * scale;
        const auto control = p.legacy->readPixel(x, y);
        U::require((control & 255) > 0 && (control & 255) < 200,
                   "Blend cancellation control must produce an unsaturated nonzero color");
    }
    // Completed storage identity takes precedence over temporary object IDs.
    poison(p);
    auto alias = probeBatch(assets, 49);
    auto aliasDraw = std::make_shared<WorldDraw>(*alias.commands[2].world);
    aliasDraw->targets[0] += 100;
    aliasDraw->targets[4] += 100;
    alias.commands[2].world = aliasDraw;
    auto before = p.fused->adjacentClearInfo();
    p.send(alias);
    p.pixels(alias, red, blue);
    U::require(p.fused->adjacentClearInfo().fusedEvents == before.fusedEvents + 1,
               "Equivalent completed physical attachments must match despite descriptor-object aliases");

    for (unsigned kind = 0; kind != 12; ++kind) {
        poison(p);
        auto b = probeBatch(assets, 49);
        auto d = std::make_shared<WorldDraw>(*b.commands[2].world);
        auto c = std::make_shared<WorldClear>(*b.commands[1].worldClear);
        bool complete = true;
        if (kind == 0) { // Partial rectangle: preserve exact partial clear/query exclusion.
            c->rectangle = std::array<int32_t, 4>{0, 0, extent / 2, extent};
            U::scissor(*d, 0, 0, extent / 2, extent);
        } else if (kind == 1) { // Same original object, different physical color storage.
            c->flags = 1;
            d->surfaceBindings[0] = colorBinding(0x63);
            d->geometry = assets.draw({}, .25f).geometry;
            d->attributes[124] = 3;
        } else if (kind == 2) { // Rejected draw before begin: clear still must execute.
            d->geometry.vertices.reset();
            b.queries[0].samples = 0;
            complete = false;
        } else if (kind == 3) { // Empty indexed work must flush the original clear.
            d->geometry.indexCount = 0;
            b.queries[0].samples = 0;
        } else if (kind == 4) { // Empty clip must not strand a clear intent.
            U::scissor(*d, 8, 8, 8, 8);
            b.queries[0].samples = 0;
        } else if (kind == 5) { // A fresh immutable image/mipmap helper is a barrier.
            d->fragmentName = "MRenderXenon_Attrib_TexEnvMode01";
            auto image = std::make_shared<ColorImage>();
            image->width = image->height = 2;
            for (unsigned i = 0; i < 4; ++i)
                image->pixels.insert(image->pixels.end(), {0, 0, 255, 255});
            d->textures[0] = image;
            d->textureObjects[0] = {9360, 9361, 2, 2, 6, 0};
            d->samplers[0].valid = true;
            d->samplers[0].address.fill(2);
        } else if (kind == 6) { // Nonadjacent state command: never defer across it.
            SimpleMesh state;
            state.displayGamma = std::make_shared<DisplayGamma>();
            b.commands.insert(b.commands.begin() + 2, state);
        } else if (kind == 7) { // New geometry uploads cannot cross the deferred clear.
            auto g = U::geometry(.75f);
            d->geometry = {g, g, 0, 6};
        } else if (kind == 8) { // Multiple color clears must retain every original target.
            c->targets[1] = U::colorTarget + 200;
            c->surfaceBindings[1] = colorBinding(0x63);
            auto observed = resolve(extent, 9380, colorBinding(0x63));
            b.commands.push_back(observed);
            b.commands.push_back(display(observed));
        } else if (kind == 9) { // No index storage must be fetched or allocated for zero work.
            d->geometry.indices = std::make_shared<StoredGeometry>();
            d->geometry.firstIndex = d->geometry.indexCount = 0;
            b.queries[0].samples = 0;
        } else if (kind == 10) { // An invalid subset is not certified by a zero-count early return.
            d->geometry.firstIndex = uint32_t(d->geometry.indices->indices.size() + 1);
            d->geometry.indexCount = 0;
            b.queries[0].samples = 0;
            complete = false;
        } else { // Zero work retains the required attachment validation.
            d->geometry.indexCount = 0;
            d->targets[0] = d->targets[4] = 0;
            b.queries[0].samples = 0;
            complete = false;
        }
        b.commands[1].worldClear = c;
        b.commands[kind == 6 ? 3 : 2].world = d;
        before = p.fused->adjacentClearInfo();
        p.send(b, complete);
        if (p.epoch && (kind == 3 || kind == 9))
            U::require(p.expectedA.back().counts.safeEmpty == 1 &&
                           p.expectedB.back().counts.safeEmpty == 1,
                       "Zero-index work must record one safe-empty outcome without a Metal draw");
        if (kind == 8) p.pixels(b, red, red); else p.pixels(b);
        const auto after = p.fused->adjacentClearInfo();
        U::require(after.fusedEvents == before.fusedEvents,
                   "An unsupported/observed/empty/rejected adjacent clear bypassed original fallback");
        U::require(kind == 6 ? after.adjacentPairs == before.adjacentPairs
                            : after.fallbackEvents == before.fallbackEvents + 1,
                   "Adjacent-clear fallback must be visible and classified once");
    }

    poison(p);
    auto split = probeBatch(assets, 49);
    before = p.fused->adjacentClearInfo();
    p.split(split, 2); // First packet ends at clear; second begins at WorldDraw.
    p.pixels(split, red, blue);
    U::require(p.fused->adjacentClearInfo().adjacentPairs == before.adjacentPairs,
               "Adjacent clear fusion must never join commands from separate source packets");

    // A resolve between clear and draw observes the clear, even if the later
    // draw would overwrite it. Present the saved copy to prove ordering.
    poison(p);
    U::Batch observer;
    observer.commands.push_back(clear());
    auto saved = resolve(extent, 9390);
    observer.commands.push_back(saved);
    observer.commands.push_back(U::command(assets.draw({0, 0, 1, 1}, .75f)));
    observer.commands.push_back(display(saved));
    before = p.fused->adjacentClearInfo();
    p.send(observer);
    p.pixels(observer, red, red);
    U::require(p.fused->adjacentClearInfo().adjacentPairs == before.adjacentPairs,
               "A clear must be observable by a resolve before any subsequent world draw");

    // Three complete frames in flight retain distinct clear values/receipts.
    std::array<U::Batch, 3> queued;
    for (unsigned i = 0; i != queued.size(); ++i) {
        queued[i] = probeBatch(assets, 49);
        const float depth = .25f * float(i + 1);
        const uint8_t stencil = uint8_t(3 + i * 2);
        auto c = std::make_shared<WorldClear>(*queued[i].commands[1].worldClear);
        c->depth = depth;
        c->stencil = stencil;
        c->color = i & 1 ? EngineVector{0, 1, 0, 1} : EngineVector{1, 0, 0, 1};
        queued[i].commands[1].worldClear = c;
        auto d = std::make_shared<WorldDraw>(assets.draw({0, 0, 1, 1}, depth, true, stencil));
        U::scissor(*d, extent / 2, 0, extent, extent);
        queued[i].commands[2].world = d;
        p.send(queued[i]);
    }
    p.pixels(queued.back(), red, blue);
    for (const auto &b : queued) U::verify(b);

    // Flush on a thrown pre-encoder shader selection, then intentionally
    // finish the source packet: output clear survives, failed receipt stays.
    poison(p);
    before = p.fused->adjacentClearInfo();
    p.exception(assets);
    U::Batch noQueries;
    p.pixels(noQueries, red, red);
    U::require(p.fused->adjacentClearInfo().drawEndFallbacks == before.drawEndFallbacks + 1,
               "An exception before begin must execute the original pending clear");

    // Growth must clear the old extent BEFORE initialization/copy to a larger
    // resource. New edges must retain their own zero depth/stencil/color.
    poison(p);
    U::Batch growth;
    growth.commands.push_back(clear());
    auto empty = assets.draw({1, 1, 1, 1}, .5f);
    empty.viewport = {0, 0, screen, screen};
    U::scissor(empty, 0, 0, 0, 0);
    growth.commands.push_back(U::command(empty));
    auto old = assets.draw({0, 1, 0, 1}, .75f, true, 7);
    old.viewport = {0, 0, screen, screen};
    U::scissor(old, 0, 0, extent, extent);
    U::query(growth, {old}, extent * extent);
    auto added = assets.draw({0, 0, 1, 1}, 0, true, 0);
    added.viewport = {0, 0, screen, screen};
    U::scissor(added, extent, 0, screen, extent);
    U::query(growth, {added}, extent * extent);
    finish(growth, screen);
    before = p.fused->adjacentClearInfo();
    p.send(growth);
    p.pixels(growth);
    U::require(p.fused->adjacentClearInfo().growthFallbacks == before.growthFallbacks + 1,
               "Surface growth must flush the old-resource clear before copy/initialization");
    p.completions();
    U::require(!p.legacy->adjacentClearInfo().fusedEvents,
               "Disabled policy must preserve original standalone clears");
}
inline void runRetainedColor() {
    Collection collection(true);
    Pair p(1, true);
    Assets assets;
    U::Batch warm;
    warm.commands.push_back(clear(49, extent, .25f, 3, {0, 1, 0, 1}));
    for (float z : {.5f, .75f})
        warm.commands.push_back(U::command(assets.draw({0, 1, 0, 1}, z)));
    finish(warm);
    p.send(warm);
    poison(p);
    U::Batch b;
    b.commands.push_back(clear());
    auto caster = assets.draw({}, .5f);
    caster.material = WorldMaterial::depth;
    caster.fragmentName.clear();
    U::put(caster.attributes.data() + 92, 0x1100004); // Stale RGBA writes; retained noFS must writeNone.
    U::scissor(caster, 0, 0, extent / 2, extent);
    b.commands.push_back(U::command(caster)); // No active query: retained-color path is eligible.
    auto written = assets.draw({0, 0, 1, 1}, .5f, true, 7);
    U::scissor(written, 0, 0, extent / 2, extent);
    U::query(b, {written}, extent * extent / 2);
    auto preserved = assets.draw({}, .75f, true, 7);
    U::put(preserved.attributes.data() + 92, 0x4002); // Test untouched depth/stencil without writing color.
    U::scissor(preserved, extent / 2, 0, extent, extent);
    U::query(b, {preserved}, extent * extent / 2);
    finish(b);
    const auto before = p.fused->adjacentClearInfo();
    const auto retainedBefore = p.fused->attachmentInfo().retainedColorDraws;
    p.send(b);
    p.pixels(b, blue, red);
    const auto after = p.fused->adjacentClearInfo();
    U::require(after.fusedEvents == before.fusedEvents + 1 && after.fusedColor == before.fusedColor + 1 &&
                   after.fusedDepth == before.fusedDepth + 1 && after.fusedStencil == before.fusedStencil + 1 &&
                   p.fused->attachmentInfo().retainedColorDraws == retainedBefore + 1,
               "Retained noFS color must consume the real color clear while preserving writeNone");
    p.completions();
}
inline void run() {
    Environment env;
    const auto saved = graphicsSettings();
    struct Restore { GraphicsSettings saved; ~Restore() { setGraphicsSettings(saved); } } restore{saved};
    auto settings = saved;
    settings.antialiasing = AntialiasingMode::Off;
    U::require(setGraphicsSettings(settings), "Select exact adjacent-clear fixture graphics settings");
    runMode(false, 1); // Normal app epoch0 must consume/flush without any ticket.
    runMode(true, 1);
    runMode(true, 2);
    runRetainedColor();
}
} // namespace DarkRecomp::MetalAdjacentClearRegression
inline void runMetalAdjacentClearTests() { DarkRecomp::MetalAdjacentClearRegression::run(); }
