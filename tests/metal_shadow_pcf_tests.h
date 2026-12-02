#pragma once

#include "renderer/engine/world_mesh.h"
#include "renderer/metal/engine_preview_metal.h"
#include <AppKit/AppKit.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace DarkRecomp::MetalShadowPcfRegression {
using namespace Native;
constexpr uint32_t logicalExtent = 16, depthSurface = 8501, colorSurface = 8502;
inline void put(uint8_t *p, uint32_t value) {
    for (unsigned i = 0; i != 4; ++i)
        p[i] = uint8_t(value >> (24 - i * 8));
}
inline std::shared_ptr<StoredGeometry> quad(float left = -1, float right = 1, float z = .5f,
                                          bool texcoord = false) {
    auto g = std::make_shared<StoredGeometry>();
    g->vertexCount = 4;
    g->stride = texcoord ? 32 : 16;
    g->formats[0] = 4;
    if (texcoord)
        g->formats[1] = 4;
    g->vertices.resize(g->stride * 4);
    g->indices = {0, 1, 2, 2, 1, 3};
    const float positions[4][4]{{left, -1, z, 1}, {left, 1, z, 1},
                                {right, -1, z, 1}, {right, 1, z, 1}};
    for (unsigned v = 0; v != 4; ++v) {
        for (unsigned c = 0; c != 4; ++c)
            put(g->vertices.data() + v * g->stride + c * 4, std::bit_cast<uint32_t>(positions[v][c]));
        if (texcoord) {
            constexpr float uv[4]{.5f, .5f, 0, 1};
            for (unsigned c = 0; c != 4; ++c)
                put(g->vertices.data() + v * g->stride + 16 + c * 4, std::bit_cast<uint32_t>(uv[c]));
        }
    }
    return g;
}
inline WorldDraw draw(const std::shared_ptr<StoredGeometry> &g) {
    WorldDraw d;
    d.geometry = {g, g, 0, 6};
    d.viewport = {0, 0, logicalExtent, logicalExtent};
    d.targets[0] = colorSurface;
    for (unsigned row = 0; row != 4; ++row)
        d.constants.vectors[row][row] = 1;
    d.constants.references[0][2] = 10;
    d.constants.vectors[10] = {1, 1, 1, 1};
    put(d.attributes.data() + 92, 0x1100000);
    d.attributes[97] = 8;
    return d;
}
inline SimpleMesh command(const WorldDraw &d) {
    SimpleMesh m;
    m.world = std::make_shared<WorldDraw>(d);
    return m;
}
inline SimpleMesh clearColor() {
    auto c = std::make_shared<WorldClear>();
    c->targets[0] = colorSurface;
    c->viewport = {0, 0, logicalExtent, logicalExtent};
    c->flags = 1;
    c->color = {0, 0, 0, 1};
    SimpleMesh m;
    m.worldClear = c;
    return m;
}
inline std::shared_ptr<ColorImage> image(unsigned width, bool stripes) {
    auto result = std::make_shared<ColorImage>();
    result->width = result->height = width;
    result->pixels.resize(width * width * 4);
    for (unsigned y = 0; y != width; ++y)
        for (unsigned x = 0; x != width; ++x) {
            const unsigned p = (y * width + x) * 4;
            const uint8_t value = stripes && !(x & 1) ? 255 : 0;
            result->pixels[p] = result->pixels[p + 1] = result->pixels[p + 2] = value;
            result->pixels[p + 3] = 255;
        }
    return result;
}
inline WorldTexture buildAtlas(EnginePreviewMetal &renderer, unsigned scale,
                               int uniformDepth = -1) {
    auto c = std::make_shared<WorldClear>();
    c->targets[4] = depthSurface;
    c->viewport = {0, 0, logicalExtent, logicalExtent};
    c->flags = 48;
    c->depth = uniformDepth >= 0 ? float(uniformDepth) : 0;
    SimpleMesh clear;
    clear.worldClear = c;
    std::vector<SimpleMesh> commands{clear};
    if (uniformDepth < 0) {
        const unsigned width = logicalExtent * scale;
        // Fractional logical geometry creates real one-physical-pixel casters.
        // Resolving a prebuilt CPU checkerboard would miss the identity bug.
        for (unsigned x = 0; x != width; ++x) {
            const float left = 2.0f * float(x) / float(width) - 1;
            const float right = 2.0f * float(x + 1) / float(width) - 1;
            auto stripe = draw(quad(left, right, (x & 1) ? 0.0f : 1.0f));
            stripe.material = WorldMaterial::depth;
            stripe.targets[0] = 0;
            stripe.targets[4] = depthSurface;
            put(stripe.attributes.data() + 92, 4);
            commands.push_back(command(stripe));
        }
    }
    auto resolve = std::make_shared<WorldResolve>();
    resolve->targets[4] = depthSurface;
    resolve->viewport = resolve->rectangle = {0, 0, logicalExtent, logicalExtent};
    resolve->flags = 4;
    resolve->destination = {8510, 8511, logicalExtent, logicalExtent, 23, 0};
    SimpleMesh r;
    r.worldResolve = resolve;
    commands.push_back(r);
    renderer.render(commands);
    return resolve->destination;
}
inline WorldDraw projector(const WorldTexture &atlas) {
    auto d = draw(quad(-1, 1, .5f, true));
    d.material = WorldMaterial::post;
    d.fragmentName = "XREngine_ShadowProj";
    d.fragmentFlags = 8;
    d.options.modes.fill(4);
    d.options.modes[0] = 0;
    d.fragmentConstants[1] = {0, 0, 1, 1};
    d.fragmentConstants[2] = {0, 0, 1, 1};
    // Constant projector coordinates: UV=(.5,.5), receiver depth=.5.
    d.fragmentConstants[5] = {0, 0, 0, .5f};
    d.fragmentConstants[6] = {0, 0, 0, 1};
    d.fragmentConstants[9] = {1.0f / logicalExtent, 1.0f / logicalExtent, 0, 0};
    d.textureObjects[0] = atlas;
    d.textureObjects[1] = {8520, 8521, 8, 8, 6, 0};
    d.textures[1] = image(8, false); // finite linear-Z reconstruction
    for (unsigned slot = 0; slot != 2; ++slot) {
        auto &s = d.samplers[slot];
        s.valid = s.minLinear = s.magLinear = s.mipLinear = s.baseOnly = true;
        s.anisotropy = 8;
        s.address.fill(2); // Clamp; filtering must be normalized independently.
    }
    return d;
}
struct Observation {
    uint32_t pixel;
    uint64_t samples;
};
inline Observation frame(EnginePreviewMetal &renderer, const WorldDraw &draw) {
    auto q = std::make_shared<WorldQuery>();
    q->result = std::make_shared<WorldQueryResult>();
    SimpleMesh begin, end;
    begin.worldQuery = end.worldQuery = q;
    begin.worldQueryBegin = true;
    std::vector<SimpleMesh> commands{clearColor(), begin, command(draw), end};
    auto r = std::make_shared<WorldResolve>();
    r->targets[0] = colorSurface;
    r->viewport = r->rectangle = {0, 0, logicalExtent, logicalExtent};
    r->destination = {8530, 8531, logicalExtent, logicalExtent, 6, 0};
    SimpleMesh resolve, display;
    resolve.worldResolve = r;
    display.worldPresent = std::make_shared<WorldTexture>(r->destination);
    commands.push_back(resolve);
    commands.push_back(display);
    renderer.render(commands);
    const auto pixel = renderer.readPixel(renderer.renderWidth() / 2, renderer.renderHeight() / 2);
    return {pixel, q->result->samples.load()};
}
// Integrate the physical area of illuminated pixel cells. This is deliberately
// independent of the shader's tap loop, edge weights, and nativeScale branch.
// CPU-only images are sampled on the logical grid despite their actual size.
inline double boxCoverage(unsigned imageWidth, unsigned gridWidth, double u,
                          unsigned address = 2, bool whiteBorder = false) {
    const double width = 3.0 * gridWidth / logicalExtent;
    const double left = u * gridWidth - width / 2, right = left + width;
    double lit = 0;
    for (int cell = int(std::floor(left)); cell < int(std::ceil(right)); ++cell) {
        const double area = std::max(0.0, std::min(right, double(cell + 1)) -
                                           std::max(left, double(cell)));
        int source = int(std::floor((cell + .5) * imageWidth / gridWidth));
        bool illuminated;
        if (address == 6 && (source < 0 || source >= int(imageWidth)))
            illuminated = whiteBorder;
        else {
            if (address == 0)
                source = (source % int(imageWidth) + int(imageWidth)) % int(imageWidth);
            else
                source = std::clamp(source, 0, int(imageWidth) - 1);
            illuminated = !(source & 1);
        }
        if (illuminated)
            lit += area;
    }
    return lit / width;
}
inline void expect(Observation actual, double coverage, uint64_t samples, const std::string &label) {
    const int red = int(std::lround(coverage * 255));
    const int alpha = int(std::lround((1 - coverage) * 255));
    if (actual.samples != samples || std::abs(int(actual.pixel & 255) - red) > 1 ||
        (actual.pixel & 0x00ffff00) || std::abs(int(actual.pixel >> 24) - alpha) > 1)
        throw std::runtime_error("Shadow PCF " + label + ": RGBA=" + std::to_string(actual.pixel) +
                                 " samples=" + std::to_string(actual.samples) +
                                 ", expected coverage=" + std::to_string(coverage) +
                                 " samples=" + std::to_string(samples));
}
inline void run() {
    for (unsigned scale : {1u, 2u}) {
        const unsigned physical = logicalExtent * scale;
        NSView *view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, physical, physical)];
        EnginePreviewMetal renderer((__bridge void *)view, physical, physical, scale);
        const auto atlas = buildAtlas(renderer, scale);
        auto shadow = projector(atlas);
        // Published guest visibility is normalized by renderScale squared.
        const uint64_t samples = uint64_t(logicalExtent) * logicalExtent;
        const auto label = "scale=" + std::to_string(scale);
        for (float u : {.375f, .46875f, .5f, .53125f, .625f}) {
            shadow.fragmentConstants[3] = {0, 0, 0, u - .5f};
            expect(frame(renderer, shadow), boxCoverage(physical, physical, u), samples,
                   label + " native resolved caster cells");
        }
        // Point normalization must preserve clamp, repeat and both border colors.
        shadow.fragmentConstants[3] = {0, 0, 0, -.5f};
        for (unsigned address : {0u, 2u, 6u})
            for (bool whiteBorder : {false, true}) {
                shadow.samplers[0].address.fill(uint8_t(address));
                shadow.samplers[0].border = uint8_t(whiteBorder);
                expect(frame(renderer, shadow), boxCoverage(physical, physical, 0, address, whiteBorder),
                       samples, label + " preserved addressing/border");
            }
        shadow = projector(atlas);
        // Same object, different storage: a CPU texture with the exact physical
        // dimensions of the native atlas must NOT acquire native shadowScale.
        auto cpu = shadow;
        cpu.textureObjects[0] = {atlas.object, atlas.storage + 77, logicalExtent, logicalExtent, 6, 0};
        cpu.textures[0] = image(physical, true);
        expect(frame(renderer, cpu), boxCoverage(physical, logicalExtent, .5), samples,
               label + " unresolved physical-size CPU image");
        cpu.samplers[0].valid = false;
        expect(frame(renderer, cpu), boxCoverage(physical, logicalExtent, .5), samples,
               label + " point after invalid-sampler fallback normalization");

        for (unsigned axis = 0; axis != 2; ++axis)
            for (float bad : {0.0f, -1.0f, std::numeric_limits<float>::quiet_NaN(),
                              std::numeric_limits<float>::infinity()}) {
                auto invalid = shadow;
                invalid.fragmentConstants[9][axis] = bad;
                expect(frame(renderer, invalid), 0, 0, label + " invalid logical pitch rejection");
            }
        // The exact ShadowProj8 gate must leave ordinary texture filtering and
        // unrelated fragment constants alone. Linear at this checker boundary
        // yields gray; globally forcing point would produce black.
        auto ordinary = cpu;
        ordinary.material = WorldMaterial::fixed;
        ordinary.fragmentName = "MRenderXenon_Attrib_TexEnvMode01";
        ordinary.fragmentFlags = 0;
        ordinary.samplers[0] = shadow.samplers[0];
        ordinary.fragmentConstants[9][0] = std::numeric_limits<float>::quiet_NaN();
        const auto control = frame(renderer, ordinary);
        if (control.samples != samples || std::abs(int(control.pixel & 255) - 128) > 1 ||
            std::abs(int((control.pixel >> 8) & 255) - 128) > 1 ||
            std::abs(int((control.pixel >> 16) & 255) - 128) > 1 || (control.pixel >> 24) != 255)
            throw std::runtime_error("Shadow PCF exact-program gate changed ordinary linear sampling");
        // Uniform depth endpoints also verify the resolved R32Float path and
        // comparison convention independently of checkerboard coverage.
        for (int depth : {0, 1}) {
            buildAtlas(renderer, scale, depth);
            expect(frame(renderer, projector(atlas)), depth, samples, label + " resolved depth endpoints");
        }
    }
}
} // namespace DarkRecomp::MetalShadowPcfRegression

inline void runMetalShadowPcfTests() {
    DarkRecomp::MetalShadowPcfRegression::run();
}
