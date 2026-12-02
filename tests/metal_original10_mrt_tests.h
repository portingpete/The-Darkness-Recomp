#pragma once
#include "metal_display_fetch_tests.h"
#include "metal_in_encoder_stencil_tests.h"
#include "renderer/metal/original10_display_mrt_test_access.h"
#include "renderer/metal/present_blit_test_access.h"

namespace DarkRecomp::MetalOriginal10MrtRegression {
using namespace Native;
namespace P = MetalDisplayPrecisionRegression;
namespace F = MetalDisplayFetchRegression;
namespace U = MetalUnusedDepthRegression;
namespace S = MetalPreclearStencilRegression;
namespace I = MetalInEncoderStencilRegression;
using Access = MetalDisplayPrecisionTestAccess;
using Control = MetalOriginal10DisplayMrtTestAccess;
using Info = MetalOriginal10DisplayMrtInfo;
using Captures = F::Captures;
using Environment = F::Environment;
inline void require(bool ok, const char *why) { if (!ok) throw std::runtime_error(why); }
struct Restore {
    GraphicsSettings settings = graphicsSettings();
    Environment policy{"DARK_METAL_ORIGINAL10_DISPLAY_MRT", "0"};
    Environment oldMrt{"DARK_METAL_NATIVE_DISPLAY_MRT", "0"};
    Environment fetch{"DARK_METAL_DISPLAY_FETCH", "0"};
    Environment discard{"DARK_METAL_CALIBRATION_DONTCARE", "0"};
    Restore() { require(!integrityCollectionEpoch(), "Original10 MRT fixture owns its collection epoch"); setFrameIntegrityCollectionEnabled(true); }
    ~Restore() { setFrameIntegrityCollectionEnabled(false); setGraphicsSettings(settings); }
};
struct Pair {
    std::unique_ptr<P::Fixture> off, on;
    Pair(unsigned w, unsigned h, bool original = true, unsigned scale = 1) {
        { Environment flag("DARK_METAL_ORIGINAL10_DISPLAY_MRT", "0"); off = std::make_unique<P::Fixture>(w, h, original, scale); }
        { Environment flag("DARK_METAL_ORIGINAL10_DISPLAY_MRT", "1"); on = std::make_unique<P::Fixture>(w, h, original, scale); }
        require(!off->renderer->original10DisplayMrtInfo().requested && on->renderer->original10DisplayMrtInfo().requested,
                "Original10 MRT policy must be captured independently at construction");
    }
    void render(const std::vector<SimpleMesh> &commands) { off->render(commands); on->render(commands); }
    void upload(const std::vector<uint32_t> &words) { Access::uploadTarget(*off->renderer, words); Access::uploadTarget(*on->renderer, words); }
    Captures capture(unsigned w = 0, unsigned h = 0, unsigned format = 80) {
        Captures c{Access::encode(*off->renderer, w, h, format), Access::encode(*on->renderer, w, h, format)};
        require(c.off.frameId == off->frame && c.on.frameId == on->frame && c.off.frameId == c.on.frameId &&
                    c.off.displayedFormat == format && c.on.displayedFormat == format,
                "Original10 MRT captures own the actual frame and output format");
        return c;
    }
    void submit() {
        off->submit(); on->submit();
        require(P::sameProof(off->source, on->source) && P::sameProof(off->pending.back(), on->pending.back()),
                "Original10 MRT must preserve exact owned source/encode outcomes");
    }
    void wait() { off->wait(); on->wait(); }
};
inline void applied(Pair &p, const Info &before) {
    const auto a = p.on->renderer->original10DisplayMrtInfo(), off = p.off->renderer->original10DisplayMrtInfo();
    require(a.deviceSupported && a.calls == before.calls + 1 && a.eligible == before.eligible + 1 &&
                a.applied == before.applied + 1 && a.fallbacks == before.fallbacks &&
                a.nativePasses == before.nativePasses + 1 && a.nativeDraws == before.nativeDraws + 1 &&
                a.lastAppliedFrameId == p.on->frame && a.lastRenderExtentsMatch &&
                a.sourceWidth == p.on->renderer->renderWidth() && a.sourceHeight == p.on->renderer->renderHeight() &&
                a.calibratedWidth == p.on->renderer->renderWidth() && a.calibratedHeight == p.on->renderer->renderHeight() &&
                a.drawableWidth == p.on->renderer->renderWidth() && a.drawableHeight == p.on->renderer->renderHeight(),
            "Eligible Original10 MRT must actually encode one pass/one draw at the native attachment pixels");
    require(!off.requested && !off.calls && !off.eligible && !off.applied && !off.nativePasses && !off.nativeDraws && !off.fallbacks,
            "Disabled Original10 MRT optional counters must remain inert");
}
inline void exact(const Captures &c, const std::vector<uint32_t> &input) {
    F::compare(c);
    require(c.off.targetFormat == 90 && c.off.calibratedFormat == 90 && c.off.displayedFormat == 80 &&
                input.size() == size_t(c.off.width) * c.off.height, "Original10 MRT raw oracle format/extent");
    bool varied = false; uint32_t first = P::raw(c.off.calibrated, c.off.rowBytes, 0, 0);
    for (unsigned y = 0; y != c.off.height; ++y) for (unsigned x = 0; x != c.off.width; ++x) {
        const auto q10 = P::raw(c.off.calibrated, c.off.rowBytes, x, y);
        P::equal(P::raw(c.off.target, c.off.rowBytes, x, y), input[size_t(y) * c.off.width + x], "MRT independent source/texel witness", x, y);
        require(q10 >> 30 == 3, "MRT calibration alpha must be written");
        // Captured hardware q10 is authoritative even at a10-bit half tie.
        // Its odd denominator makes the following rational q8 conversion unambiguous.
        P::equal(P::raw(c.off.displayed, c.off.displayRowBytes, x, y), P::displayed(q10, 90), "MRT independent staged q10-to-q8 witness", x, y);
        varied |= q10 != first;
    }
    require(varied, "MRT raw oracle must not pass matched empty/poison output");
}
inline void rawCases() {
    for (const auto size : {std::array<unsigned, 2>{64, 16}, std::array<unsigned, 2>{63, 17}, std::array<unsigned, 2>{3440, 1440}}) {
        P::settings(); Pair p(size[0], size[1], true, size[0] == 3440 ? 2 : 1);
        if (size[0] == 3440) for (auto *f : {p.off.get(), p.on.get()}) {
            // The same native buffers are composed into a smaller fractional-fit view in BOTH paths.
            [f->view setFrameSize:NSMakeSize(1920, 1080)]; f->renderer->layoutPresentation();
        }
        const auto words = F::pattern(size[0], size[1]);
        const std::vector<unsigned> kinds = size[0] == 3440 ? std::vector<unsigned>{32} :
            size[0] == 63 ? std::vector<unsigned>{0, 32, 100} : std::vector<unsigned>{0, 31, 32, 33, 100, 101};
        for (unsigned kind : kinds) {
            const auto lut = kind < 100 ? F::ramp(kind) : P::ramp(kind == 100 ? 3 : 4);
            p.render({P::gamma(lut), P::neutral()}); p.upload(words);
            const auto before = p.on->renderer->original10DisplayMrtInfo(); const auto c = p.capture();
            applied(p, before); p.submit(); p.wait(); exact(c, words);
            if (size[0] == 3440) {
                const auto info = p.on->renderer->original10DisplayMrtInfo();
                require(info.viewBackingWidth == 1920 && info.viewBackingHeight == 1080 &&
                            std::abs(info.childBackingWidth - 1920.0) < .001 &&
                            std::abs(info.childBackingHeight - 1920.0 * 1440.0 / 3440.0) < .001 &&
                            c.off.width == 3440 && c.off.height == 1440 && c.on.displayWidth == 3440 && c.on.displayHeight == 1440,
                        "Fractional1920x803.721 fitted view must not replace actual3440x1440 source/calibrated/output buffers");
            }
            if (kind != 32) { P::verify(c.off, words, *lut); P::verify(c.on, words, *lut); }
            if (kind == 0 && size[0] == 64) {
                std::array<std::array<bool, 1024>, 3> seen{};
                for (unsigned y = 0; y != size[1]; ++y) for (unsigned x = 0; x != size[0]; ++x)
                    for (unsigned channel = 0; channel != 3; ++channel)
                        seen[channel][P::channel(P::raw(c.on.calibrated, c.on.rowBytes, x, y), 90, channel)] = true;
                for (const auto &channel : seen) require(std::count(channel.begin(), channel.end(), true) == 1024, "MRT identity must actually observe all1024 codes per channel");
                const auto a = p.off->renderer->readCalibrationPixels(), b = p.on->renderer->readCalibrationPixels();
                require(a == b && b.size() == words.size() * 4, "MRT public calibration readback remains RGBA8");
                for (size_t i = 0; i != words.size(); ++i) { uint32_t got; std::memcpy(&got, b.data() + i * 4, 4);
                    P::equal(got, P::decoded8(P::raw(c.on.calibrated, c.on.rowBytes, unsigned(i % size[0]), unsigned(i / size[0]))), "MRT public calibration CPU decode", unsigned(i % size[0]), unsigned(i / size[0])); }
            }
        }
    }
}
inline void fallback(unsigned brightness, AntialiasingMode aa, bool original, bool gamma,
                     unsigned width, unsigned height, unsigned format, uint64_t Info::*reason,
                     bool unavailable = false) {
    P::settings(brightness, aa); Pair p(64, 16, original);
    if (unavailable) Control::forcePipelineFallback(*p.on->renderer); // Explicit unavailable-PSO seam, not a real allocation failure.
    auto words = F::pattern(64, 16); if (!original) for (auto &v : words) v = P::decoded8(v);
    auto commands = std::vector<SimpleMesh>{P::neutral()}; if (gamma) commands.insert(commands.begin(), P::gamma(F::ramp(0)));
    p.render(commands); p.upload(words);
    const auto before = p.on->renderer->original10DisplayMrtInfo(); const auto c = p.capture(width, height, format);
    p.submit(); p.wait(); F::compare(c); const auto after = p.on->renderer->original10DisplayMrtInfo();
    require(after.calls == before.calls + 1 && after.applied == before.applied && after.fallbacks == before.fallbacks + 1 &&
                after.*reason == before.*reason + 1 && after.nativePasses == before.nativePasses + (gamma ? 2 : 1) &&
                after.nativeDraws == before.nativeDraws + (gamma ? 2 : 1), "MRT negative must execute the complete original path with exact first-gate accounting");
}
inline void fractionalView() {
    P::settings(); Pair p(64, 16); const auto lut = F::ramp(0); const auto words = F::pattern(64, 16);
    for (auto *f : {p.off.get(), p.on.get()}) {
        [f->view setFrameSize:NSMakeSize(65, 16)]; f->renderer->layoutPresentation();
    }
    p.render({P::gamma(lut), P::neutral()}); p.upload(words);
    const auto before = p.on->renderer->original10DisplayMrtInfo(); const auto captures = p.capture();
    applied(p, before); p.submit(); p.wait(); exact(captures, words);
    P::verify(captures.off, words, *lut); P::verify(captures.on, words, *lut);
    const auto info = p.on->renderer->original10DisplayMrtInfo();
    require(info.viewBackingWidth == 65 && info.viewBackingHeight == 16 &&
                info.childBackingWidth == 64 && info.childBackingHeight == 16 && info.childBackingX == .5 &&
                info.sourceWidth == 64 && info.calibratedWidth == 64 && info.drawableWidth == 64,
            "Fractional Cocoa origin is a shared downstream compositor state, not a native attachment mismatch");
}
inline void textures() {
    P::settings(); Pair p(16, 16); auto &r = *p.on->renderer;
    const auto device = MetalPresentBlitTestAccess::device(r); const auto source = MetalPresentBlitTestAccess::target(r);
    const auto make = [&](MTLPixelFormat format, bool views = false) {
        auto d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:16 height:16 mipmapped:NO];
        d.storageMode = MTLStorageModePrivate; d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget | (views ? MTLTextureUsagePixelFormatView : 0);
        return [device newTextureWithDescriptor:d];
    };
    const auto cal = make(MTLPixelFormatRGB10A2Unorm), out = make(MTLPixelFormatBGRA8Unorm), parent = make(MTLPixelFormatRGB10A2Unorm, true);
    require(source && cal && out && parent, "Actual controlled MRT eligibility textures");
    const auto view = [parent newTextureViewWithPixelFormat:MTLPixelFormatRGB10A2Unorm];
    auto cubeDesc = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGB10A2Unorm size:16 mipmapped:NO];
    cubeDesc.storageMode = MTLStorageModePrivate; cubeDesc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    const auto cube = [device newTextureWithDescriptor:cubeDesc]; require(view && cube, "Actual view/cube negative textures");
    require(Control::texturesEligible(r, source, cal, out) && !Control::texturesEligible(r, source, source, out) &&
                !Control::texturesEligible(r, source, cal, source) && !Control::texturesEligible(r, view, cal, out) &&
                !Control::texturesEligible(r, cube, cal, out) && !Control::texturesEligible(r, nil, cal, out),
            "Shared MRT texture predicate must reject unsafe alias/view/cube/missing resources without GPU feedback");
    require(r.original10DisplayMrtInfo().calls == 0, "Pure texture probes must not encode work or fabricate frame/counter evidence");
}
inline void activeQuery() {
    P::settings(); Pair p(16, 16); std::array<std::shared_ptr<WorldQuery>, 2> queries;
    const std::array<P::Fixture *, 2> fixtures{p.off.get(), p.on.get()};
    for (unsigned i = 0; i != 2; ++i) {
        queries[i] = std::make_shared<WorldQuery>(); queries[i]->result = std::make_shared<WorldQueryResult>();
        SimpleMesh begin; begin.worldQuery = queries[i]; begin.worldQueryBegin = true;
        fixtures[i]->render({P::gamma(F::ramp(0)), P::neutral(), begin, U::command(U::draw({1, 0, 0, 1}))});
    }
    const auto before = p.on->renderer->original10DisplayMrtInfo(); const auto c = p.capture();
    std::array<FrameIntegrityProof, 2> proofs;
    for (unsigned i = 0; i != 2; ++i) {
        auto &f = *fixtures[i]; f.renderer->submitToGpu(); proofs[i] = f.renderer->frameIntegrity();
        require(!proofs[i].complete() && proofs[i].sealed && proofs[i].epoch == f.source.epoch && proofs[i].frameId == f.frame &&
                    (proofs[i].reasons & frameIntegrityReason(FrameIntegrityReason::invalidState)), "Actually unclosed query must remain invalidState/incomplete");
    }
    require(P::sameProof(proofs[0], proofs[1]) && P::sameProof(p.off->source, p.on->source), "MRT query fallback preserves exact incomplete receipts");
    for (unsigned i = 0; i != 2; ++i) {
        auto &f = *fixtures[i]; f.renderer->waitForGpu(); std::vector<MetalFrameTimings> timings; f.renderer->takeCompletedTimings(timings);
        require(timings.size() == 1 && timings[0].gpuSucceeded && timings[0].gpuMilliseconds > 0 && !timings[0].droppedCompletionRecords &&
                    timings[0].completedFrameId == f.frame && P::sameProof(timings[0].completedIntegrity, proofs[i]) &&
                    !timings[0].completedIntegrity.complete(), "GPU completion cannot repair an unclosed query's immutable invalid proof");
    }
    F::compare(c); const auto after = p.on->renderer->original10DisplayMrtInfo();
    require(after.queryFallbacks == before.queryFallbacks + 1 && after.fallbacks == before.fallbacks + 1 && after.applied == before.applied &&
                queries[0]->result->samples.load() > 0 && queries[0]->result->samples.load() == queries[1]->result->samples.load(),
            "Real open-query fallback preserves original samples and pixels");
}
inline U::Batch world(const std::shared_ptr<DisplayGamma> &early, const std::shared_ptr<DisplayGamma> &late, unsigned salt) {
    auto result = P::chain(early, salt); U::Batch negatives;
    U::query(negatives, {U::probe({1, 0, 0, 1}, .25f, 7)}, 0);
    U::query(negatives, {U::probe({1, 0, 0, 1}, .5f, 9)}, 0);
    result.commands.insert(result.commands.begin() + 2, negatives.commands.begin(), negatives.commands.end());
    result.queries.insert(result.queries.end(), negatives.queries.begin(), negatives.queries.end());
    result.commands.push_back(P::gamma(late)); return result;
}
inline void heldWorld() {
    P::settings(); Pair p(32, 32, true, 2); using Hold = MetalVertexConstantArenaTestAccess;
    P::Release a{Hold::makeEvent(*p.off->renderer)}, b{Hold::makeEvent(*p.on->renderer)};
    require(a.event && b.event, "MRT held-frame events"); Hold::holdCommand(*p.off->renderer, a.event, 1); Hold::holdCommand(*p.on->renderer, b.event, 1);
    std::array<U::Batch, 3> off, on; std::array<DisplayGamma, 3> expected; std::vector<Captures> captures;
    for (unsigned i = 0; i != 3; ++i) {
        const auto lateA = P::ramp(i), lateB = std::make_shared<DisplayGamma>(*lateA); expected[i] = *lateA;
        off[i] = world(P::ramp(3), lateA, i); on[i] = world(P::ramp(3), lateB, i);
        p.off->render(off[i].commands, true); p.on->render(on[i].commands, true);
        for (auto *f : {p.off.get(), p.on.get()}) {
            const auto info = f->renderer->displayPrecisionInfo();
            require(info.lastPresentFrameId == f->frame && info.lastCapturedPresentFormat == 54 && info.lastResolvedSourceFormat == 90 &&
                        info.lastPresentGammaPresent && !info.lastPresentGammaPiecewise, "WorldPresent must retain its earlier normal-LUT snapshot");
        }
        const auto before = p.on->renderer->original10DisplayMrtInfo(); captures.push_back(p.capture()); applied(p, before);
        P::displayIdentity(*p.off); P::displayIdentity(*p.on); p.submit();
        off[i].commands.clear(); on[i].commands.clear(); lateA->entries.fill({0, 0}); lateB->entries.fill({0, 0});
    }
    for (auto *f : {p.off.get(), p.on.get()}) { std::vector<MetalFrameTimings> none; f->renderer->takeCompletedTimings(none); require(none.empty(), "MRT three commands must genuinely remain held"); }
    a.signal(); b.signal(); p.wait();
    const auto verify = [&] {
        for (unsigned i = 0; i != 3; ++i) {
            exact(captures[i], P::stripes(2, i)); P::verify(captures[i].off, P::stripes(2, i), expected[i]); P::verify(captures[i].on, P::stripes(2, i), expected[i]);
            U::verify(off[i]); U::verify(on[i]); require(captures[i].on.frameId == i + 1, "MRT held capture IDs remain immutable");
        }
    };
    verify();
    for (auto *f : {p.off.get(), p.on.get()}) {
        require(f->renderer->resizeRenderTarget(48, 32, 2), "MRT resize preserves Original10 mode");
        [f->view setFrameSize:NSMakeSize(48, 32)]; f->renderer->layoutPresentation(); f->checkFormats();
    }
    const auto lut = F::ramp(0);
    const auto words = F::pattern(48, 32); p.render({P::gamma(lut), P::neutral()}); p.upload(words);
    const auto before = p.on->renderer->original10DisplayMrtInfo(); const auto resized = p.capture(); applied(p, before);
    p.submit(); p.wait(); exact(resized, words); P::verify(resized.on, words, *lut); verify();
}
inline void jointWorldPolicies() {
    // Fix only the three policies this joint case claims to exercise. The
    // ordinary Pair still varies just MRT and retains its constructor policy.
    Environment full{"DARK_METAL_IN_ENCODER_STENCIL_CLEAR", "1"};
    Environment partial{"DARK_METAL_IN_ENCODER_PARTIAL_STENCIL_CLEAR", "1"};
    Environment helpers{"DARK_METAL_SKIP_INACTIVE_HELPER_BINDS", "0"};
    constexpr std::array<int32_t, 4> roi{4, 4, 12, 12};
    constexpr std::array<std::array<uint16_t, 4>, 2> half{{
        {0, 0x3400, 0x3c00, 0x3c00}, {0x3000, 0x3a00, 0x3400, 0x3c00}}};
    for (unsigned scale : {1u, 2u}) {
        P::settings(); Pair p(S::extent * scale, S::extent * scale, true, scale);
        const auto t = S::targets();
        std::array<U::Batch, 2> queries;
        std::array<MetalPreclearStencilTestAccess::Capture, 2> surfaces;
        const std::array<P::Fixture *, 2> fixtures{p.off.get(), p.on.get()};
        for (unsigned i = 0; i != fixtures.size(); ++i) {
            auto &f = *fixtures[i];
            require(f.renderer->inEncoderStencilInfo().requested &&
                        f.renderer->inEncoderPartialStencilInfo().requested &&
                        !f.renderer->inactiveHelperBindInfo().requested,
                    "Joint fixture must actually construct full1/partial1/helper0 for BOTH MRT policies");
            auto right = S::seed(t, 1, 0);
            // Keep source quantization away from RGB10 and alpha half ties;
            // the later offset32 LUT still exercises the hardware tie path.
            right.constants.vectors[10] = {.125f, .75f, .25f, 1};
            I::Stream stream(f);
            stream.part({P::gamma(F::ramp(32)), S::clear(t, 49, .9375f, 193),
                         U::command(S::seed(t, 0, 0)), U::command(right)});
            const auto open = MetalInEncoderStencilTestAccess::snapshot(*f.renderer);
            stream.part({S::clear(t, 32, .625f, 11)});
            const auto afterFull = MetalInEncoderStencilTestAccess::snapshot(*f.renderer);
            I::sameOpen(open, afterFull);
            auto clipped = std::make_shared<WorldClear>(*S::clear(t, 32, .625f, 29).worldClear);
            clipped->rectangle = roi; SimpleMesh partialClear; partialClear.worldClear = clipped;
            stream.part({partialClear});
            I::sameOpen(afterFull, MetalInEncoderStencilTestAccess::snapshot(*f.renderer));
            for (unsigned side = 0; side != 2; ++side) {
                const unsigned left = side * S::extent / 2, rightEdge = (side + 1) * S::extent / 2;
                const unsigned insideLeft = std::max(left, unsigned(roi[0]));
                const unsigned insideRight = std::min(rightEdge, unsigned(roi[2]));
                const uint64_t inside = uint64_t(insideRight - insideLeft) * (roi[3] - roi[1]);
                for (unsigned ref : {3u, 7u, 11u, 29u})
                    U::query(queries[i], {S::probe(t, side, S::depths[side], ref)},
                             ref == 29 ? inside : ref == 11 ? S::extent * S::extent / 2 - inside : 0);
                auto local = S::probe(t, side, S::depths[side], 29);
                U::scissor(local, insideLeft, unsigned(roi[1]), insideRight, unsigned(roi[3]));
                U::query(queries[i], {local}, inside);
                U::query(queries[i], {S::probe(t, side, S::depths[2], 29)}, 0);
            }
            auto resolve = std::make_shared<WorldResolve>(); static_cast<WorldSurfaceTargets &>(*resolve) = t;
            resolve->viewport = resolve->rectangle = {0, 0, S::extent, S::extent};
            resolve->destination = {52984, 0x8400, S::extent, S::extent, 54, 0};
            SimpleMesh copy, present; copy.worldResolve = resolve;
            present.worldPresent = std::make_shared<WorldTexture>(resolve->destination);
            auto tail = queries[i].commands; tail.push_back(copy); tail.push_back(present);
            stream.part(tail, true);
            I::ledger(f, 1);
            const auto a = f.renderer->inEncoderStencilInfo();
            const auto b = f.renderer->inEncoderPartialStencilInfo();
            require(b.applied == 1 && b.helperDraws == 1 && b.sameEncoderApplications == 1 &&
                        b.sameCommandApplications == 1 && !b.newEncoderDelta && !b.newSubmittedDelta &&
                        !b.fallbackPreflight && b.lastAppliedFrame == f.frame &&
                        a.lastAppliedFrame == b.lastAppliedFrame && b.lastEncoderBefore == b.lastEncoderAfter &&
                        b.lastEncoderBefore == a.lastEncoderAfter && b.lastCommandBefore == b.lastCommandAfter &&
                        b.lastCommandBefore == a.lastCommandAfter &&
                        b.lastScissorX == 4 * scale && b.lastScissorY == 4 * scale &&
                        b.lastScissorWidth == 8 * scale && b.lastScissorHeight == 8 * scale &&
                        b.lastDepthBits == std::bit_cast<uint32_t>(.625f),
                    "Both stencil helpers must apply to the SAME actual encoder/command/logical frame before MRT");
            surfaces[i] = S::capture(f, t);
        }
        const auto before = p.on->renderer->original10DisplayMrtInfo(); const auto c = p.capture();
        applied(p, before);
        require(p.on->renderer->original10DisplayMrtInfo().lastAppliedFrameId ==
                    p.on->renderer->inEncoderPartialStencilInfo().lastAppliedFrame,
                "Actual one-pass MRT application must belong to the same frame as both stencil helpers");
        p.submit(); p.wait();
        S::same(surfaces[0], surfaces[1]);
        for (unsigned i = 0; i != fixtures.size(); ++i) {
            U::verify(queries[i]); const auto &raw = surfaces[i]; const auto w = S::extent * scale;
            require(raw.frameId == fixtures[i]->frame && raw.colorWidth == w && raw.colorHeight == w &&
                        raw.depthWidth == w && raw.depthHeight == w,
                    "Joint raw color/depth capture retains its actual scale and frame");
            for (unsigned y = 0; y != w; ++y) for (unsigned x = 0; x != w; ++x) {
                const unsigned side = x / scale >= S::extent / 2;
                std::array<uint16_t, 4> got{};
                std::memcpy(got.data(), static_cast<const uint8_t *>(raw.color.contents) + y * raw.colorRowBytes + x * 8, 8);
                require(got == half[side], "Joint stencil helpers/MRT preserve every independent RGBA16F bit");
                P::equal(P::raw(raw.depth, raw.depthRowBytes, x, y), S::depthBits[side],
                         "Joint stencil helpers/MRT preserve every independent Depth32 bit", x, y);
            }
        }
        const auto w = S::extent * scale;
        std::vector<uint32_t> expected(size_t(w) * w);
        for (unsigned y = 0; y != w; ++y) for (unsigned x = 0; x != w; ++x)
            expected[size_t(y) * w + x] = x / scale < S::extent / 2
                ? P::pack10(0, 256, 1023, 3) : P::pack10(128, 767, 256, 3);
        exact(c, expected); // Raw target90/calibrated90/BGRA80 plus independent q8-from-hardware-q10.
    }
}
inline void run() {
    Restore restore; rawCases(); fractionalView(); textures();
    for (unsigned brightness : {73u, 125u}) fallback(brightness, AntialiasingMode::Off, true, true, 0, 0, 80, &Info::settingsFallbacks);
    fallback(100, AntialiasingMode::FXAA, true, true, 0, 0, 80, &Info::settingsFallbacks);
    fallback(100, AntialiasingMode::Off, false, true, 0, 0, 80, &Info::precisionFallbacks);
    fallback(100, AntialiasingMode::Off, true, false, 0, 0, 80, &Info::gammaFallbacks);
    fallback(100, AntialiasingMode::Off, true, true, 67, 17, 80, &Info::textureFallbacks);
    fallback(100, AntialiasingMode::Off, true, true, 0, 0, 70, &Info::textureFallbacks);
    fallback(100, AntialiasingMode::Off, true, true, 0, 0, 80, &Info::pipelineFallbacks, true);
    activeQuery(); heldWorld(); jointWorldPolicies();
    std::puts("[MetalOriginal10Mrt] PASS raw90/80/allcodes/halfsteps/normal/native3440/fractional-view/NPOT/fallbacks/partial/query/depth/stencil/held3/LUT/resize/proofs/joint-full-partial-MRT-scales1-2");
}
} // namespace DarkRecomp::MetalOriginal10MrtRegression
inline void runMetalOriginal10MrtTests() { DarkRecomp::MetalOriginal10MrtRegression::run(); }
