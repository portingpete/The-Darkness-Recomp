#pragma once
#include "renderer/engine/world_mesh.h"
#include "renderer/metal/engine_preview_metal.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <stdexcept>

namespace DarkRecomp::MetalColorLutRegression {
using namespace Native;
inline void require(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}
inline void put(uint8_t *p, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i)
        p[i] = uint8_t(value >> (24 - i * 8));
}
inline std::shared_ptr<StoredGeometry> quad() {
    auto g = std::make_shared<StoredGeometry>();
    g->vertexCount = 4;
    g->stride = 20;
    g->formats[0] = 3;
    g->formats[1] = 2;
    g->vertices.resize(80);
    g->indices = {0, 1, 2, 0, 2, 3};
    const float positions[4][3]{{-1, -1, .5f}, {-1, 1, .5f}, {1, 1, .5f}, {1, -1, .5f}};
    const float uv[4][2]{{0, 1}, {0, 0}, {1, 0}, {1, 1}};
    for (unsigned v = 0; v < 4; ++v) {
        for (unsigned c = 0; c < 3; ++c)
            put(g->vertices.data() + v * 20 + c * 4, std::bit_cast<uint32_t>(positions[v][c]));
        for (unsigned c = 0; c < 2; ++c)
            put(g->vertices.data() + v * 20 + 12 + c * 4, std::bit_cast<uint32_t>(uv[v][c]));
    }
    return g;
}
inline WorldDraw draw(const std::shared_ptr<StoredGeometry> &geometry, uint32_t target, unsigned width,
                      unsigned height) {
    WorldDraw d;
    d.geometry = {geometry, geometry, 0, 6};
    d.targets[0] = target;
    d.viewport = {0, 0, width, height};
    d.material = WorldMaterial::post;
    d.options.modes.fill(4);
    d.options.modes[0] = 0;
    for (unsigned c = 0; c < 4; ++c)
        d.constants.vectors[c][c] = 1;
    d.constants.references[0][2] = 10;
    d.constants.vectors[10] = {1, 1, 1, 1};
    put(d.attributes.data() + 92, 0x01100000);
    d.attributes[97] = 8;
    return d;
}
inline WorldSampler sampler(bool linear, uint8_t address) {
    WorldSampler s;
    s.valid = true;
    s.baseOnly = true;
    s.minLinear = s.magLinear = s.mipLinear = linear;
    s.address.fill(address);
    return s;
}
inline WorldTexture renderAndPresent(EnginePreviewMetal &renderer, const WorldDraw &draw, uint32_t object) {
    auto clear = std::make_shared<WorldClear>();
    clear->targets = draw.targets;
    clear->viewport = draw.viewport;
    clear->flags = 1;
    clear->color = {0, 0, 0, 1};
    auto resolve = std::make_shared<WorldResolve>();
    resolve->targets = draw.targets;
    resolve->viewport = draw.viewport;
    resolve->rectangle = {0, 0, draw.viewport[2], draw.viewport[3]};
    resolve->destination = {object, object * 4096, draw.viewport[2], draw.viewport[3], 6, 0};
    SimpleMesh c, d, r, p;
    c.worldClear = clear;
    d.world = std::make_shared<WorldDraw>(draw);
    r.worldResolve = resolve;
    p.worldPresent = std::make_shared<WorldTexture>(resolve->destination);
    renderer.render({c, d, r, p});
    return resolve->destination;
}
// Independent trilinear interpolation of the authored18^3 RGB table. This
// models the original Final5 flags4 square/reciprocal-square-root transfer;
// its minimum at black still rounds to the black table corner in this fixture.
inline std::array<uint8_t, 3> oracle(const ColorImage &cube, const std::array<uint8_t, 3> &input) {
    std::array<unsigned, 3> low{}, high{};
    std::array<double, 3> fraction{};
    for (unsigned c = 0; c < 3; ++c) {
        const double p = double(input[c]) / 255 * 17;
        low[c] = unsigned(std::floor(p));
        high[c] = (std::min)(low[c] + 1, 17u);
        fraction[c] = p - low[c];
    }
    std::array<uint8_t, 3> result{};
    for (unsigned c = 0; c < 3; ++c) {
        double sum = 0;
        for (unsigned b = 0; b < 2; ++b)
            for (unsigned g = 0; g < 2; ++g)
                for (unsigned r = 0; r < 2; ++r) {
                    const unsigned red = r ? high[0] : low[0], green = g ? high[1] : low[1],
                                   blue = b ? high[2] : low[2];
                    const double weight = (r ? fraction[0] : 1 - fraction[0]) *
                                          (g ? fraction[1] : 1 - fraction[1]) *
                                          (b ? fraction[2] : 1 - fraction[2]);
                    sum += cube.pixels[(size_t(green) * 324 + blue * 18 + red) * 4 + c] * weight;
                }
        result[c] = uint8_t(std::lround(sum));
    }
    return result;
}
inline void run(EnginePreviewMetal &renderer) {
    const unsigned savedWidth = renderer.renderWidth(), savedHeight = renderer.renderHeight(),
                   savedScale = renderer.renderScale();
    require(renderer.resizeRenderTarget(648, 36, 2), "LUT regression could not select native scale2 target");
    const auto geometry = quad();
    auto cube = std::make_shared<ColorImage>();
    cube->width = 324;
    cube->height = 18;
    cube->authoredMips = true;
    cube->pixels.resize(324 * 18 * 4);
    for (unsigned b = 0; b < 18; ++b)
        for (unsigned g = 0; g < 18; ++g)
            for (unsigned r = 0; r < 18; ++r) {
                const double red = r / 17.0, green = g / 17.0, blue = b / 17.0;
                const std::array<double, 3> rgb{.8 * std::pow(red, .55) + .2 * green * blue,
                                                .75 * std::pow(green, 1.4) + .25 * red * blue,
                                                .8 * std::pow(blue, .8) + .2 * red * green};
                auto *p = cube->pixels.data() + (size_t(g) * 324 + b * 18 + r) * 4;
                for (unsigned c = 0; c < 3; ++c)
                    p[c] = uint8_t(std::lround(rgb[c] * 255));
                p[3] = 255;
            }
    auto copy = draw(geometry, 7301, 324, 18);
    copy.fragmentName = "XREngine_CCFuser";
    copy.fragmentConstants[0] = {1, 1, 1, 1};
    copy.textures[1] = cube;
    copy.samplers[1] = sampler(true, 0); // Original spatial source is captured linear+wrap.
    const auto lookup = renderAndPresent(renderer, copy, 7302);
    constexpr std::array<std::array<unsigned, 2>, 12> cells{{{0, 0},
                                                             {1, 0},
                                                             {17, 0},
                                                             {18, 0},
                                                             {19, 0},
                                                             {323, 0},
                                                             {0, 1},
                                                             {1, 1},
                                                             {17, 17},
                                                             {18, 17},
                                                             {323, 17},
                                                             {101, 7}}};
    for (const auto &cell : cells) {
        const auto *p = cube->pixels.data() + (size_t(cell[1]) * 324 + cell[0]) * 4;
        const uint32_t expected =
            uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | 0xff000000u;
        for (unsigned y = 0; y < 2; ++y)
            for (unsigned x = 0; x < 2; ++x)
                require(renderer.readPixel(cell[0] * 2 + x, cell[1] * 2 + y) == expected,
                        "CCFuser spatial copy must preserve exact2x2 texel blocks including wrapped edges");
    }
    constexpr std::array<std::array<uint8_t, 3>, 24> swatches{
        {{0, 0, 0},    {1, 1, 1},       {2, 2, 2},       {3, 3, 3},       {5, 5, 5},       {8, 8, 8},
         {12, 12, 12}, {16, 16, 16},    {24, 24, 24},    {32, 32, 32},    {48, 48, 48},    {64, 64, 64},
         {96, 96, 96}, {128, 128, 128}, {192, 192, 192}, {224, 224, 224}, {255, 255, 255}, {3, 5, 12},
         {12, 3, 5},   {5, 12, 3},      {23, 47, 79},    {101, 137, 173}, {231, 17, 89},   {17, 231, 89}}};
    auto scene = std::make_shared<ColorImage>();
    scene->width = 96;
    scene->height = 8;
    scene->authoredMips = true;
    scene->pixels.resize(96 * 8 * 4);
    for (unsigned y = 0; y < 8; ++y)
        for (unsigned x = 0; x < 96; ++x) {
            auto *p = scene->pixels.data() + (size_t(y) * 96 + x) * 4;
            std::copy(swatches[x / 4].begin(), swatches[x / 4].end(), p);
            p[3] = 255;
        }
    auto final = draw(geometry, 7303, 96, 8);
    final.fragmentName = "XREngine_Final5";
    final.fragmentFlags = 4;
    final.textures[0] = scene;
    final.samplers[0] = sampler(false, 2);
    final.samplers[2] = sampler(true, 2);
    final.fragmentConstants[0] = {1, 1, 1, 1};
    final.fragmentConstants[1] = {0, 0, 1, 1};
    unsigned comparisons = 0;
    // Reuse the same shader/geometry while the selected lookup changes from
    // a scaled resolve to native CPU texels and back. A stale b3 lookup mask
    // corrupts fractional RGB addresses in one of these three cases.
    for (unsigned pass = 0; pass < 3; ++pass) {
        final.textureObjects[2] = pass == 1 ? WorldTexture{} : lookup;
        final.textures[2] = pass == 1 ? cube : nullptr;
        renderAndPresent(renderer, final, 7304);
        for (unsigned n = 0; n < swatches.size(); ++n) {
            const auto expected = oracle(*cube, swatches[n]);
            for (unsigned y = 0; y < 2; ++y)
                for (unsigned x = 0; x < 2; ++x) {
                    const auto actual = renderer.readPixel((n * 4 + 1) * 2 + x, 6 + y);
                    require((actual >> 24) == 255, "Final5 color lookup changed opaque scene alpha");
                    for (unsigned c = 0; c < 3; ++c) {
                        const int value = int((actual >> (c * 8)) & 255);
                        ++comparisons;
                        if (std::abs(value - int(expected[c])) > 1) {
                            std::fprintf(stderr, "MetalLUT pass=%u swatch=%u lane=%u actual=%d expected=%u\n",
                                         pass, n, c, value, unsigned(expected[c]));
                            throw std::runtime_error(
                                "Resolved/native Final5 LUT differs from trilinear RGB oracle");
                        }
                    }
                }
        }
    }
    require(renderer.resizeRenderTarget(savedWidth, savedHeight, savedScale),
            "LUT regression could not restore render target");
    std::printf(
        "MetalLUT: scale2 CCFuser source blocks and%u resolved/native/fractional-RGB comparisons passed.\n",
        comparisons);
}
} // namespace DarkRecomp::MetalColorLutRegression

inline void runMetalColorLutTests(DarkRecomp::EnginePreviewMetal &renderer) {
    DarkRecomp::MetalColorLutRegression::run(renderer);
}
