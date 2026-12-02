#pragma once
#include "renderer/metal/engine_preview_metal.h"
#include "renderer/engine/display_gamma.h"
#include "runtime/native/graphics_settings.h"
#import <AppKit/AppKit.h>
#import <QuartzCore/CAMetalLayer.h>
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstdio>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace DarkRecomp::MetalCalibrationLoadRegression {
using namespace Native;
inline void require(bool value, const char *message) { if (!value) throw std::runtime_error(message); }
struct Environment {
    std::optional<std::string> saved;
    Environment() { if (const auto *p = std::getenv("DARK_METAL_CALIBRATION_DONTCARE")) saved = p; }
    ~Environment() {
        if (saved) setenv("DARK_METAL_CALIBRATION_DONTCARE", saved->c_str(), 1);
        else unsetenv("DARK_METAL_CALIBRATION_DONTCARE");
    }
};
struct Settings {
    GraphicsSettings saved = graphicsSettings();
    ~Settings() { setGraphicsSettings(saved); }
};
struct Collection {
    Collection() {
        require(!integrityCollectionEpoch(), "Calibration fixture requires isolated integrity collection");
        setFrameIntegrityCollectionEnabled(true);
    }
    ~Collection() { setFrameIntegrityCollectionEnabled(false); }
};
inline std::shared_ptr<DisplayGamma> lut(unsigned kind) {
    auto g = std::make_shared<DisplayGamma>();
    g->piecewise = kind == 3;
    for (unsigned i = 0; i < (g->piecewise ? 128u : 256u); ++i)
        for (unsigned c = 0; c < 3; ++c) {
            const uint32_t base = kind == 0 ? 0 : kind == 1 ? (i * 65472u + 127) / 255
                                  : kind == 2 ? ((i * i * 65472u + 32512) / 65025)
                                              : i * 512;
            g->entries[i * 3 + c] = {base, g->piecewise ? 512u : 0u};
        }
    return g;
}
inline SimpleMesh image(unsigned width, unsigned height, unsigned salt) {
    SimpleMesh m;
    auto data = std::make_shared<ColorImage>();
    data->width = width; data->height = height; data->authoredMips = true;
    data->pixels.resize(size_t(width) * height * 4);
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width; ++x) {
            const size_t p = (size_t(y) * width + x) * 4;
            data->pixels[p] = uint8_t(x * 37 + y * 11 + salt * 19);
            data->pixels[p + 1] = uint8_t(x * 3 + y * 71 + salt * 13);
            data->pixels[p + 2] = uint8_t(x * 89 + y * 7 + salt * 29);
            data->pixels[p + 3] = uint8_t(x + y * 17 + salt);
        }
    m.colorTexture = data; m.opaque = true;
    m.vertices = {{{-1, 1, 0}, {0, 0}, {1, 1, 1, 1}},
                  {{-1, -1, 0}, {0, 1}, {1, 1, 1, 1}},
                  {{1, 1, 0}, {1, 0}, {1, 1, 1, 1}},
                  {{1, -1, 0}, {1, 1}, {1, 1, 1, 1}}};
    m.indices = {0, 1, 2, 2, 1, 3};
    for (unsigned i = 0; i < 4; ++i) m.projection[i * 5] = 1;
    return m;
}
inline void expectPoison(const std::vector<uint8_t> &bytes, std::array<uint8_t, 4> poison) {
    for (size_t i = 0; i < bytes.size(); ++i)
        require(bytes[i] == poison[i % 4], "Calibration poison must reach every actual GPU byte");
}
inline void run() {
    Environment environment;
    Settings restore;
    Collection collection;
    const auto epoch = integrityCollectionEpoch();
    for (const auto extent : {std::array<unsigned, 2>{17, 9}, std::array<unsigned, 2>{73, 41}}) {
        const auto width = extent[0], height = extent[1];
        NSView *aView = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, width, height)];
        NSView *bView = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, width, height)];
        setenv("DARK_METAL_CALIBRATION_DONTCARE", "0", 1);
        EnginePreviewMetal baseline((__bridge void *)aView, width, height);
        setenv("DARK_METAL_CALIBRATION_DONTCARE", "1", 1);
        EnginePreviewMetal candidate((__bridge void *)bView, width, height);
        CAMetalLayer *aLayer = (CAMetalLayer *)aView.layer.sublayers.firstObject;
        CAMetalLayer *bLayer = (CAMetalLayer *)bView.layer.sublayers.firstObject;
        require([aLayer isKindOfClass:CAMetalLayer.class] &&
                    [bLayer isKindOfClass:CAMetalLayer.class],
                "Calibration must exercise the actual Metal presentation children");
        require(!baseline.calibrationInfo().dontCareRequested && candidate.calibrationInfo().dontCareRequested,
                "Calibration policy must be captured independently at construction");
        uint64_t frameId = 0, gammaFrames = 0;
        std::vector<std::shared_ptr<WorldQueryResult>> queriesA, queriesB;
        const auto render = [&](EnginePreviewMetal &renderer, const SimpleMesh &picture,
                                const std::shared_ptr<DisplayGamma> &gamma,
                                std::vector<std::shared_ptr<WorldQueryResult>> &queries) {
            std::vector<SimpleMesh> commands;
            if (gamma) { SimpleMesh state; state.displayGamma = gamma; commands.push_back(state); }
            auto q = std::make_shared<WorldQuery>(); q->result = std::make_shared<WorldQueryResult>();
            SimpleMesh begin, end; begin.worldQuery = end.worldQuery = q; begin.worldQueryBegin = true;
            commands.push_back(begin); commands.push_back(picture); commands.push_back(end);
            FrameIntegrityAccumulator source; source.begin(epoch, frameId);
            for (size_t i = 0; i < commands.size(); ++i) source.record(FrameIntegrityOutcome::accepted);
            PreviewFramePart part; part.integrity = source.part(0, true);
            renderer.render(commands, part); renderer.copyToDisplay();
            require(renderer.frameIntegrity().complete() && renderer.frameIntegrity().frameId == frameId,
                    "Calibration experiment must preserve complete matching frame receipts");
            queries.push_back(q->result);
        };
        const auto compare = [&](bool black) {
            const auto a = baseline.readCalibrationPixels(), b = candidate.readCalibrationPixels();
            require(a.size() == size_t(width) * height * 4 && a == b,
                    "Load/DontCare must match every calibrated byte, including all edges and alpha");
            if (black)
                for (size_t i = 0; i < a.size(); ++i)
                    require(a[i] == (i % 4 == 3 ? 255 : 0),
                            "Full black gamma must overwrite every poisoned byte including edge alpha");
            auto x = baseline.calibrationInfo(), y = candidate.calibrationInfo();
            require(x.passes == gammaFrames && !x.dontCarePasses && y.passes == gammaFrames &&
                        y.dontCarePasses == gammaFrames && x.lastFrameId == frameId && y.lastFrameId == frameId,
                    "Only real full calibration passes may increment the applied counter");
        };
        constexpr std::array<uint8_t, 4> poison{17, 223, 61, 37};
        baseline.poisonCalibration(poison); candidate.poisonCalibration(poison);
        expectPoison(baseline.readCalibrationPixels(), poison);
        expectPoison(candidate.readCalibrationPixels(), poison);
        auto settings = graphicsSettings(); settings.antialiasing = AntialiasingMode::Off;
        require(setGraphicsSettings(settings), "Select exact calibration test settings");
        ++frameId;
        const auto first = image(width, height, 0);
        render(baseline, first, {}, queriesA); render(candidate, first, {}, queriesB);
        require(!baseline.calibrationInfo().passes && !candidate.calibrationInfo().dontCarePasses,
                "No gamma means no calibration pass or generic discard change");
        expectPoison(candidate.readCalibrationPixels(), poison);
        for (unsigned kind = 0; kind < 4; ++kind)
            for (bool fxaa : {false, true})
                for (bool scaled : {false, true}) {
                    settings.antialiasing = fxaa ? AntialiasingMode::FXAA : AntialiasingMode::Off;
                    require(setGraphicsSettings(settings), "Select calibration downstream AA path");
                    const CGSize drawableSize = CGSizeMake(width + (scaled ? 13 : 0), height + (scaled ? 7 : 0));
                    aLayer.drawableSize = drawableSize;
                    bLayer.drawableSize = drawableSize;
                    baseline.poisonCalibration(poison); candidate.poisonCalibration(poison);
                    expectPoison(baseline.readCalibrationPixels(), poison);
                    expectPoison(candidate.readCalibrationPixels(), poison);
                    ++frameId; ++gammaFrames;
                    const auto picture = image(width, height, unsigned(frameId));
                    const auto gamma = lut(kind);
                    render(baseline, picture, gamma, queriesA); render(candidate, picture, gamma, queriesB);
                    compare(kind == 0);
                }
        // No CPU readbacks between these submissions: LUT snapshots, query
        // ownership and the final full overwrite must survive queued rendering.
        baseline.poisonCalibration(poison); candidate.poisonCalibration(poison);
        for (unsigned i = 0; i < 5; ++i) {
            ++frameId; ++gammaFrames;
            const auto picture = image(width, height, unsigned(frameId));
            const auto gamma = lut(1 + i % 3);
            render(baseline, picture, gamma, queriesA); render(candidate, picture, gamma, queriesB);
        }
        compare(false);
        baseline.waitForGpu(); candidate.waitForGpu();
        std::vector<MetalFrameTimings> aTimes, bTimes;
        baseline.takeCompletedTimings(aTimes); candidate.takeCompletedTimings(bTimes);
        require(aTimes.size() == frameId && bTimes.size() == frameId,
                "Poison/readback diagnostics must not fabricate logical GPU frames");
        for (size_t i = 0; i < aTimes.size(); ++i) {
            require(aTimes[i].gpuSucceeded && bTimes[i].gpuSucceeded &&
                        aTimes[i].completedFrameId == i + 1 && bTimes[i].completedFrameId == i + 1 &&
                        aTimes[i].completedIntegrity.complete() && bTimes[i].completedIntegrity.complete() &&
                        aTimes[i].completedIntegrity.frameId == i + 1 &&
                        bTimes[i].completedIntegrity.frameId == i + 1,
                    "Calibration A/B must preserve actual ordered GPU completion proofs");
            require(queriesA[i]->samples.load() == uint64_t(width) * height &&
                        queriesB[i]->samples.load() == uint64_t(width) * height,
                    "Calibration/diagnostic helpers must not enter guest visibility queries");
        }
    }
    std::fprintf(stderr, "[MetalCalibrationLoad] PASS actual RGBA8 bytes, poison, NPOT, gamma, FXAA, scaling, async proofs/queries\n");
}
} // namespace DarkRecomp::MetalCalibrationLoadRegression
inline void runMetalCalibrationLoadTests() { DarkRecomp::MetalCalibrationLoadRegression::run(); }
