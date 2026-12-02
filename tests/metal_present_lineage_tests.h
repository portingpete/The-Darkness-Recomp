#pragma once
#include "metal_original10_mrt_tests.h"
#include "runtime/native/render_frame_witness.h"

namespace DarkRecomp::MetalPresentLineageRegression {
using namespace Native;
namespace P = MetalDisplayPrecisionRegression;
namespace S = MetalPreclearStencilRegression;
namespace I = MetalInEncoderStencilRegression;
namespace U = MetalUnusedDepthRegression;
namespace F = MetalDisplayFetchRegression;
namespace W = RenderFrameWitness;
using Proof = MetalPresentLineage::Proof;
using S::require;
constexpr uint32_t object = 98500, storage = 0x7400;
inline W::Kind kind(const SimpleMesh &m) {
    return m.displayGamma ? W::Kind::gamma : m.worldQuery ? W::Kind::query :
        m.worldClear ? W::Kind::clear : m.worldResolve ? W::Kind::resolve :
        m.worldPresent ? W::Kind::present : m.world ? W::Kind::draw :
        m.video ? W::Kind::video : W::Kind::legacyGui;
}
// Explicit scalar fixture provenance exercises renderer joins, not original
// SDK execution. The separate runtime suite owns original-hook/body evidence.
struct Stream {
    P::Fixture &f;
    FrameIntegrityAccumulator source;
    W::Accumulator witness;
    W::Owner owner{91, 0x1000, 0x2000, 0x3000};
    uint64_t interval;
    uint32_t index = 0, frontbuffer = object;
    explicit Stream(P::Fixture &value) : f(value), interval(1000 + ++f.frame) {
        source.begin(integrityCollectionEpoch(), f.frame);
    }
    void part(std::vector<SimpleMesh> commands, bool last = false, bool corruptCommand = false) {
        for (auto &m : commands) {
            W::Source s{owner, interval, 0, kind(m), bool(m.worldQuery || m.video)};
            W::Intent intent; witness.start(intent, s, integrityCollectionEpoch(), f.frame);
            m.renderWitness = witness.command(intent, s);
            witness.finish(intent, FrameIntegrityOutcome::accepted);
            source.record(FrameIntegrityOutcome::accepted);
            if (m.worldPresent) frontbuffer = m.worldPresent->object;
        }
        if (corruptCommand && !commands.empty()) ++commands.front().renderWitness.device;
        PreviewFramePart p; p.first = index == 0; p.last = last; p.integrity = source.part(index, last);
        const W::Terminal terminal{owner, interval, interval + 10000, 0x82241DA8, 0, frontbuffer};
        p.renderWitness = witness.part(index++, last, terminal);
        f.renderer->render(commands, p);
        if (last) f.source = source.snapshot();
    }
};
inline SimpleMesh resolve(unsigned source = U::colorTarget, unsigned dest = object,
                          unsigned w = S::extent, unsigned h = S::extent, bool partial = false) {
    auto r = std::make_shared<WorldResolve>(); r->targets[0] = source;
    r->viewport = r->rectangle = {0, 0, w, h};
    if (partial) r->rectangle[2] = w / 2;
    r->destination = {dest, storage, w, h, 54, 0};
    SimpleMesh m; m.worldResolve = r; return m;
}
inline SimpleMesh present(unsigned dest = object, unsigned w = S::extent, unsigned h = S::extent) {
    SimpleMesh m; m.worldPresent = std::make_shared<WorldTexture>(WorldTexture{dest, storage, w, h, 54, 0});
    return m;
}
inline std::vector<SimpleMesh> seed(unsigned w = S::extent, unsigned h = S::extent) {
    auto c = std::make_shared<WorldClear>(*S::clear(S::targets(), 49, .9375f, 3).worldClear);
    c->viewport = {0, 0, w, h};
    auto d = U::draw({0, .25f, 1, 1}, .125f);
    d.targets[0] = U::colorTarget; d.targets[4] = U::depthTarget; d.viewport = {0, 0, w, h};
    U::put(d.attributes.data() + 92, 0x1104006);
    d.attributes[96] = 8; // Always; the raw oracle must distinguish the earlier clear.
    d.attributes[120] = 0x80; // Stencil Always, matching the established S::seed tuple.
    d.attributes[121] = 2; d.attributes[124] = 3; // Replace with the known original reference.
    d.attributes[125] = d.attributes[126] = 255;
    SimpleMesh clear; clear.worldClear = c;
    return {P::gamma(F::ramp(0)), clear, U::command(d)};
}
inline Proof submitted(P::Fixture &f, bool complete) {
    f.submit(); const auto p = f.renderer->presentLineage();
    require(p.enabled && p.schema == 2 && p.sealed && p.epoch == f.source.epoch && p.frameId == f.frame &&
                p.complete == complete, "Lineage seal must describe this exact actual logical frame");
    if (complete) {
        require(!p.reasons && p.intervalOccurrence == 1000 + f.frame && p.producerTid == 91 &&
                    p.context == 0x1000 && p.base == 0x2000 && p.device == 0x3000 &&
                    p.terminalSwapOccurrence == p.intervalOccurrence + 10000 &&
                    p.colorDrawCommands && p.sourceColorClears <= p.colorClearCommands &&
                    p.sourceColorDraws && p.resolveCommands && p.presentCommands == 1 &&
                    p.source.allocation && p.resolved.allocation && p.target.allocation &&
                    p.source.allocation != p.resolved.allocation && p.source.allocation != p.target.allocation &&
                    p.resolved.allocation != p.target.allocation && p.presentObject == object &&
                    p.presentStorage == storage && p.presentFormat == 54 &&
                    p.resolved.key == (uint64_t(object) << 32 | storage) &&
                    p.source.format == 115 && p.resolved.format == 90 && p.target.format == 90,
                "Positive lineage requires immutable current color/resolve/present allocations and source association");
        const auto &d = p.definition; const auto &w = p.writer; const auto &r = p.resolve;
        require(d.wholeDefined && !d.invalidationReasons && d.allocation == p.source.allocation &&
                    d.epoch == p.epoch && d.frameId && d.frameId <= p.frameId &&
                    d.resourceVersion < w.resourceVersion && w.resourceVersion == p.source.version &&
                    w.epoch == p.epoch && w.frameId == p.frameId && w.intervalOccurrence == p.intervalOccurrence &&
                    w.producerTid == p.producerTid && w.context == p.context && w.base == p.base && w.device == p.device &&
                    w.acceptedColorDraws == p.sourceColorDraws && (w.colorWriteMask & 14) &&
                    r.epoch == p.epoch && r.frameId == p.frameId && r.intervalOccurrence == p.intervalOccurrence &&
                    r.encoded && r.fullCopy && !r.reasons && !r.face && !r.mip &&
                    r.region == std::array<uint32_t,4>{0,0,p.source.width,p.source.height} &&
                    r.offset == std::array<uint32_t,2>{0,0} &&
                    p.rawParent.source.allocation == p.source.allocation && p.rawParent.source.version == p.source.version &&
                    p.rawParent.definition.resourceVersion == d.resourceVersion &&
                    p.rawParent.writer.resourceVersion == w.resourceVersion &&
                    p.rawParent.sourceColorDraws == p.sourceColorDraws,
                "Schema2 separates prior defined initialization from current RGB writer and actual complete copy");
    } else require(p.reasons, "Unproved lineage must retain an explicit reason");
    return p;
}
inline void good(P::Fixture &f, bool overwrite = false) {
    Stream stream(f); stream.part(seed());
    auto commands = std::vector<SimpleMesh>{resolve()};
    if (overwrite) {
        auto c = std::make_shared<WorldClear>(*S::clear(S::targets(), 1, 0, 0).worldClear);
        c->color = {1, 0, 0, 1}; SimpleMesh m; m.worldClear = c; commands.push_back(m);
    }
    commands.push_back(present()); stream.part(commands, true);
}
inline void staleAndWrong(unsigned scale) {
    P::Fixture f(S::extent * scale, S::extent * scale, true, scale);
    good(f); const auto initialCapture = f.capture(); const auto a = submitted(f, true); f.wait();
    // A full genuine rerender may reproduce identical pixels; no pixel-change
    // or unique simulation-tick requirement is invented by this proof.
    good(f); const auto repeated = f.capture(); const auto b = submitted(f, true); f.wait();
    require(a.source.allocation == b.source.allocation && a.source.version < b.source.version &&
                a.resolved.allocation == b.resolved.allocation && a.resolved.version < b.resolved.version,
            "Unchanged-state rerender must have actual new accepted color and copy generations");
    F::compare({initialCapture, repeated});
    for (unsigned mode = 0; mode != 6; ++mode) {
        Stream stream(f);
        if (mode == 0) { // Actual depth-only work followed by an old frontbuffer.
            auto d = S::probe(S::targets(), 0, .125f, 3);
            stream.part({U::command(d), present()}, true);
        } else if (mode == 1) { // Current color on another source is unrelated.
            auto commands = seed(); auto c = std::make_shared<WorldClear>(*commands[1].worldClear);
            c->targets[0] += 99; commands[1].worldClear = c;
            commands.push_back(present()); stream.part(commands, true);
        } else if (mode == 2) { // A small current write cannot initialize old pixels.
            auto c = std::make_shared<WorldClear>(*S::clear(S::targets(), 1, 0, 0).worldClear);
            c->rectangle = std::array<int32_t, 4>{0, 0, 4, 4}; SimpleMesh m; m.worldClear = c;
            stream.part({m, U::command(S::probe(S::targets(), 0, .125f, 3)), resolve(), present()}, true);
        } else if (mode == 3) {
            auto commands = seed(); commands.push_back(resolve(U::colorTarget, object, S::extent, S::extent, true));
            commands.push_back(present()); stream.part(commands, true);
        } else if (mode == 4) {
            auto commands = seed(); commands.push_back(resolve()); commands.push_back(present());
            stream.part(commands, true, true); // Real GPU path, intentionally foreign captured device stamp.
        } else {
            auto commands = seed(); commands.push_back(resolve()); commands.push_back(present(object, S::extent + 1));
            stream.part(commands, true); // Correct key, wrong captured dimensions; legacy still copies the real texture.
        }
        const auto cap = f.capture(); const auto bad = submitted(f, false); f.wait();
        require(!bad.complete, "Old/wrong/partial/mixed ancestry cannot be repaired by successful GPU completion");
        if (!mode) require(!bad.colorClearCommands && !bad.colorDrawCommands && !bad.resolveCommands,
                "Depth-only commands and native target initialization never count as original color output");
        (void)cap;
    }
    good(f, true); const auto copiedBeforeClear = f.capture();
    const auto sourceAfterCopy = S::capture(f, S::targets()); const auto final = submitted(f, true); f.wait();
    F::compare({initialCapture, copiedBeforeClear});
    for (unsigned y = 0; y != S::extent * scale; ++y) for (unsigned x = 0; x != S::extent * scale; ++x) {
        std::array<uint16_t, 4> rgba;
        std::memcpy(rgba.data(), static_cast<const uint8_t *>(sourceAfterCopy.color.contents) +
                    y * sourceAfterCopy.colorRowBytes + x * 8, 8);
        require(rgba == std::array<uint16_t, 4>{0x3c00, 0, 0, 0x3c00},
                "Actual source was overwritten red AFTER immutable resolve while presented snapshot stayed unchanged");
    }
    require(f.renderer->presentLineage().source.version == final.source.version,
            "Later readback cannot relabel sealed source ancestry");
}
inline void rejectedEncode() {
    P::Fixture f(S::extent, S::extent, true); Stream stream(f);
    // Reject a real missing source before a complete later chain. No fallback
    // or later good work may repair either the old integrity proof or lineage.
    auto commands = seed(); commands.insert(commands.begin(), resolve(U::colorTarget + 123));
    commands.push_back(resolve()); commands.push_back(present()); stream.part(commands, true);
    const auto cap = f.capture(); f.renderer->submitToGpu();
    const auto encoded = f.renderer->frameIntegrity();
    const auto lineage = f.renderer->presentLineage();
    require(!encoded.complete() && encoded.sealed && !lineage.complete && lineage.sealed &&
                (lineage.reasons & MetalPresentLineage::encodeFailure),
            "A real rejected encode remains sticky despite a later valid present lineage");
    f.pending.push_back(encoded); f.wait(); (void)cap;
}
inline WorldDraw partialDraw(unsigned w, unsigned left, unsigned top, unsigned right, unsigned bottom,
                             EngineVector color, float depth) {
    auto d = S::seed(S::targets(), 0, 0);
    d.viewport = {0,0,w,S::extent}; d.constants.vectors[10] = color;
    const auto geometry = U::geometry(depth); d.geometry = {geometry,geometry,0,6};
    U::scissor(d,left,top,right,bottom); return d;
}
inline void definedHistory(unsigned scale) {
    P::Fixture f(S::extent * scale,S::extent * scale,true,scale);
    good(f); const auto first = submitted(f,true); f.wait();
    const auto draw = partialDraw(S::extent,4,4,12,12,{.125f,.75f,.25f,1},.25f);
    Stream current(f); current.part({U::command(draw),resolve(),present()},true);
    const auto raw = S::capture(f,S::targets()); const auto cap = f.capture();
    const auto p = submitted(f,true); f.wait();
    require(!p.colorClearCommands && !p.sourceColorClears && p.sourceColorDraws == 1 &&
                p.definition.kind == MetalPresentLineage::originalClear &&
                p.definition.frameId == first.frameId && p.definition.resourceVersion == first.definition.resourceVersion &&
                p.writer.frameId == f.frame && p.source.allocation == first.source.allocation,
            "Prior actual definition is distinct from this frame's partial RGB writer; historical clears are not current work");
    for(unsigned y=0;y<S::extent*scale;++y)for(unsigned x=0;x<S::extent*scale;++x) {
        const bool inside=x>=4*scale&&x<12*scale&&y>=4*scale&&y<12*scale;
        const auto expected=inside?std::array<uint16_t,4>{0x3000,0x3a00,0x3400,0x3c00}:S::halves[0];
        std::array<uint16_t,4> got;
        std::memcpy(got.data(),static_cast<const uint8_t*>(raw.color.contents)+y*raw.colorRowBytes+x*8,8);
        require(got==expected,"Persistent history preserves untouched half bits and actual changed ROI bits");
        P::equal(P::raw(raw.depth,raw.depthRowBytes,x,y),inside?S::depthBits[1]:S::depthBits[0],"Persistent exact depth",x,y);
        P::equal(P::raw(cap.target,cap.rowBytes,x,y),inside?P::pack10(128,767,256):P::pack10(0,256,1023),
                 "Persistent actual RGB10 preserves untouched and changed ROI",x,y);
    }
    require(f.renderer->resizeRenderTarget(24*scale,16*scale,scale),"Known-history growth target resize");
    Stream growth(f); growth.part({U::command(partialDraw(24,16,0,24,16,{1,.25f,.125f,1},.75f)),
        resolve(U::colorTarget,object,24,16),present(object,24,16)},true);
    const auto grown=S::capture(f,S::targets()); const auto c=f.capture(); const auto g=submitted(f,true);f.wait();
    require(!g.sourceColorClears && g.definition.kind==MetalPresentLineage::definedGrowthCopy &&
                g.definition.frameId==g.frameId && g.source.allocation!=p.source.allocation,
            "Actual initialized growth plus known old-content copy has a new allocation and current init receipt");
    for(unsigned y=0;y<16*scale;++y)for(unsigned x=0;x<24*scale;++x) {
        const bool added=x>=16*scale,inside=!added&&x>=4*scale&&x<12*scale&&y>=4*scale&&y<12*scale;
        const auto expected=added?std::array<uint16_t,4>{0x3c00,0x3400,0x3000,0x3c00}:
            inside?std::array<uint16_t,4>{0x3000,0x3a00,0x3400,0x3c00}:S::halves[0];
        std::array<uint16_t,4> got;std::memcpy(got.data(),static_cast<const uint8_t*>(grown.color.contents)+y*grown.colorRowBytes+x*8,8);
        require(got==expected,"Growth preserves known old image and new actual writer without undefined gaps");
        P::equal(P::raw(grown.depth,grown.depthRowBytes,x,y),added?S::depthBits[3]:inside?S::depthBits[1]:S::depthBits[0],"Growth depth history",x,y);
        P::equal(P::raw(c.target,c.rowBytes,x,y),added?P::pack10(1023,256,128):inside?P::pack10(128,767,256):P::pack10(0,256,1023),"Growth RGB10",x,y);
    }
    Stream alpha(f);auto a=partialDraw(24,0,0,24,16,{1,0,0,1},.5f);
    U::put(a.attributes.data()+92,0x1004006|0x20); // Literal alpha-only PSO mask, no RGB bits.
    alpha.part({U::command(a),resolve(U::colorTarget,object,24,16),present(object,24,16)},true);
    const auto alphaCapture=f.capture();const auto negative=submitted(f,false);f.wait();
    require(negative.rawParent.writer.colorWriteMask==1&&negative.rawParent.writer.acceptedColorDraws==1&&
                (negative.rawParent.resolve.reasons&MetalPresentLineage::writerMissing),
            "An actual alpha-only color command is recorded but cannot refresh presented RGB");
    F::compare({c,alphaCapture}); // RGB and opaque source alpha remain byte-identical.
}
inline void nativeInitialization(unsigned scale) {
    P::Fixture f(S::extent*scale,S::extent*scale,true,scale);Stream s(f);
    s.part({P::gamma(F::ramp(0)),U::command(partialDraw(S::extent,4,4,12,12,{0,.25f,1,1},.125f)),
            resolve(),present()},true);
    const auto raw=S::capture(f,S::targets());const auto cap=f.capture();const auto p=submitted(f,true);f.wait();
    require(p.definition.kind==MetalPresentLineage::nativeClear&&!p.colorClearCommands&&!p.sourceColorClears&&
                p.definition.frameId==p.frameId,
            "Actual native allocation clear defines history without inventing original color clear work");
    for(unsigned y=0;y<S::extent*scale;++y)for(unsigned x=0;x<S::extent*scale;++x) {
        const bool inside=x>=4*scale&&x<12*scale&&y>=4*scale&&y<12*scale;
        std::array<uint16_t,4> got;std::memcpy(got.data(),static_cast<const uint8_t*>(raw.color.contents)+y*raw.colorRowBytes+x*8,8);
        // Metal's default clearColor is opaque black (0,0,0,1).
        require(got==(inside?S::halves[0]:std::array<uint16_t,4>{0,0,0,0x3c00}),"Native full initialization and partial RGB draw have independent exact half bits");
        P::equal(P::raw(raw.depth,raw.depthRowBytes,x,y),inside?S::depthBits[0]:0,"Native initialized depth",x,y);
        P::equal(P::raw(cap.target,cap.rowBytes,x,y),inside?P::pack10(0,256,1023):P::pack10(0,0,0),"Native initialized RGB10",x,y);
    }
}
inline void heldStencilAndResize(unsigned scale) {
    S::Environment full{"DARK_METAL_IN_ENCODER_STENCIL_CLEAR", "1"};
    S::Environment partial{"DARK_METAL_IN_ENCODER_PARTIAL_STENCIL_CLEAR", "1"};
    P::Fixture f(S::extent * scale, S::extent * scale, true, scale);
    using Hold = MetalVertexConstantArenaTestAccess;
    P::Release release{Hold::makeEvent(*f.renderer)}; require(release.event, "Actual lineage held-command event");
    Hold::holdCommand(*f.renderer, release.event, 1);
    std::array<Proof, 3> proofs; std::array<MetalDisplayPrecisionTestAccess::Capture, 3> captures;
    std::array<MetalPreclearStencilTestAccess::Capture, 3> raw;
    std::array<U::Batch, 3> queries;
    for (unsigned frame = 0; frame != 3; ++frame) {
        Stream stream(f); stream.part(seed()); const auto before = I::Access::snapshot(*f.renderer);
        stream.part({S::clear(S::targets(), 32, .5f, 11)});
        auto c = std::make_shared<WorldClear>(*S::clear(S::targets(), 32, .625f, 29).worldClear);
        c->rectangle = std::array<int32_t, 4>{4, 4, 12, 12}; SimpleMesh m; m.worldClear = c;
        stream.part({m}); I::sameOpen(before, I::Access::snapshot(*f.renderer));
        auto &q = queries[frame];
        auto probe = S::probe(S::targets(), 0, .125f, 29, 4, 12);
        U::scissor(probe, 4, 4, 12, 12); U::query(q, {probe}, 64);
        stream.part(q.commands); stream.part({resolve(), present()}, true);
        raw[frame] = S::capture(f, S::targets()); captures[frame] = f.capture(); proofs[frame] = submitted(f, true);
        require(proofs[frame].colorClearCommands == 1 && proofs[frame].colorDrawCommands == 1 &&
                    proofs[frame].sourceColorClears == 1 && proofs[frame].sourceColorDraws == 1,
                "Stencil-only helpers and depth-only query probes cannot fabricate color lineage work");
        require(f.renderer->inEncoderStencilInfo().applied == frame + 1 &&
                    f.renderer->inEncoderPartialStencilInfo().applied == frame + 1,
                "Lineage frame must preserve actual full and partial same-encoder applications");
    }
    std::vector<MetalFrameTimings> none; f.renderer->takeCompletedTimings(none);
    require(none.empty(), "All three lineage frames must remain genuinely held"); release.signal(); f.wait();
    for (unsigned i = 0; i != 3; ++i) {
        U::verify(queries[i]);
        require(proofs[i].frameId == i + 1 && proofs[i].source.allocation == proofs[0].source.allocation &&
                    (!i || proofs[i].source.version > proofs[i - 1].source.version),
                "Held proofs retain their exact ordered immutable source generations");
        for (unsigned y = 0; y != S::extent * scale; ++y) for (unsigned x = 0; x != S::extent * scale; ++x) {
            std::array<uint16_t, 4> rgba;
            std::memcpy(rgba.data(), static_cast<const uint8_t *>(raw[i].color.contents) + y * raw[i].colorRowBytes + x * 8, 8);
            require(rgba == S::halves[0], "Lineage observation preserves every raw RGBA16F color bit");
            P::equal(P::raw(raw[i].depth, raw[i].depthRowBytes, x, y), S::depthBits[0], "Lineage preserves raw depth", x, y);
            P::equal(P::raw(captures[i].target, captures[i].rowBytes, x, y), P::pack10(0, 256, 1023),
                     "Lineage full/partial controls preserve actual presented RGB10", x, y);
        }
    }
    const auto old = proofs.back();
    require(f.renderer->resizeRenderTarget(24 * scale, 16 * scale, scale), "Lineage resize succeeds");
    require(f.renderer->presentLineage().target.allocation == old.target.allocation,
            "Resize cannot relabel an already sealed historical proof");
    Stream resized(f); auto commands = seed(24, 16); commands.push_back(resolve(U::colorTarget, object, 24, 16));
    commands.push_back(present(object, 24, 16)); resized.part(commands, true);
    const auto cap = f.capture(); const auto next = submitted(f, true); f.wait();
    require(next.target.allocation != old.target.allocation && next.source.allocation != old.source.allocation &&
                next.resolved.allocation != old.resolved.allocation && next.target.width == 24 * scale,
            "Growth/resize must issue new nonreused native allocation identities"); (void)cap;
}
inline void run() {
    S::Restore restore; P::settings();
    S::Environment oldMrt{"DARK_METAL_NATIVE_DISPLAY_MRT", "0"};
    S::Environment mrt{"DARK_METAL_ORIGINAL10_DISPLAY_MRT", "0"};
    S::Environment fetch{"DARK_METAL_DISPLAY_FETCH", "0"};
    for (unsigned scale : {1u, 2u}) { staleAndWrong(scale); heldStencilAndResize(scale); definedHistory(scale); nativeInitialization(scale); }
    rejectedEncode();
    std::puts("[MetalPresentLineage] PASS real-color/resolve/present/stale/depth-only/partial/mixed/snapshot/held3/resize/full-partial/pixels/proofs");
}
} // namespace DarkRecomp::MetalPresentLineageRegression
inline void runMetalPresentLineageTests() { DarkRecomp::MetalPresentLineageRegression::run(); }
