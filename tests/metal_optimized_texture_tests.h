#pragma once
#include "renderer/engine/world_mesh.h"
#include "renderer/metal/engine_preview_metal.h"
#import <AppKit/AppKit.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
#include <cstdio>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace DarkRecomp::MetalOptimizedTextureRegression {
using namespace Native;
constexpr unsigned extent = 16;
inline void require(bool value, const char *message) {
    if (!value)
        throw std::runtime_error(message);
}
inline void put(uint8_t *p, uint32_t value) {
    for (unsigned i = 0; i != 4; ++i)
        p[i] = uint8_t(value >> (24 - i * 8));
}
inline std::shared_ptr<StoredGeometry> geometry(int cubeFace = -1) {
    auto g = std::make_shared<StoredGeometry>();
    g->vertexCount = 4;
    g->stride = 144;
    g->vertices.resize(g->stride * 4);
    g->indices = {0, 1, 2, 2, 1, 3};
    for (unsigned attribute = 0; attribute != 9; ++attribute)
        g->formats[attribute] = 4;
    constexpr float positions[4][4]{{-1, -1, .5f, 1}, {-1, 1, .5f, 1},
                                    {1, -1, .5f, 1}, {1, 1, .5f, 1}};
    constexpr float uv[4][2]{{0, 1}, {0, 0}, {1, 1}, {1, 0}};
    for (unsigned vertex = 0; vertex != 4; ++vertex) {
        EngineVector direction{0, 0, 1, 0};
        const float u = 2 * uv[vertex][0] - 1, v = 2 * uv[vertex][1] - 1;
        switch (cubeFace) {
        case 0: direction = {1, -v, -u, 0}; break;
        case 1: direction = {-1, -v, u, 0}; break;
        case 2: direction = {u, 1, v, 0}; break;
        case 3: direction = {u, -1, -v, 0}; break;
        case 4: direction = {u, -v, 1, 0}; break;
        case 5: direction = {-u, -v, -1, 0}; break;
        }
        const EngineVector coordinates[8]{{uv[vertex][0], uv[vertex][1], 0, 1},
                                          {0, 0, 0, 1}, {0, 0, 1, 0}, {1, 0, 0, 1},
                                          {1, 0, 0, 1}, {1, 0, 0, 0}, {0, 1, 0, 0}, direction};
        for (unsigned lane = 0; lane != 4; ++lane)
            put(g->vertices.data() + vertex * g->stride + lane * 4,
                std::bit_cast<uint32_t>(positions[vertex][lane]));
        for (unsigned stage = 0; stage != 8; ++stage)
            for (unsigned lane = 0; lane != 4; ++lane)
                put(g->vertices.data() + vertex * g->stride + (stage + 1) * 16 + lane * 4,
                    std::bit_cast<uint32_t>(coordinates[stage][lane]));
    }
    return g;
}
inline std::shared_ptr<ColorImage> image(unsigned faces, unsigned first, bool authored, unsigned salt = 0) {
    auto result = std::make_shared<ColorImage>();
    result->width = result->height = 8;
    result->faces = faces;
    result->authoredMips = authored;
    result->firstMip = first;
    if (authored)
        result->mips.resize(3);
    constexpr uint8_t alpha[]{0, 1, 127, 128, 129, 254, 255};
    for (unsigned mip = first; mip < (authored ? 4u : 1u); ++mip) {
        const unsigned size = 8u >> mip;
        auto &bytes = mip ? result->mips[mip - 1] : result->pixels;
        bytes.resize(size * size * faces * 4);
        for (unsigned face = 0; face != faces; ++face)
            for (unsigned y = 0; y != size; ++y)
                for (unsigned x = 0; x != size; ++x) {
                    auto *p = bytes.data() + ((face * size + y) * size + x) * 4;
                    p[0] = uint8_t(17 + x * 23 + face * 29 + mip * 37 + salt);
                    p[1] = uint8_t(31 + y * 19 + face * 41 + mip * 13 + salt);
                    p[2] = uint8_t(47 + (x + y) * 11 + face * 17 + mip * 31 + salt);
                    p[3] = alpha[(x + y * 3 + face + mip + salt) % 7];
                }
    }
    require(result->valid(), "Optimized RGBA fixture image is invalid");
    return result;
}
inline std::shared_ptr<ColorImage> solid(std::array<uint8_t, 4> rgba) {
    auto result = std::make_shared<ColorImage>();
    result->width = result->height = 1;
    result->authoredMips = true;
    result->pixels.assign(rgba.begin(), rgba.end());
    return result;
}
inline WorldDraw draw(const std::shared_ptr<const ColorImage> &source, unsigned mip, bool linear,
                      int cubeFace = -1) {
    auto g = geometry(cubeFace);
    WorldDraw d;
    d.geometry = {g, g, 0, 6};
    d.targets[0] = 8601;
    d.targets[4] = 8602;
    d.viewport = {0, 0, extent, extent};
    d.material = cubeFace < 0 ? WorldMaterial::fixed : WorldMaterial::ndsp;
    d.fragmentName = cubeFace < 0 ? "MRenderXenon_Attrib_TexEnvMode01" : "XRShader_FP20_NDSP";
    for (unsigned row = 0; row != 4; ++row)
        d.constants.vectors[row][row] = 1;
    d.constants.references[0][2] = 10;
    d.constants.vectors[10] = {1, 1, 1, 1};
    for (unsigned stage = 0; stage != 8; ++stage)
        d.options.coordinates[stage] = uint8_t(stage);
    put(d.attributes.data() + 92, 0x1100000);
    d.attributes[97] = 8;
    const unsigned slot = cubeFace < 0 ? 0 : 4;
    d.textures[slot] = source;
    d.textureObjects[slot] = {8610 + slot, 8611 + slot, source->width, source->height, 6, 0,
                              source->faces, 4, source->firstMip};
    auto &s = d.samplers[slot];
    s.valid = s.lodValid = s.baseOnly = true;
    s.minLinear = s.magLinear = s.mipLinear = linear;
    s.minLevel = s.maxLevel = uint8_t(mip);
    s.address.fill(2);
    if (cubeFace >= 0) {
        // Stable finite NDSP lighting, with the live cube fetch multiplying
        // nonzero diffuse RGB. Auxiliary generations are immutable and reused.
        static const auto white = solid({255, 255, 255, 255});
        static const auto black = solid({0, 0, 0, 255});
        static const auto normal = solid({128, 128, 128, 128});
        const std::array<std::shared_ptr<const ColorImage>, 3> maps{white, black, normal};
        for (unsigned auxiliary = 0; auxiliary != 3; ++auxiliary) {
            d.textures[auxiliary] = maps[auxiliary];
            d.textureObjects[auxiliary] = {8630 + auxiliary, 8640 + auxiliary, 1, 1, 6, 0};
            d.samplers[auxiliary].valid = d.samplers[auxiliary].baseOnly = true;
            d.samplers[auxiliary].address.fill(2);
        }
        d.fragmentConstants[0] = {0, 0, 0, 1};
        d.fragmentConstants[1] = {0, 0, 0, 0};
        d.fragmentConstants[2] = {1, 1, 1, 1};
        d.fragmentConstants[3] = {0, 0, 0, 1};
    }
    return d;
}
inline SimpleMesh command(const WorldDraw &draw) {
    SimpleMesh m;
    m.world = std::make_shared<WorldDraw>(draw);
    return m;
}
struct Observation {
    std::array<uint32_t, extent * extent> pixels{};
    uint64_t samples = 0;
    bool operator==(const Observation &) const = default;
};
inline Observation frame(EnginePreviewMetal &renderer, const std::vector<WorldDraw> &draws) {
    auto c = std::make_shared<WorldClear>();
    c->targets[0] = 8601;
    c->targets[4] = 8602;
    c->viewport = {0, 0, extent, extent};
    c->flags = 49;
    c->color = {0, 0, 0, 1};
    auto q = std::make_shared<WorldQuery>();
    q->result = std::make_shared<WorldQueryResult>();
    SimpleMesh clear, begin, end;
    clear.worldClear = c;
    begin.worldQuery = end.worldQuery = q;
    begin.worldQueryBegin = true;
    std::vector<SimpleMesh> commands{clear, begin};
    for (const auto &draw : draws)
        commands.push_back(command(draw));
    commands.push_back(end);
    auto r = std::make_shared<WorldResolve>();
    r->targets[0] = 8601;
    r->viewport = r->rectangle = {0, 0, extent, extent};
    r->destination = {8650, 8651, extent, extent, 6, 0};
    SimpleMesh resolve, display;
    resolve.worldResolve = r;
    display.worldPresent = std::make_shared<WorldTexture>(r->destination);
    commands.push_back(resolve);
    commands.push_back(display);
    renderer.render(commands);
    Observation result;
    for (unsigned y = 0; y != extent; ++y)
        for (unsigned x = 0; x != extent; ++x)
            result.pixels[y * extent + x] = renderer.readPixel(x, y);
    result.samples = q->result->samples.load();
    return result;
}
inline void metadata(EnginePreviewMetal &renderer, const std::shared_ptr<const ColorImage> &source,
                     bool optimized) {
    const auto info = renderer.imageInfo(source);
    const unsigned levels = source->authoredMips ? unsigned(source->mips.size() + 1) : 4;
    require(info.cached && info.nativeBCFormat == 0 && info.width == source->width &&
                info.height == source->height && info.faces == source->faces && info.mipCount == levels &&
                info.allocatedBytes && info.gpuOptimizationRequested == optimized,
            "Optimized RGBA cache diagnostics do not match the actual resource/request");
}
inline void run() {
    struct Restore {
        bool existed = std::getenv("DARK_METAL_OPTIMIZE_TEXTURES") != nullptr;
        std::string old = existed ? std::getenv("DARK_METAL_OPTIMIZE_TEXTURES") : "";
        ~Restore() {
            if (existed)
                setenv("DARK_METAL_OPTIMIZE_TEXTURES", old.c_str(), 1);
            else
                unsetenv("DARK_METAL_OPTIMIZE_TEXTURES");
        }
    } restore;
    NSView *a = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, extent, extent)];
    NSView *b = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, extent, extent)];
    setenv("DARK_METAL_OPTIMIZE_TEXTURES", "0", 1);
    EnginePreviewMetal legacy((__bridge void *)a, extent, extent);
    setenv("DARK_METAL_OPTIMIZE_TEXTURES", "1", 1);
    EnginePreviewMetal optimized((__bridge void *)b, extent, extent);
    uint64_t comparisons = 0;
    auto compare = [&](const std::vector<WorldDraw> &commands, bool fullCoverage = true) {
        const auto first = frame(legacy, commands), second = frame(optimized, commands);
        require(first == second, "Lossless texture optimization changed exact RGBA pixels or visibility");
        if (fullCoverage)
            require(first.samples == uint64_t(extent) * extent * commands.size(),
                    "Optimization blit lost query samples or included helper draws");
        comparisons += first.pixels.size();
        if (fullCoverage)
            require(std::any_of(first.pixels.begin(), first.pixels.end(),
                                [](uint32_t p) { return (p & 0xffffff) != 0; }),
                    "Optimized texture fixture rendered only black");
        return first;
    };
    // Fresh images introduced while a query/encoder is active force the new
    // optimization blit boundary. Depth Equal and stencil Equal must survive.
    auto freshA = image(1, 0, true), freshB = image(1, 0, true, 71);
    auto first = draw(freshA, 0, false), second = draw(freshB, 0, false);
    put(first.attributes.data() + 92, 0x1104004);
    first.attributes[120] = 0x80;
    first.attributes[121] = 2;
    first.attributes[124] = 3;
    first.attributes[125] = first.attributes[126] = 255;
    put(second.attributes.data() + 92, 0x1104002);
    second.attributes[96] = 3;
    second.attributes[120] = 0x30;
    second.attributes[124] = 3;
    second.attributes[125] = second.attributes[126] = 255;
    auto restored = second;
    restored.textures[0] = freshA;
    compare({first, second, restored});
    require(optimized.textureOptimizationCount() == 2 && legacy.textureOptimizationCount() == 0,
            "Fresh immutable RGBA images were not optimized exactly once");
    const auto requested = optimized.textureOptimizationCount();
    compare({first, second, restored});
    require(optimized.textureOptimizationCount() == requested,
            "Cache-hit draws requested texture optimization again");

    for (bool authored : {true, false})
        for (unsigned leading : {0u, 2u}) {
            if (!authored && leading)
                continue;
            auto source = image(1, leading, authored);
            for (unsigned mip = leading; mip != 4; ++mip)
                for (bool linear : {false, true}) {
                    const auto output = compare({draw(source, mip, linear)});
                    metadata(legacy, source, false);
                    metadata(optimized, source, true);
                    if (authored && !linear) {
                        const auto &bytes = mip ? source->mips[mip - 1] : source->pixels;
                        const unsigned width = source->width >> mip;
                        for (unsigned y = 0; y != extent; ++y)
                            for (unsigned x = 0; x != extent; ++x) {
                                const auto *p = bytes.data() + ((y * width / extent) * width +
                                                               x * width / extent) * 4;
                                const uint32_t expected = uint32_t(p[0]) | uint32_t(p[1]) << 8 |
                                                          uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
                                require(output.pixels[y * extent + x] == expected,
                                        "RGBA point sample differs from independent authored byte oracle");
                            }
                    }
                }
            const auto count = optimized.textureOptimizationCount();
            auto alpha = draw(source, leading, false);
            alpha.attributes[99] = 128;
            for (unsigned function : {2u, 3u, 5u}) {
                alpha.attributes[97] = uint8_t(function);
                compare({alpha}, false);
            }
            require(optimized.textureOptimizationCount() == count,
                    "Mip/alpha cache hits repeated optimization");
        }
    for (unsigned leading : {0u, 2u}) {
        auto cube = image(6, leading, true);
        for (unsigned mip = leading; mip != 4; ++mip)
            for (int face = 0; face != 6; ++face)
                for (bool linear : {false, true})
                    compare({draw(cube, mip, linear, face)});
        metadata(legacy, cube, false);
        metadata(optimized, cube, true);
        const auto count = optimized.textureOptimizationCount();
        compare({draw(cube, leading, false, 0)});
        require(optimized.textureOptimizationCount() == count,
                "Cube cache hit repeated optimization");
    }
    std::fprintf(stderr, "[MetalOptimizedRGBA] PASS exactPixels=%llu optimizedImmutableImages=%llu\n",
                 comparisons, optimized.textureOptimizationCount());
}
} // namespace DarkRecomp::MetalOptimizedTextureRegression

inline void runMetalOptimizedTextureTests() {
    DarkRecomp::MetalOptimizedTextureRegression::run();
}
