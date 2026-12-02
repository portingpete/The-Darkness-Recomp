#pragma once
#include "metal_unused_depth_tests.h"
#include <optional>

namespace DarkRecomp::MetalRetainedDepthColorRegression {
using namespace Native;
namespace U = MetalUnusedDepthRegression;
constexpr unsigned extent = U::extent;
enum class Kind { untouched, sequence, alias, wrongKey, missing, extentMismatch, atc, queried, helper };
inline WorldSurfaceBinding binding(unsigned tile = 0x31) {
    return {0x80, tile, true};
}
inline WorldDraw depthDraw(float depth = .5f, uint8_t stencil = 3) {
    auto d = U::draw({1, 0, 0, 1}, depth);
    d.material = WorldMaterial::depth;
    // U::draw supplies a fixed-color fragment name. A noFS depth caster must
    // clear it; real textured depth casters deliberately retain their shader.
    d.fragmentName.clear();
    d.surfaceBindings[0] = binding();
    // Deliberately stale RGB/alpha writes and blending. A retained attachment
    // must use writeNone/blendOff without decoding irrelevant blend selectors.
    U::put(d.attributes.data() + 92, 0x110400c);
    d.attributes[120] = 0x80;
    d.attributes[121] = 2;
    d.attributes[124] = stencil;
    d.attributes[125] = d.attributes[126] = 255;
    d.attributes[144] = d.attributes[145] = 255;
    return d;
}
inline SimpleMesh resolve(unsigned object) {
    auto r = std::make_shared<WorldResolve>();
    r->targets[0] = U::colorTarget;
    r->surfaceBindings[0] = binding();
    r->viewport = r->rectangle = {0, 0, extent, extent};
    r->destination = {object, object + 1, extent, extent, 6, 0};
    SimpleMesh m;
    m.worldResolve = r;
    return m;
}
inline void finish(U::Batch &b) {
    auto r = resolve(8910);
    SimpleMesh p;
    p.worldPresent = std::make_shared<WorldTexture>(r.worldResolve->destination);
    b.commands.push_back(r);
    b.commands.push_back(p);
}
inline WorldDraw probe(float depth = .5f, uint8_t stencil = 3) {
    auto d = U::probe({0, 0, 1, 1}, depth, stencil);
    d.surfaceBindings[0] = binding();
    return d;
}
inline U::Batch frame(Kind kind) {
    U::Batch b;
    auto clear = std::make_shared<WorldClear>(*U::clear(extent, 0, 0).worldClear);
    clear->surfaceBindings[0] = binding();
    clear->color = {0, 1, 0, 1};
    SimpleMesh c;
    c.worldClear = clear;
    b.commands.push_back(c);
    auto depth = depthDraw();
    if (kind == Kind::alias) {
        // Different temporary objects with identical completed physical storage.
        depth.targets[0] = 8991;
    } else if (kind == Kind::wrongKey) {
        // Same temporary object, different EDRAM tile: never the captured image.
        depth.surfaceBindings[0] = binding(0x32);
    } else if (kind == Kind::missing) {
        depth.targets[0] = 0;
    } else if (kind == Kind::extentMismatch) {
        auto larger = std::make_shared<WorldClear>(*U::clear(32, 0, 0).worldClear);
        larger->targets[0] = 0;
        larger->flags = 48;
        SimpleMesh d;
        d.worldClear = larger;
        b.commands.push_back(d);
    } else if (kind == Kind::atc) {
        U::put(depth.attributes.data() + 92, 0x110400d);
    }
    if (kind == Kind::queried)
        U::query(b, {depth}, extent * extent);
    else
        b.commands.push_back(U::command(depth));
    if (kind == Kind::sequence || kind == Kind::helper) {
        if (kind == Kind::helper)
            b.commands.push_back(resolve(8920));
        b.commands.push_back(U::command(depthDraw(.75f, 5)));
        b.commands.push_back(U::command(probe(.75f, 5)));
    }
    finish(b);
    return b;
}
inline U::Batch history() {
    U::Batch b;
    U::query(b, {probe()}, extent * extent);
    finish(b);
    return b;
}
inline std::vector<uint32_t> pixels(EnginePreviewMetal &renderer,
                                    std::optional<uint32_t> expected = {}) {
    std::vector<uint32_t> result;
    for (unsigned y = 0; y != renderer.renderHeight(); ++y)
        for (unsigned x = 0; x != renderer.renderWidth(); ++x) {
            const auto p = renderer.readPixel(x, y);
            if (expected)
                U::require(p == *expected, "Retained noFS color/depth/stencil differs from pixel oracle");
            result.push_back(p);
        }
    return result;
}
inline void run() {
    struct Restore {
        bool existed = std::getenv("DARK_METAL_RETAIN_DEPTH_COLOR") != nullptr;
        std::string old = existed ? std::getenv("DARK_METAL_RETAIN_DEPTH_COLOR") : "";
        ~Restore() {
            if (existed)
                setenv("DARK_METAL_RETAIN_DEPTH_COLOR", old.c_str(), 1);
            else
                unsetenv("DARK_METAL_RETAIN_DEPTH_COLOR");
        }
    } restore;
    for (unsigned scale : {1u, 2u}) {
            const unsigned physical = extent * scale;
            NSView *a = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, physical, physical)];
            NSView *b = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, physical, physical)];
            setenv("DARK_METAL_RETAIN_DEPTH_COLOR", "0", 1);
            EnginePreviewMetal legacy((__bridge void *)a, physical, physical, scale);
            setenv("DARK_METAL_RETAIN_DEPTH_COLOR", "1", 1);
            EnginePreviewMetal retained((__bridge void *)b, physical, physical, scale);
            U::require(!legacy.attachmentInfo().retainDepthColorRequested &&
                           retained.attachmentInfo().retainDepthColorRequested,
                       "Retained-color constructor policy was not captured");
        // Extent growth is last so every prior matching case uses the same
        // small surfaces; reuse renderers instead of recompiling per case.
        for (Kind kind : {Kind::untouched, Kind::sequence, Kind::alias, Kind::wrongKey, Kind::missing,
                          Kind::atc, Kind::queried, Kind::helper, Kind::extentMismatch}) {
            auto first = frame(kind), second = frame(kind);
            const auto beforeStats = retained.attachmentInfo();
            const auto beforeA = legacy.queryInfo().renderEncoders;
            const auto beforeB = retained.queryInfo().renderEncoders;
            legacy.render(first.commands);
            retained.render(second.commands);
            const bool sequence = kind == Kind::sequence || kind == Kind::helper;
            const uint32_t expected = sequence ? 0xffff0000u : 0xff00ff00u;
            U::require(pixels(legacy, expected) == pixels(retained, expected),
                       "Retaining physical noFS color changed exact output");
            U::verify(first);
            U::verify(second);
            const bool eligible = kind == Kind::untouched || kind == Kind::sequence ||
                                  kind == Kind::alias || kind == Kind::helper;
            const auto stats = retained.attachmentInfo();
            const auto actualDraws = stats.retainedColorDraws - beforeStats.retainedColorDraws;
            const auto actualEncoders = stats.retainedColorEncoders - beforeStats.retainedColorEncoders;
            const unsigned expectedDraws = eligible ? sequence ? 2u : 1u : 0u;
            const unsigned expectedEncoders = eligible ? kind == Kind::helper ? 2u : 1u : 0u;
            if (actualDraws != expectedDraws || actualEncoders != expectedEncoders) {
                constexpr const char* names[] = {"untouched", "sequence", "alias", "wrong-key", "missing",
                    "extent-mismatch", "atc", "queried", "helper"};
                char detail[256];
                std::snprintf(detail, sizeof(detail),
                    "Retained-color case=%s scale=%u draws=%llu expected=%u encoders=%llu expected=%u",
                    names[unsigned(kind)], scale, static_cast<unsigned long long>(actualDraws), expectedDraws,
                    static_cast<unsigned long long>(actualEncoders), expectedEncoders);
                U::require(false, detail);
            }
            U::require(legacy.attachmentInfo().retainedColorDraws == 0,
                       "Legacy noFS path unexpectedly retained a color attachment");
            if (sequence)
                U::require(retained.queryInfo().renderEncoders - beforeB + 1 ==
                               legacy.queryInfo().renderEncoders - beforeA,
                           "Compatible noFS depth-to-color sequence did not remove exactly one encoder");
            if (!sequence) {
                first = history();
                second = history();
                legacy.render(first.commands);
                retained.render(second.commands);
                if (kind == Kind::atc) {
                    // Existing nilFS+A2C coverage is not assumed by this test;
                    // the candidate must retain exactly the baseline behavior.
                    U::require(pixels(legacy) == pixels(retained) &&
                                   first.queries[0].result->samples.load() ==
                                       second.queries[0].result->samples.load(),
                               "A2C negative control changed baseline depth/stencil coverage");
                } else {
                    U::require(pixels(legacy, 0xffff0000u) == pixels(retained, 0xffff0000u),
                               "NoFS depth/stencil history was not retained");
                    U::verify(first);
                    U::verify(second);
                }
            }
        }
    }
    std::fprintf(stderr, "[MetalRetainedDepthColor] PASS exact untouched color/history, compatible batching, "
                         "physical aliases, key/extent/missing/A2C/query guards and helper barriers atscale1/2\n");
}
} // namespace DarkRecomp::MetalRetainedDepthColorRegression

inline void runMetalRetainedDepthColorTests() {
    DarkRecomp::MetalRetainedDepthColorRegression::run();
}
