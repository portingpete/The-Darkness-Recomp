#pragma once
#include "renderer/engine/world_mesh.h"
#include "metal_calibration_load_tests.h"
#include "metal_presentation_layout_tests.h"
#include "renderer/metal/native_display_mrt_test_access.h"
#include "renderer/metal/vertex_constant_arena_test_access.h"
#include "runtime/native/menu_pointer.h"
#include <cstring>
#include <cstdlib>
#include <memory>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace DarkRecomp::MetalNativeDisplayMrtRegression {
using namespace Native;
namespace D = MetalCalibrationLoadRegression;
using Access = MetalNativeDisplayMrtTestAccess;
inline void require(bool value, const char *message) { if (!value) throw std::runtime_error(message); }
struct Policy {
    std::optional<std::string> saved;
    Policy() { if (const auto *p = std::getenv("DARK_METAL_NATIVE_DISPLAY_MRT")) saved = p; }
    ~Policy() { if (saved) setenv("DARK_METAL_NATIVE_DISPLAY_MRT", saved->c_str(), 1);
                else unsetenv("DARK_METAL_NATIVE_DISPLAY_MRT"); }
};
inline std::shared_ptr<DisplayGamma> ramp(unsigned kind) {
    auto g = std::make_shared<DisplayGamma>();
    g->piecewise = kind == 3;
    for (unsigned i = 0; i != (g->piecewise ? 128u : 256u); ++i)
        for (unsigned c = 0; c != 3; ++c) {
            uint32_t base = (i * 65472u + 127) / 255;
            if (kind == 1) base = i == 0 ? 0 : i == 255 ? 65472 :
                                  (i & 1) ? 32736 : ((i * 7919u + c * 2531u) % 65473u);
            if (kind == 2) base = (i * i * 65472u + 32512) / 65025;
            if (kind == 3) base = i * 512;
            if (kind == 4) base = 0;
            g->entries[i * 3 + c] = {base, g->piecewise ? 512u : 0u};
        }
    return g;
}
inline std::vector<uint8_t> pattern(unsigned w, unsigned h, unsigned kind) {
    std::vector<uint8_t> result(size_t(w) * h * 4);
    for (unsigned y = 0; y != h; ++y)
        for (unsigned x = 0; x != w; ++x) {
            const auto i = (size_t(y) * w + x) * 4;
            for (unsigned c = 0; c != 3; ++c) {
                if (kind < 4)
                    result[i + c] = (((x & 1) | ((y & 1) << 1)) == ((kind + c) & 3)) ? 255 : 0;
                else if (kind == 4)
                    result[i + c] = uint8_t(c == 0 ? x : c == 1 ? y : x + y * 17);
                else
                    result[i + c] = uint8_t((x * (37 + c * 14) ^ y * (71 + c * 32)) + c * 29);
            }
            result[i + 3] = uint8_t(x + y * 17);
        }
    return result;
}
inline std::vector<uint8_t> packed(id<MTLBuffer> buffer, size_t row, unsigned w, unsigned h) {
    std::vector<uint8_t> result(size_t(w) * h * 4);
    for (unsigned y = 0; y != h; ++y)
        std::memcpy(result.data() + size_t(y) * w * 4,
                    static_cast<const uint8_t *>(buffer.contents) + y * row, size_t(w) * 4);
    return result;
}
inline void compare(const Access::Capture &a, const Access::Capture &b, bool exactCopy,
                    const std::vector<uint8_t> *identity = nullptr, bool black = false) {
    require(a.width == b.width && a.height == b.height && a.displayWidth == b.displayWidth &&
                a.displayHeight == b.displayHeight, "MRT oracle capture extents");
    const auto ac = packed(a.calibrated, a.rowBytes, a.width, a.height);
    const auto bc = packed(b.calibrated, b.rowBytes, b.width, b.height);
    const auto ad = packed(a.displayed, a.displayRowBytes, a.displayWidth, a.displayHeight);
    const auto bd = packed(b.displayed, b.displayRowBytes, b.displayWidth, b.displayHeight);
    require(ac == bc, "Native MRT must match EVERY original calibrated RGBA byte");
    require(ad == bd, "Native MRT must match EVERY original final native BGRA byte");
    if (exactCopy)
        for (size_t i = 0; i != ac.size(); i += 4) {
            require(ac[i + 3] == 255 && ad[i + 3] == 255 && ad[i] == ac[i + 2] &&
                        ad[i + 1] == ac[i + 1] && ad[i + 2] == ac[i],
                    "The real normalized1:1 second sample/UNorm encode must preserve all quantized bytes");
            if (identity)
                require(ac[i] == (*identity)[i] && ac[i + 1] == (*identity)[i + 1] &&
                            ac[i + 2] == (*identity)[i + 2], "Independent identity gamma oracle");
            if (black)
                require(!ac[i] && !ac[i + 1] && !ac[i + 2], "Independent zero gamma/poison overwrite oracle");
        }
}
struct Pair {
    NSView *aView, *bView;
    std::unique_ptr<EnginePreviewMetal> a, b;
    std::vector<std::shared_ptr<WorldQueryResult>> latestQueriesA, latestQueriesB;
    uint64_t frame = 0;
    Pair(unsigned w, unsigned h, unsigned hostWidth = 0) {
        if (!hostWidth) hostWidth = w;
        aView = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, hostWidth, h)];
        bView = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, hostWidth, h)];
        setenv("DARK_METAL_NATIVE_DISPLAY_MRT", "0", 1);
        a = std::make_unique<EnginePreviewMetal>((__bridge void *)aView, w, h);
        setenv("DARK_METAL_NATIVE_DISPLAY_MRT", "1", 1);
        b = std::make_unique<EnginePreviewMetal>((__bridge void *)bView, w, h);
        require(!a->nativeDisplayMrtInfo().requested && b->nativeDisplayMrtInfo().requested,
                "MRT policy must be constructor-fixed, independently off/on");
    }
    void render(const std::vector<SimpleMesh> &commands) {
        ++frame;
        FrameIntegrityAccumulator source;
        source.begin(integrityCollectionEpoch(), frame);
        for (const auto &command : commands) { (void)command; source.record(FrameIntegrityOutcome::accepted); }
        PreviewFramePart part; part.integrity = source.part(0, true);
        auto other = commands;
        latestQueriesA.clear(); latestQueriesB.clear();
        std::map<const WorldQuery *, std::shared_ptr<WorldQuery>> replacements;
        for (auto &m : other) if (m.worldQuery) {
            auto &replacement = replacements[m.worldQuery.get()];
            if (!replacement) {
                replacement = std::make_shared<WorldQuery>(*m.worldQuery);
                replacement->result = std::make_shared<WorldQueryResult>();
                latestQueriesA.push_back(m.worldQuery->result);
                latestQueriesB.push_back(replacement->result);
            }
            m.worldQuery = replacement;
        }
        a->render(commands, part); b->render(other, part);
    }
    void wait(bool completeExpected = true) {
        a->submitToGpu(); b->submitToGpu(); a->waitForGpu(); b->waitForGpu();
        std::vector<MetalFrameTimings> at, bt;
        a->takeCompletedTimings(at); b->takeCompletedTimings(bt);
        require(at.size() == 1 && bt.size() == 1 && at[0].completedFrameId == frame &&
                    bt[0].completedFrameId == frame && at[0].gpuSucceeded && bt[0].gpuSucceeded &&
                    at[0].completedIntegrity.complete() == completeExpected &&
                    bt[0].completedIntegrity.complete() == completeExpected &&
                    at[0].completedIntegrity.reasons == bt[0].completedIntegrity.reasons &&
                    at[0].completedIntegrity.counts.attempted == bt[0].completedIntegrity.counts.attempted,
                "Display transport must preserve one actual successful complete GPU receipt per source frame");
    }
};
inline void rawCases(unsigned w, unsigned h) {
    Pair pair(w, h);
    const std::array<std::array<unsigned, 2>, 9> cases{{{4, 0}, {0, 0}, {1, 0}, {2, 0}, {3, 0},
                                                     {5, 1}, {4, 2}, {5, 3}, {0, 4}}};
    for (const auto spec : cases) {
        SimpleMesh g; g.displayGamma = ramp(spec[1]);
        pair.render({g});
        const auto input = pattern(w, h, spec[0]);
        Access::uploadTarget(*pair.a, input); Access::uploadTarget(*pair.b, input);
        const auto beforeA = pair.a->nativeDisplayMrtInfo(), beforeB = pair.b->nativeDisplayMrtInfo();
        const auto a = Access::encode(*pair.a), b = Access::encode(*pair.b);
        pair.wait();
        compare(a, b, true, spec[1] == 0 || spec[1] == 3 ? &input : nullptr, spec[1] == 4);
        const auto afterA = pair.a->nativeDisplayMrtInfo(), afterB = pair.b->nativeDisplayMrtInfo();
        require(afterA.applied == 0 && afterB.applied == beforeB.applied + 1 &&
                    afterA.nativePasses == beforeA.nativePasses + 2 &&
                    afterB.nativePasses == beforeB.nativePasses + 1 && afterB.lastLayoutOneToOne &&
                    afterB.drawableWidth == w && afterB.drawableHeight == h &&
                    afterB.childBackingWidth == w && afterB.childBackingHeight == h &&
                    pair.b->calibrationInfo().lastFrameId == pair.frame,
                "Byte oracle must prove actual single-pass MRT application, not an all-fallback result");
    }
}
inline void negatives() {
    Pair pair(64, 32);
    for (unsigned test = 0; test != 9; ++test) {
        auto settings = graphicsSettings(); settings.antialiasing = AntialiasingMode::Off;
        settings.brightnessPercent = 100;
        if (test == 1) settings.antialiasing = AntialiasingMode::FXAA;
        if (test == 2) settings.brightnessPercent = 125;
        require(setGraphicsSettings(settings), "Select MRT negative settings");
        std::vector<SimpleMesh> commands;
        if (test != 0) { SimpleMesh g; g.displayGamma = ramp(1); commands.push_back(g); }
        std::shared_ptr<WorldQuery> query;
        if (test == 8) {
            query = std::make_shared<WorldQuery>(); query->result = std::make_shared<WorldQueryResult>();
            SimpleMesh q; q.worldQuery = query; q.worldQueryBegin = true; commands.push_back(q);
        }
        commands.push_back(D::image(64, 32, test));
        pair.render(commands);
        auto aLayer = (CAMetalLayer *)pair.aView.layer.sublayers.firstObject;
        auto bLayer = (CAMetalLayer *)pair.bView.layer.sublayers.firstObject;
        if (test == 3) { [pair.aView setFrameSize:NSMakeSize(65, 32)]; [pair.bView setFrameSize:NSMakeSize(65, 32)];
                        pair.a->layoutPresentation(); pair.b->layoutPresentation(); }
        if (test == 4) { aLayer.hidden = YES; bLayer.hidden = YES; }
        if (test == 5) { aLayer.contentsScale = 2; bLayer.contentsScale = 2; }
        const auto before = pair.b->nativeDisplayMrtInfo();
        const auto a = Access::encode(*pair.a, test == 6 ? 65 : 0, 0,
                                     test == 7 ? MTLPixelFormatBGRA8Unorm_sRGB : MTLPixelFormatBGRA8Unorm);
        const auto b = Access::encode(*pair.b, test == 6 ? 65 : 0, 0,
                                     test == 7 ? MTLPixelFormatBGRA8Unorm_sRGB : MTLPixelFormatBGRA8Unorm);
        // Deliberately leaving a query open across display must remain unsafe
        // at final sealing in BOTH policies; never repair it to qualify MRT.
        pair.wait(test != 8); compare(a, b, false);
        if (test == 8)
            require(pair.latestQueriesA.size() == 1 && pair.latestQueriesB.size() == 1 &&
                        pair.latestQueriesA[0]->samples.load() == 3 * 64 * 32 &&
                        pair.latestQueriesB[0]->samples.load() == 3 * 64 * 32,
                    "Active-query fallback must preserve all original scene/calibration/present samples");
        const auto after = pair.b->nativeDisplayMrtInfo();
        require(after.applied == before.applied &&
                    after.settingsFallbacks + after.gammaFallbacks + after.layoutFallbacks +
                        after.textureFallbacks + after.queryFallbacks + after.pipelineFallbacks ==
                    before.settingsFallbacks + before.gammaFallbacks + before.layoutFallbacks +
                        before.textureFallbacks + before.queryFallbacks + before.pipelineFallbacks + 1,
                "Ineligible display must use the unchanged full legacy path before MRT encoding");
        [pair.aView setFrameSize:NSMakeSize(64, 32)]; [pair.bView setFrameSize:NSMakeSize(64, 32)];
        pair.a->layoutPresentation(); pair.b->layoutPresentation();
    }
}
inline void centeredCase(unsigned w, unsigned h, unsigned hostWidth) {
    Pair pair(w, h, hostWidth);
    auto settings = graphicsSettings(); settings.antialiasing = AntialiasingMode::Off;
    settings.brightnessPercent = 100; require(setGraphicsSettings(settings), "Select centered native MRT settings");
    SimpleMesh gamma; gamma.displayGamma = ramp(1); pair.render({gamma});
    const auto input = pattern(w, h, 0);
    Access::uploadTarget(*pair.a, input); Access::uploadTarget(*pair.b, input);
    const auto a = Access::encode(*pair.a), b = Access::encode(*pair.b);
    pair.wait(); compare(a, b, true);
    const auto info = pair.b->nativeDisplayMrtInfo();
    require(info.applied == 1 && info.lastLayoutOneToOne && info.childBackingWidth == w &&
                info.childBackingHeight == h && info.viewBackingWidth == hostWidth &&
                info.childBackingX == double(hostWidth - w) / 2 && info.childBackingY == 0,
            "Integer-centered native child must qualify without resizing/repositioning its actual layer");
}
inline void actualDrawable() {
    Pair pair(64, 32);
    SimpleMesh gamma; gamma.displayGamma = ramp(1);
    pair.render({gamma, D::image(64, 32, 97)});
    pair.a->copyToDisplay(); pair.b->copyToDisplay(); pair.wait();
    require(pair.b->nativeDisplayMrtInfo().applied == 1 && pair.a->nativeDisplayMrtInfo().applied == 0 &&
                pair.a->readCalibrationPixels() == pair.b->readCalibrationPixels(),
            "Actual CAMetalDrawable entry must apply MRT and retain the same calibration/API/proof behavior");
}
inline void unavailablePipeline() {
    Pair pair(64, 32);
    Access::forcePipelineFallback(*pair.b);
    auto normal = graphicsSettings(); normal.antialiasing = AntialiasingMode::Off;
    normal.brightnessPercent = 100; require(setGraphicsSettings(normal), "Select MRT pipeline failure settings");
    SimpleMesh gamma; gamma.displayGamma = ramp(1);
    pair.render({gamma, D::image(64, 32, 29)});
    const auto a = Access::encode(*pair.a), b = Access::encode(*pair.b);
    pair.wait(); compare(a, b, true);
    require(!pair.b->nativeDisplayMrtInfo().applied && pair.b->nativeDisplayMrtInfo().pipelineFallbacks == 1,
            "Unavailable MRT pipeline must retain the complete original two-pass path");
}
struct Release {
    id<MTLSharedEvent> a, b;
    ~Release() { signal(); }
    void signal() { if (a) a.signaledValue = 1; if (b) b.signaledValue = 1; }
};
inline void heldFrames() {
    auto settings = graphicsSettings(); settings.antialiasing = AntialiasingMode::Off;
    settings.brightnessPercent = 100; require(setGraphicsSettings(settings), "Select held MRT settings");
    Pair pair(64, 32);
    using Events = MetalVertexConstantArenaTestAccess;
    Release release{Events::makeEvent(*pair.a), Events::makeEvent(*pair.b)};
    require(release.a && release.b, "Native MRT shared-event overlap capability");
    Events::holdCommand(*pair.a, release.a, 1); Events::holdCommand(*pair.b, release.b, 1);
    std::vector<Access::Capture> ac, bc;
    std::vector<std::shared_ptr<WorldQueryResult>> aq, bq;
    for (unsigned frame = 0; frame != 3; ++frame) {
        std::vector<SimpleMesh> commands;
        SimpleMesh g; g.displayGamma = ramp(frame == 2 ? 3 : frame); commands.push_back(g);
        auto query = std::make_shared<WorldQuery>(); query->result = std::make_shared<WorldQueryResult>();
        SimpleMesh begin, end; begin.worldQuery = end.worldQuery = query; begin.worldQueryBegin = true;
        commands.push_back(begin); commands.push_back(D::image(64, 32, frame + 11)); commands.push_back(end);
        // Separate query result owners for each backend's ordered publication.
        auto other = std::make_shared<WorldQuery>(*query); other->result = std::make_shared<WorldQueryResult>();
        ++pair.frame;
        FrameIntegrityAccumulator source; source.begin(integrityCollectionEpoch(), pair.frame);
        for (const auto &m : commands) { (void)m; source.record(FrameIntegrityOutcome::accepted); }
        PreviewFramePart part; part.integrity = source.part(0, true);
        pair.a->render(commands, part);
        commands[1].worldQuery = commands[3].worldQuery = other;
        pair.b->render(commands, part);
        ac.push_back(Access::encode(*pair.a)); bc.push_back(Access::encode(*pair.b));
        aq.push_back(query->result); bq.push_back(other->result);
        pair.a->submitToGpu(); pair.b->submitToGpu();
    }
    std::vector<MetalFrameTimings> at, bt;
    pair.a->takeCompletedTimings(at); pair.b->takeCompletedTimings(bt);
    require(at.empty() && bt.empty() && pair.b->nativeDisplayMrtInfo().applied == 3,
            "Three real native-display commands must remain genuinely held, not complete/reuse early");
    release.signal(); // Before wait/fourth ensure, and RAII before either renderer destructor on failure.
    pair.a->waitForGpu(); pair.b->waitForGpu();
    pair.a->takeCompletedTimings(at); pair.b->takeCompletedTimings(bt);
    require(at.size() == 3 && bt.size() == 3, "Held native display real completion count");
    for (unsigned frame = 0; frame != 3; ++frame) {
        compare(ac[frame], bc[frame], true);
        require(at[frame].completedFrameId == frame + 1 && bt[frame].completedFrameId == frame + 1 &&
                    at[frame].gpuSucceeded && bt[frame].gpuSucceeded &&
                    at[frame].completedIntegrity.complete() && bt[frame].completedIntegrity.complete() &&
                    aq[frame]->samples.load() == 64 * 32 && bq[frame]->samples.load() == 64 * 32,
                "MRT must preserve immutable gamma/image ownership, query exclusion and ordered complete proofs");
    }
}
inline void run() {
    Policy policy;
    D::Settings settings;
    D::Collection collection;
    auto exact = graphicsSettings(); exact.antialiasing = AntialiasingMode::Off; exact.brightnessPercent = 100;
    require(setGraphicsSettings(exact), "Select exact native MRT settings");
    rawCases(17, 9); rawCases(256, 64); rawCases(3440, 1440);
    negatives(); centeredCase(64, 32, 66); centeredCase(2560, 1440, 3440);
    unavailablePipeline(); heldFrames(); actualDrawable();
    std::fprintf(stderr, "[MetalNativeDisplayMrt] PASS all-byte native3440/NPOT/RGBA+BGRA/ramp/one-hot/eligibility/held3/query/proof oracle\n");
}
}
inline void runMetalNativeDisplayMrtTests() { DarkRecomp::MetalNativeDisplayMrtRegression::run(); }
