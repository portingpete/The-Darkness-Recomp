#pragma once
#include "metal_display_precision_tests.h"
#include "renderer/metal/present_blit_test_access.h"
#include <cmath>
#include <limits>

namespace DarkRecomp::MetalPresentBlitRegression {
namespace P = MetalDisplayPrecisionRegression;
namespace U = MetalUnusedDepthRegression;
using namespace Native;
using Access = MetalPresentBlitTestAccess;
using E = Access::Eligibility;
inline void require(bool ok, const char *message) { if (!ok) throw std::runtime_error(message); }
struct Policy {
    std::optional<std::string> saved;
    Policy() { if (const auto *p = std::getenv("DARK_METAL_PRESENT_BLIT")) saved = p; }
    ~Policy() { if (saved) setenv("DARK_METAL_PRESENT_BLIT", saved->c_str(), 1);
                else unsetenv("DARK_METAL_PRESENT_BLIT"); }
};
struct Pair {
    std::unique_ptr<P::Fixture> off, on;
    Pair(unsigned width, unsigned height, unsigned scale = 1) {
        require(setenv("DARK_METAL_PRESENT_BLIT", "0", 1) == 0, "Set baseline present transport");
        off = std::make_unique<P::Fixture>(width, height, true, scale);
        require(setenv("DARK_METAL_PRESENT_BLIT", "1", 1) == 0, "Set candidate present transport");
        on = std::make_unique<P::Fixture>(width, height, true, scale);
        require(!off->renderer->presentBlitInfo().requested && on->renderer->presentBlitInfo().requested,
                "Present transport policy must be fixed independently at each construction");
    }
    void submit() {
        off->submit(); on->submit();
        require(P::sameProof(off->pending.back(), on->pending.back()),
                "Equivalent WorldPresent transport must preserve exact complete encode counts/identity");
    }
    void wait() { off->wait(); on->wait(); }
};
inline WorldTexture descriptor(unsigned width, unsigned height, unsigned format = 54) {
    return {53600, 0x4000, width, height, format, 0};
}
inline SimpleMesh present(const WorldTexture &texture) {
    SimpleMesh m; m.worldPresent = std::make_shared<WorldTexture>(texture); return m;
}
inline std::vector<uint32_t> pattern(unsigned width, unsigned height, unsigned salt = 0) {
    std::vector<uint32_t> words(size_t(width) * height);
    for (unsigned y = 0; y != height; ++y)
        for (unsigned x = 0; x != width; ++x) {
            const auto index = size_t(y) * width + x;
            if (width == 3440) {
                const unsigned low = P::codes[(x / 2 + y * 3 + salt) % P::codes.size()];
                const bool high = (x ^ y ^ salt) & 1;
                const unsigned r = high ? 1023 - low : low;
                words[index] = P::pack10(r, 1023 - r, (x & 2) ? 1023 - r : high ? 0 : 1023,
                                         (x + y + salt) % 4);
            } else {
                const unsigned q = unsigned((index + salt * 137) % 1024);
                words[index] = P::pack10(q, 1023 - q, q * 73 % 1024, (q + salt) % 4);
            }
        }
    return words;
}
inline void info(const Pair &pair, uint64_t applied, uint64_t fallbacks = 0) {
    const auto a = pair.off->renderer->presentBlitInfo(), b = pair.on->renderer->presentBlitInfo();
    require(!a.requested && !a.attempted && !a.eligible && !a.applied && !a.failed && !a.fallbacks,
            "Disabled present transport must keep legacy behavior and untouched hot counters");
    require(b.requested && b.attempted == applied + fallbacks && b.eligible == applied &&
                b.applied == applied && !b.failed && b.fallbacks == fallbacks &&
                (!applied || b.lastAppliedFrameId == pair.on->frame),
            "Present-copy oracle must exercise the requested real dispatch, not an all-fallback path");
}
inline void capturedIdentity(const P::Fixture &f, const WorldTexture &texture, unsigned actualFormat) {
    const auto i = f.renderer->displayPrecisionInfo();
    require(i.lastCapturedPresentObject == texture.object && i.lastCapturedPresentStorage == texture.storage &&
                i.lastCapturedPresentKey == texture.key() && i.lastCapturedPresentFormat == texture.format &&
                i.lastResolvedSourceFormat == actualFormat && i.lastPresentFrameId == f.frame &&
                i.lastEncodedDisplayFrameId == f.frame && i.lastEncodedPresentKey == texture.key() &&
                i.lastEncodedCapturedPresentFormat == texture.format && i.lastEncodedSourceFormat == actualFormat,
            "Present copy must retain the actual captured/resolved source and display-frame linkage");
}
inline void verifyPair(const P::Access::Capture &a, const P::Access::Capture &b,
                       const std::vector<uint32_t> &expected, const DisplayGamma &lut) {
    // This is the Source42 rational oracle, not a comparison against a second
    // implementation of the candidate. It checks every raw packed10/alpha bit
    // and independently calibrated10/finalBGRA8 pixel in both transports.
    P::verify(a, expected, lut); P::verify(b, expected, lut);
}
inline void rawCopies() {
    P::settings();
    for (const auto extent : {std::array<unsigned, 2>{64, 16}, std::array<unsigned, 2>{3440, 1440}}) {
        const auto width = extent[0], height = extent[1], scale = width == 3440 ? 2u : 1u;
        Pair pair(width, height, scale);
        const auto texture = descriptor(width / scale, height / scale);
        auto input = pattern(width, height); const auto expected = input;
        const auto lut = P::ramp(1);
        Access::seedResolved(*pair.off->renderer, texture, input);
        Access::seedResolved(*pair.on->renderer, texture, input);
        std::fill(input.begin(), input.end(), 0xdeadbeefu); // Upload must own its bytes already.
        pair.off->render({P::gamma(lut), present(texture)});
        pair.on->render({P::gamma(lut), present(texture)});
        const auto a = pair.off->capture(), b = pair.on->capture();
        capturedIdentity(*pair.off, texture, P::rgb10); capturedIdentity(*pair.on, texture, P::rgb10);
        pair.submit(); pair.wait(); verifyPair(a, b, expected, *lut); info(pair, 1);
    }
}
inline void realResolve() {
    P::settings();
    for (unsigned scale : {1u, 2u}) {
        Pair pair(U::extent * scale, U::extent * scale, scale);
        const auto lut = P::ramp(2); auto aCommands = P::chain(lut), bCommands = P::chain(lut);
        pair.off->render(aCommands.commands, true); pair.on->render(bCommands.commands, true);
        const auto a = pair.off->capture(), b = pair.on->capture();
        P::presentIdentity(*pair.off); P::presentIdentity(*pair.on);
        P::displayIdentity(*pair.off); P::displayIdentity(*pair.on);
        pair.submit(); pair.wait(); U::verify(aCommands); U::verify(bCommands);
        verifyPair(a, b, P::stripes(scale), *lut); info(pair, 1);
    }
}
inline SimpleMesh overlay(bool rightHalf, std::array<uint8_t, 4> color) {
    auto pixels = std::make_shared<ColorImage>();
    pixels->width = pixels->height = 1; pixels->authoredMips = true;
    pixels->pixels.assign(color.begin(), color.end());
    SimpleMesh m; m.colorTexture = pixels; m.opaque = true;
    const float left = rightHalf ? 0.0f : -1.0f;
    m.vertices = {{{left, 1, 0}, {0, 0}, {1, 1, 1, 1}},
                  {{left, -1, 0}, {0, 1}, {1, 1, 1, 1}},
                  {{1, 1, 0}, {1, 0}, {1, 1, 1, 1}},
                  {{1, -1, 0}, {1, 1}, {1, 1, 1, 1}}};
    m.indices = {0, 1, 2, 2, 1, 3};
    for (unsigned i = 0; i != 4; ++i) m.projection[i * 5] = 1;
    return m;
}
inline void ordering() {
    P::settings(); Pair pair(16, 16); const auto texture = descriptor(16, 16);
    const auto input = pattern(16, 16); auto expected = input; const auto lut = P::ramp(1);
    for (unsigned y = 0; y != 16; ++y)
        for (unsigned x = 8; x != 16; ++x) expected[y * 16 + x] = P::pack10(0, 0, 1023);
    Access::seedResolved(*pair.off->renderer, texture, input); Access::seedResolved(*pair.on->renderer, texture, input);
    const std::vector<SimpleMesh> commands{P::gamma(lut), overlay(false, {255, 0, 0, 255}),
                                           present(texture), overlay(true, {0, 0, 255, 255})};
    // The split is exactly between draw-before and copy/draw-after. It checks
    // render-store/blit/reopen ordering and cached pipeline/binding invalidation.
    pair.off->render(commands, true); pair.on->render(commands, true);
    const auto a = pair.off->capture(), b = pair.on->capture();
    pair.submit(); pair.wait(); verifyPair(a, b, expected, *lut); info(pair, 1);
}
inline void safeFallbacks() {
    P::settings();
    for (unsigned kind = 0; kind != 3; ++kind) {
        Pair pair(16, 16); const auto texture = descriptor(16, 16, kind == 0 ? 6 : 54);
        const auto lut = P::ramp(1);
        const unsigned sourceWidth = kind == 1 ? 8 : 16;
        const auto format = kind == 0 ? MTLPixelFormatRGBA8Unorm : MTLPixelFormatRGB10A2Unorm;
        auto input = pattern(sourceWidth, 16);
        std::vector<uint32_t> expected(16 * 16, P::pack10(0, 0, 0));
        if (kind == 0) for (auto &word : input) word = P::decoded8(word);
        for (unsigned y = 0; y != 16; ++y)
            for (unsigned x = 0; x != sourceWidth; ++x) {
                auto word = input[y * sourceWidth + x];
                if (kind == 0)
                    word = P::pack10(P::nearest(uint64_t(word & 255) * 1023, 255),
                                     P::nearest(uint64_t(word >> 8 & 255) * 1023, 255),
                                     P::nearest(uint64_t(word >> 16 & 255) * 1023, 255),
                                     P::nearest(uint64_t(word >> 24) * 3, 255));
                expected[y * 16 + x] = word;
            }
        Access::seedResolved(*pair.off->renderer, texture, input, format, sourceWidth, 16);
        Access::seedResolved(*pair.on->renderer, texture, input, format, sourceWidth, 16);
        const auto commands = [&](U::Batch &batch) {
            batch.commands = {P::gamma(lut), P::neutral()};
            if (kind == 2) {
                auto query = std::make_shared<WorldQuery>(); query->result = std::make_shared<WorldQueryResult>();
                SimpleMesh begin, end; begin.worldQuery = end.worldQuery = query; begin.worldQueryBegin = true;
                auto first = U::probe({1, 0, 0, 1}, .5f, 7), last = U::probe({0, 0, 1, 1}, .5f, 7);
                U::scissor(first, 0, 0, 3, 16); U::scissor(last, 0, 0, 9, 16);
                batch.commands.insert(batch.commands.end(), {begin, U::command(first), present(texture), U::command(last), end});
                batch.queries.push_back({query->result, (3 + 9) * 16});
            } else batch.commands.push_back(present(texture));
        };
        U::Batch ac, bc; commands(ac); commands(bc);
        pair.off->render(ac.commands, true); pair.on->render(bc.commands, true);
        const auto a = pair.off->capture(), b = pair.on->capture();
        pair.submit(); pair.wait(); U::verify(ac); U::verify(bc); verifyPair(a, b, expected, *lut);
        capturedIdentity(*pair.off, texture, unsigned(format)); capturedIdentity(*pair.on, texture, unsigned(format));
        info(pair, 0, 1);
        const auto counters = pair.on->renderer->presentBlitInfo();
        require(kind == 0 ? counters.formatFallbacks == 1 : kind == 1 ? counters.extentFallbacks == 1
                                                                               : counters.queryFallbacks == 1,
                "Actual safe fallback must report the concrete format/extent/query gate");
    }
}
inline id<MTLTexture> resource(id<MTLDevice> device, MTLPixelFormat format, unsigned width, unsigned height,
                             MTLTextureType type = MTLTextureType2D, unsigned levels = 1) {
    auto d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:width height:height mipmapped:NO];
    d.textureType = type; d.mipmapLevelCount = levels; d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
    return [device newTextureWithDescriptor:d];
}
inline void eligibility() {
    P::settings(); Pair pair(16, 16); auto &renderer = *pair.on->renderer;
    const auto device = Access::device(renderer);
    const auto target = Access::target(renderer);
    const auto source = resource(device, MTLPixelFormatRGB10A2Unorm, 16, 16);
    require(source && target && Access::classify(renderer, source, target) == E::eligible,
            "Exact independently allocated full RGB10 source must be eligible");
    const auto before = renderer.presentBlitInfo();
    require(Access::classify(renderer, target, target) == E::alias, "Same texture must never use copy blit");
    const auto wrongFormat = resource(device, MTLPixelFormatRGBA8Unorm, 16, 16);
    const auto wrongExtent = resource(device, MTLPixelFormatRGB10A2Unorm, 15, 16);
    const auto cube = resource(device, MTLPixelFormatRGB10A2Unorm, 16, 16, MTLTextureTypeCube);
    const auto mips = resource(device, MTLPixelFormatRGB10A2Unorm, 16, 16, MTLTextureType2D, 2);
    auto view = [source newTextureViewWithPixelFormat:MTLPixelFormatRGB10A2Unorm];
    require(wrongFormat && wrongExtent && cube && mips && view, "Actual predicate-negative texture allocations");
    require(Access::classify(renderer, wrongFormat, target) == E::format &&
                Access::classify(renderer, wrongExtent, target) == E::extent,
            "Actual format/extent classification must reject before encoding");
    for (id<MTLTexture> negative : {cube, mips, view})
        require(Access::classify(renderer, negative, target) != E::eligible,
                "Cube/mip/view shapes must not reach an unsafe legacy2D feedback fixture");
    for (float gain : {.5f, std::nextafter(1.0f, 2.0f), std::numeric_limits<float>::quiet_NaN()})
        require(Access::classify(renderer, source, target, gain) == E::gain,
                "Only exact gain1 permits a byte copy");
    P::Fixture compatibility(16, 16, false);
    require(Access::classify(*compatibility.renderer, source, Access::target(*compatibility.renderer)) == E::precision,
            "Compatibility8 path must retain its established transport");
    const auto after = renderer.presentBlitInfo();
    require(before.attempted == after.attempted && before.eligible == after.eligible &&
                before.applied == after.applied && before.fallbacks == after.fallbacks && before.failed == after.failed,
            "Pure production-predicate probes must not encode GPU work or alter dispatch counters");
}
struct Release {
    id<MTLSharedEvent> a, b;
    ~Release() { signal(); }
    void signal() { if (a) a.signaledValue = 1; if (b) b.signaledValue = 1; }
};
inline void heldFrames() {
    P::settings(); Pair pair(16, 16);
    using Hold = MetalVertexConstantArenaTestAccess;
    Release release{Hold::makeEvent(*pair.off->renderer), Hold::makeEvent(*pair.on->renderer)};
    require(release.a && release.b, "Present-copy shared-event lifetime fixture");
    Hold::holdCommand(*pair.off->renderer, release.a, 1); Hold::holdCommand(*pair.on->renderer, release.b, 1);
    const auto texture = descriptor(16, 16);
    std::vector<P::Access::Capture> ac, bc;
    std::vector<std::vector<uint32_t>> expected;
    std::vector<std::shared_ptr<DisplayGamma>> luts;
    std::vector<U::Batch> queriesA, queriesB;
    std::vector<uint64_t> sourceIds;
    for (unsigned frame = 0; frame != 3; ++frame) {
        auto input = pattern(16, 16, frame + 1); expected.push_back(input); luts.push_back(P::ramp(frame));
        {
            // Replacing the SAME cache key every command must not retire the
            // old texture while an earlier command still references it.
            auto source = Access::seedResolved(*pair.on->renderer, texture, input);
            sourceIds.push_back(source.gpuResourceID._impl);
        } // No test-held texture owner is allowed to mask command lifetime bugs.
        Access::seedResolved(*pair.off->renderer, texture, input);
        std::fill(input.begin(), input.end(), 0xdeadbeefu);
        const auto commands = [&](U::Batch &batch) {
            batch.commands = {P::gamma(luts.back()), P::neutral()};
            auto probe = U::probe({.2f, .4f, .6f, 1}, .5f, 7);
            U::scissor(probe, 0, 0, frame + 1, 16);
            U::query(batch, {probe}, (frame + 1) * 16);
            batch.commands.push_back(present(texture)); // Query closed: real copy remains eligible.
        };
        queriesA.emplace_back(); queriesB.emplace_back();
        commands(queriesA.back()); commands(queriesB.back());
        pair.off->render(queriesA.back().commands, true); pair.on->render(queriesB.back().commands, true);
        ac.push_back(pair.off->capture()); bc.push_back(pair.on->capture()); pair.submit();
        queriesA.back().commands.clear(); queriesB.back().commands.clear();
    }
    require(sourceIds[0] && sourceIds[0] != sourceIds[1] && sourceIds[0] != sourceIds[2] && sourceIds[1] != sourceIds[2],
            "Held cache-replacement fixture must use three distinct live source resources");
    std::vector<MetalFrameTimings> noneA, noneB;
    pair.off->renderer->takeCompletedTimings(noneA); pair.on->renderer->takeCompletedTimings(noneB);
    require(noneA.empty() && noneB.empty(), "Three real present-copy commands must remain held before release");
    release.signal(); // Before resize's real drain, and before either renderer destructor on failure.
    require(pair.off->renderer->resizeRenderTarget(32, 32, 2) && pair.on->renderer->resizeRenderTarget(32, 32, 2),
            "Resize must safely drain held commands and replace their old targets/cache");
    pair.off->checkFormats(); pair.on->checkFormats(); pair.wait();
    for (unsigned frame = 0; frame != 3; ++frame) {
        require(ac[frame].frameId == frame + 1 && bc[frame].frameId == frame + 1,
                "Pre-resize raw captures keep their actual submitted command IDs");
        verifyPair(ac[frame], bc[frame], expected[frame], *luts[frame]);
        U::verify(queriesA[frame]); U::verify(queriesB[frame]);
    }
    info(pair, 3);
    const auto postResize = pattern(32, 32, 4); const auto lut = P::ramp(1);
    Access::seedResolved(*pair.off->renderer, texture, postResize);
    Access::seedResolved(*pair.on->renderer, texture, postResize);
    pair.off->render({P::gamma(lut), present(texture)}); pair.on->render({P::gamma(lut), present(texture)});
    const auto a = pair.off->capture(), b = pair.on->capture(); pair.submit(); pair.wait();
    verifyPair(a, b, postResize, *lut); info(pair, 4);
}
inline void run() {
    P::Restore common; Policy restore;
    rawCopies(); realResolve(); ordering(); safeFallbacks(); eligibility(); heldFrames();
    std::fprintf(stderr, "[MetalPresentBlit] PASS equivalent raw90/all1024/alpha/sharp3440/borders/Resolve54/LUT/proofs/parts/order/fallback/query/held3/resize\n");
}
} // namespace DarkRecomp::MetalPresentBlitRegression
inline void runMetalPresentBlitTests() { DarkRecomp::MetalPresentBlitRegression::run(); }
