#pragma once
#include "metal_display_precision_tests.h"

namespace DarkRecomp::MetalDisplayFetchRegression {
using namespace Native;
namespace P = MetalDisplayPrecisionRegression;
namespace U = MetalUnusedDepthRegression;
using Access = MetalDisplayPrecisionTestAccess;
using Info = MetalDisplayFetchInfo;
inline void require(bool value, const char *message) { if (!value) throw std::runtime_error(message); }
struct Environment {
    const char *name;
    std::optional<std::string> saved;
    Environment(const char *key, const char *value) : name(key) {
        if (const char *old = std::getenv(name)) saved = old;
        require(setenv(name, value, 1) == 0, "Set display-fetch fixture policy");
    }
    ~Environment() { if (saved) setenv(name, saved->c_str(), 1); else unsetenv(name); }
};
struct Restore {
    GraphicsSettings settings = graphicsSettings();
    Environment fetch{"DARK_METAL_DISPLAY_FETCH", "0"};
    Environment mrt{"DARK_METAL_NATIVE_DISPLAY_MRT", "0"};
    Environment discard{"DARK_METAL_CALIBRATION_DONTCARE", "0"};
    Restore() {
        require(!integrityCollectionEpoch(), "Display-fetch fixture owns its collection epoch");
        setFrameIntegrityCollectionEnabled(true);
    }
    ~Restore() { setFrameIntegrityCollectionEnabled(false); setGraphicsSettings(settings); }
};
struct Pair {
    std::unique_ptr<P::Fixture> off, on;
    Pair(unsigned width, unsigned height, bool original = true, unsigned scale = 1) {
        { Environment policy("DARK_METAL_DISPLAY_FETCH", "0");
          off = std::make_unique<P::Fixture>(width, height, original, scale); }
        { Environment policy("DARK_METAL_DISPLAY_FETCH", "1");
          on = std::make_unique<P::Fixture>(width, height, original, scale); }
        require(!off->renderer->displayFetchInfo().requested && on->renderer->displayFetchInfo().requested,
                "Display-fetch policy must be captured independently at construction");
    }
    void render(const std::vector<SimpleMesh> &commands) { off->render(commands); on->render(commands); }
    void upload(const std::vector<uint32_t> &words) {
        Access::uploadTarget(*off->renderer, words); Access::uploadTarget(*on->renderer, words);
    }
    void submit() {
        off->submit(); on->submit();
        require(P::sameProof(off->source, on->source) &&
                    P::sameProof(off->pending.back(), on->pending.back()),
                "Display-fetch must preserve exact owned source/encode proof outcomes");
    }
    void wait() { off->wait(); on->wait(); }
};
struct Captures { Access::Capture off, on; };
inline Captures capture(Pair &pair, unsigned w = 0, unsigned h = 0, unsigned format = 80) {
    Captures result{Access::encode(*pair.off->renderer, w, h, format),
                    Access::encode(*pair.on->renderer, w, h, format)};
    require(result.off.frameId == pair.off->frame && result.on.frameId == pair.on->frame &&
                result.off.frameId == result.on.frameId && result.off.displayedFormat == format &&
                result.on.displayedFormat == format, "Display-fetch capture owns the actual frame and format");
    return result;
}
inline void compare(const Captures &pair) {
    const auto &a = pair.off, &b = pair.on;
    require(a.width == b.width && a.height == b.height && a.displayWidth == b.displayWidth &&
                a.displayHeight == b.displayHeight && a.targetFormat == b.targetFormat &&
                a.calibratedFormat == b.calibratedFormat && a.displayedFormat == b.displayedFormat,
            "Display-fetch raw capture extent/format agreement");
    for (unsigned y = 0; y != a.height; ++y) for (unsigned x = 0; x != a.width; ++x) {
        P::equal(P::raw(b.target, b.rowBytes, x, y), P::raw(a.target, a.rowBytes, x, y), "Fetch raw target", x, y);
        P::equal(P::raw(b.calibrated, b.rowBytes, x, y), P::raw(a.calibrated, a.rowBytes, x, y), "Fetch stored calibrated10", x, y);
    }
    for (unsigned y = 0; y != a.displayHeight; ++y) for (unsigned x = 0; x != a.displayWidth; ++x)
        P::equal(P::raw(b.displayed, b.displayRowBytes, x, y), P::raw(a.displayed, a.displayRowBytes, x, y), "Fetch final native bytes", x, y);
}
inline std::shared_ptr<DisplayGamma> ramp(unsigned offset) {
    auto lut = P::ramp(0);
    for (unsigned i = 0; i != 128 * 3; ++i) lut->entries[i][0] += offset;
    return lut;
}
inline std::vector<uint32_t> pattern(unsigned width, unsigned height) {
    std::vector<uint32_t> words(size_t(width) * height);
    for (unsigned y = 0; y != height; ++y) for (unsigned x = 0; x != width; ++x) {
        const unsigned i = y * width + x, q = (i & 1) ? 1023 - ((i / 2) & 1023) : (i / 2) & 1023;
        words[size_t(y) * width + x] = P::pack10(q, (q * 341 + 17) & 1023, (q * 593 + 73) & 1023, i & 3);
    }
    return words;
}
inline void applied(Pair &pair, const Info &before) {
    const auto after = pair.on->renderer->displayFetchInfo();
    require(after.calls == before.calls + 1 && after.eligible == before.eligible + 1 &&
                after.applied == before.applied + 1 && after.fallbacks == before.fallbacks &&
                after.nativePasses == before.nativePasses + 1 && after.nativeDraws == before.nativeDraws + 2 &&
                after.lastAppliedFrameId == pair.on->frame,
            "Eligible real display-fetch must actually encode one pass/two draws for this frame");
    const auto off = pair.off->renderer->displayFetchInfo();
    require(!off.requested && !off.calls && !off.applied && !off.nativePasses && !off.nativeDraws,
            "Disabled display-fetch policy must retain inert new counters");
}
inline void publicCalibration(Pair &pair, const Captures &captures) {
    const auto a = pair.off->renderer->readCalibrationPixels(), b = pair.on->renderer->readCalibrationPixels();
    require(a == b && a.size() == size_t(captures.on.width) * captures.on.height * 4,
            "Public calibration RGBA8 readback must remain unchanged");
    for (unsigned y = 0; y != captures.on.height; ++y) for (unsigned x = 0; x != captures.on.width; ++x) {
        uint32_t got; std::memcpy(&got, b.data() + (size_t(y) * captures.on.width + x) * 4, 4);
        P::equal(got, P::decoded8(P::raw(captures.on.calibrated, captures.on.rowBytes, x, y)),
                 "Public fetch calibration CPU decode", x, y);
    }
}
inline void packedCases() {
    P::settings(); Pair pair(64, 16); const auto words = pattern(64, 16);
    for (unsigned offset : {0u, 31u, 32u, 33u}) {
        const auto lut = ramp(offset); pair.render({P::gamma(lut), P::neutral()}); pair.upload(words);
        const auto before = pair.on->renderer->displayFetchInfo(); const auto captures = capture(pair);
        applied(pair, before); pair.submit(); pair.wait(); compare(captures);
        if (offset != 32) { // Exact half-code ties use the actual legacy hardware oracle.
            P::verify(captures.off, words, *lut); P::verify(captures.on, words, *lut);
        }
        if (!offset) {
            std::array<std::array<bool, 1024>, 3> observed{};
            for (unsigned y = 0; y != 16; ++y) for (unsigned x = 0; x != 64; ++x)
                for (unsigned c = 0; c != 3; ++c)
                    observed[c][P::channel(P::raw(captures.on.calibrated, captures.on.rowBytes, x, y), 90, c)] = true;
            for (const auto &channel : observed)
                require(std::count(channel.begin(), channel.end(), true) == 1024, "Fetch identity must actually observe every RGB10 code");
            publicCalibration(pair, captures);
        }
    }
    {
        const auto lut = P::ramp(3); // Actual normal/non-PWL LUT branch, all input codes.
        pair.render({P::gamma(lut), P::neutral()}); pair.upload(words);
        const auto before = pair.on->renderer->displayFetchInfo(); const auto captures = capture(pair);
        applied(pair, before); pair.submit(); pair.wait(); compare(captures);
        P::verify(captures.off, words, *lut); P::verify(captures.on, words, *lut);
    }
    // Native non-power-of-two geometry and sharp neighbors retain hardware ties.
    P::settings(); Pair native(3440, 1440, true, 2); const auto nativeWords = pattern(3440, 1440);
    native.render({P::gamma(ramp(32)), P::neutral()}); native.upload(nativeWords);
    const auto before = native.on->renderer->displayFetchInfo(); const auto captures = capture(native);
    applied(native, before); native.submit(); native.wait(); compare(captures);
}
inline void fallbackCase(unsigned brightness, AntialiasingMode aa, bool original, bool gamma,
                         unsigned outW, unsigned outH, unsigned format, uint64_t Info::*reason) {
    P::settings(brightness, aa); Pair pair(64, 16, original); auto words = pattern(64, 16);
    if (!original) for (auto &word : words) word = P::decoded8(word);
    auto commands = std::vector<SimpleMesh>{P::neutral()}; if (gamma) commands.insert(commands.begin(), P::gamma(ramp(0)));
    pair.render(commands); pair.upload(words); const auto before = pair.on->renderer->displayFetchInfo();
    const auto captures = capture(pair, outW, outH, format); pair.submit(); pair.wait(); compare(captures);
    const auto after = pair.on->renderer->displayFetchInfo();
    require(after.calls == before.calls + 1 && after.applied == before.applied &&
                after.fallbacks == before.fallbacks + 1 && after.*reason == before.*reason + 1 &&
                after.nativePasses == before.nativePasses + (gamma ? 2 : 1) &&
                after.nativeDraws == before.nativeDraws + (gamma ? 2 : 1),
            "Actual safe fallback must retain original work and its exact first-gate counter");
}
inline void activeQuery() {
    P::settings(); Pair pair(16, 16); std::array<std::shared_ptr<WorldQuery>, 2> queries;
    for (unsigned i = 0; i != 2; ++i) {
        queries[i] = std::make_shared<WorldQuery>(); queries[i]->result = std::make_shared<WorldQueryResult>();
        SimpleMesh begin; begin.worldQuery = queries[i]; begin.worldQueryBegin = true;
        auto commands = std::vector<SimpleMesh>{P::gamma(ramp(0)), P::neutral(), begin, U::command(U::draw({1, 0, 0, 1}))};
        (i ? pair.on : pair.off)->render(commands);
    }
    const auto before = pair.on->renderer->displayFetchInfo(); const auto captures = capture(pair);
    // This deliberately open query makes the otherwise sealed frame invalid.
    // Do not route it through the complete-only positive fixture submission.
    std::array<FrameIntegrityProof, 2> proofs;
    const std::array<P::Fixture *, 2> fixtures{pair.off.get(), pair.on.get()};
    for (unsigned i = 0; i != 2; ++i) {
        auto &f = *fixtures[i]; f.renderer->submitToGpu(); proofs[i] = f.renderer->frameIntegrity();
        require(!proofs[i].complete() && proofs[i].sealed && proofs[i].epoch == f.source.epoch &&
                    proofs[i].frameId == f.frame &&
                    (proofs[i].reasons & frameIntegrityReason(FrameIntegrityReason::invalidState)),
                "Open-query frame must remain explicitly incomplete with invalidState");
    }
    require(P::sameProof(proofs[0], proofs[1]) && P::sameProof(pair.off->source, pair.on->source),
            "Fetch query fallback must retain exact incomplete proof outcomes");
    for (unsigned i = 0; i != 2; ++i) {
        auto &f = *fixtures[i]; f.renderer->waitForGpu();
        std::vector<MetalFrameTimings> completed; f.renderer->takeCompletedTimings(completed);
        require(completed.size() == 1 && completed[0].gpuSucceeded && completed[0].gpuMilliseconds > 0 &&
                    completed[0].completedFrameId == f.frame && !completed[0].droppedCompletionRecords &&
                    P::sameProof(completed[0].completedIntegrity, proofs[i]) &&
                    !completed[0].completedIntegrity.complete(),
                "Actual GPU completion must retain the same immutable incomplete query-frame receipt");
    }
    compare(captures);
    const auto after = pair.on->renderer->displayFetchInfo();
    require(after.queryFallbacks == before.queryFallbacks + 1 && after.fallbacks == before.fallbacks + 1 &&
                after.applied == before.applied && queries[0]->result->samples.load() > 0 &&
                queries[0]->result->samples.load() == queries[1]->result->samples.load(),
            "Actual open query must retain legacy display samples, pixels and proof through fallback");
}
inline void heldWorld() {
    P::settings(); Pair pair(32, 32, true, 2);
    using Hold = MetalVertexConstantArenaTestAccess;
    P::Release a{Hold::makeEvent(*pair.off->renderer)}, b{Hold::makeEvent(*pair.on->renderer)};
    require(a.event && b.event, "Display-fetch held-frame shared events");
    Hold::holdCommand(*pair.off->renderer, a.event, 1); Hold::holdCommand(*pair.on->renderer, b.event, 1);
    std::vector<Captures> captures; std::array<U::Batch, 3> off, on; std::array<DisplayGamma, 3> expected;
    for (unsigned i = 0; i != 3; ++i) {
        auto lutA = P::ramp(i), lutB = std::make_shared<DisplayGamma>(*lutA); expected[i] = *lutA;
        off[i] = P::chain(lutA, i); on[i] = P::chain(lutB, i);
        pair.off->render(off[i].commands, true); pair.on->render(on[i].commands, true);
        P::presentIdentity(*pair.off); P::presentIdentity(*pair.on);
        const auto before = pair.on->renderer->displayFetchInfo(); captures.push_back(capture(pair));
        applied(pair, before); P::displayIdentity(*pair.off); P::displayIdentity(*pair.on); pair.submit();
        off[i].commands.clear(); on[i].commands.clear();
        lutA->entries.fill({0, 0}); lutB->entries.fill({0, 0}); // Submitted immutable LUT buffers must survive.
    }
    for (auto *f : {pair.off.get(), pair.on.get()}) {
        std::vector<MetalFrameTimings> none; f->renderer->takeCompletedTimings(none);
        require(none.empty(), "All three display-fetch frames must genuinely remain in flight");
    }
    a.signal(); b.signal(); pair.wait();
    for (unsigned i = 0; i != 3; ++i) {
        compare(captures[i]); P::verify(captures[i].off, P::stripes(2, i), expected[i]);
        P::verify(captures[i].on, P::stripes(2, i), expected[i]); U::verify(off[i]); U::verify(on[i]);
        require(captures[i].on.frameId == i + 1, "Held display capture identity must remain immutable");
    }
    for (auto *f : {pair.off.get(), pair.on.get()}) {
        require(f->renderer->resizeRenderTarget(48, 32, 2), "Display-fetch resize"); f->checkFormats();
    }
    const auto lut = ramp(0);
    const auto words = pattern(48, 32);
    pair.render({P::gamma(lut), P::neutral()}); pair.upload(words);
    const auto before = pair.on->renderer->displayFetchInfo(); const auto afterResize = capture(pair);
    applied(pair, before); pair.submit(); pair.wait(); compare(afterResize); P::verify(afterResize.on, words, *lut);
}
inline void run() {
    Restore restore; packedCases();
    for (unsigned brightness : {73u, 125u})
        fallbackCase(brightness, AntialiasingMode::Off, true, true, 0, 0, 80, &Info::settingsFallbacks);
    fallbackCase(100, AntialiasingMode::FXAA, true, true, 0, 0, 80, &Info::settingsFallbacks);
    fallbackCase(100, AntialiasingMode::Off, false, true, 0, 0, 80, &Info::precisionFallbacks);
    fallbackCase(100, AntialiasingMode::Off, true, false, 0, 0, 80, &Info::gammaFallbacks);
    fallbackCase(100, AntialiasingMode::Off, true, true, 67, 17, 80, &Info::textureFallbacks);
    fallbackCase(100, AntialiasingMode::Off, true, true, 0, 0, 70, &Info::textureFallbacks);
    activeQuery(); heldWorld();
    std::fprintf(stderr, "[MetalDisplayFetch] PASS actual-fetch/raw10/BGRA8/1024codes/half-ties/native3440/fallbacks/query/partial/depth/stencil/held3/resize/proofs\n");
}
} // namespace DarkRecomp::MetalDisplayFetchRegression
inline void runMetalDisplayFetchTests() { DarkRecomp::MetalDisplayFetchRegression::run(); }
