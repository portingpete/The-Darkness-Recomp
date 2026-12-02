#pragma once

#include "renderer/engine/world_mesh.h"
#include "renderer/metal/engine_preview_metal.h"
#include <AppKit/AppKit.h>
#include <array>
#include <bit>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

// Independent coverage and retained-depth checks for the optional Always-alpha
// specialization. Each renderer captures its policy at construction.
namespace DarkRecomp::MetalAlphaSpecializationRegression {
using namespace Native;
constexpr unsigned extent = 32;
constexpr uint32_t colorTarget = 7901, depthTarget = 7902;
inline void put(uint8_t *p, uint32_t value) {
    for (unsigned i = 0; i != 4; ++i)
        p[i] = uint8_t(value >> (24 - i * 8));
}
inline std::shared_ptr<StoredGeometry> quad(bool texcoord = false) {
    auto g = std::make_shared<StoredGeometry>();
    g->vertexCount = 4;
    g->stride = texcoord ? 32 : 16;
    g->formats[0] = 4;
    if (texcoord)
        g->formats[1] = 4;
    g->vertices.resize(g->stride * 4);
    g->indices = {0, 1, 2, 2, 1, 3};
    constexpr float positions[4][4]{{-1, -1, .5f, 1}, {-1, 1, .5f, 1},
                                    {1, -1, .5f, 1}, {1, 1, .5f, 1}};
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
inline WorldDraw draw(const std::shared_ptr<StoredGeometry> &g, std::array<float, 4> color) {
    WorldDraw d;
    d.geometry = {g, g, 0, 6};
    d.targets[0] = colorTarget;
    d.targets[4] = depthTarget;
    d.viewport = {0, 0, extent, extent};
    d.material = WorldMaterial::fixed;
    d.fragmentName = "MRenderXenon_Attrib_TexEnvMode00";
    for (unsigned row = 0; row != 4; ++row)
        d.constants.vectors[row][row] = 1;
    d.constants.references[0][2] = 10;
    d.constants.vectors[10] = color;
    put(d.attributes.data() + 92, 0x1100000);
    d.attributes[97] = 8;
    d.attributes[99] = 128;
    return d;
}
inline SimpleMesh command(const WorldDraw &d) {
    SimpleMesh m;
    m.world = std::make_shared<WorldDraw>(d);
    return m;
}
inline SimpleMesh clear() {
    auto c = std::make_shared<WorldClear>();
    c->targets[0] = colorTarget;
    c->targets[4] = depthTarget;
    c->viewport = {0, 0, extent, extent};
    c->flags = 49;
    c->color = {0, 0, 0, 1};
    c->depth = 0;
    SimpleMesh m;
    m.worldClear = c;
    return m;
}
inline void present(std::vector<SimpleMesh> &commands) {
    auto r = std::make_shared<WorldResolve>();
    r->targets[0] = colorTarget;
    r->viewport = r->rectangle = {0, 0, extent, extent};
    r->destination = {7903, 7904, extent, extent, 6, 0};
    SimpleMesh resolve, display;
    resolve.worldResolve = r;
    display.worldPresent = std::make_shared<WorldTexture>(r->destination);
    commands.push_back(resolve);
    commands.push_back(display);
}
struct Observation {
    uint32_t pixel;
    uint64_t samples;
    bool operator==(const Observation &) const = default;
};
inline Observation measured(EnginePreviewMetal &renderer, std::vector<SimpleMesh> commands,
                            const WorldDraw &d) {
    auto q = std::make_shared<WorldQuery>();
    q->result = std::make_shared<WorldQueryResult>();
    SimpleMesh begin, end;
    begin.worldQuery = end.worldQuery = q;
    begin.worldQueryBegin = true;
    commands.push_back(begin);
    commands.push_back(command(d));
    commands.push_back(end);
    present(commands);
    renderer.render(commands);
    const uint32_t pixel = renderer.readPixel(extent / 2, extent / 2);
    return {pixel, q->result->samples.load()};
}
inline void expect(Observation actual, Observation wanted, const std::string &label) {
    if (actual != wanted)
        throw std::runtime_error("Always-alpha " + label + ": RGBA=" + std::to_string(actual.pixel) +
                                 " samples=" + std::to_string(actual.samples) + ", expected RGBA=" +
                                 std::to_string(wanted.pixel) + " samples=" + std::to_string(wanted.samples));
}
inline bool accepted(unsigned function, unsigned alpha) {
    switch (function) {
    case 1: return false;
    case 2: return alpha < 128;
    case 3: return alpha == 128;
    case 4: return alpha <= 128;
    case 5: return alpha > 128;
    case 6: return alpha != 128;
    case 7: return alpha >= 128;
    case 8: return true;
    default: throw std::logic_error("alpha function");
    }
}
struct PolicyEnvironment {
    std::string old;
    bool present = false;
    PolicyEnvironment() {
        if (const char *v = std::getenv("DARK_METAL_NATIVE_ALPHA_ALWAYS")) {
            old = v;
            present = true;
        }
    }
    ~PolicyEnvironment() {
        if (present)
            setenv("DARK_METAL_NATIVE_ALPHA_ALWAYS", old.c_str(), 1);
        else
            unsetenv("DARK_METAL_NATIVE_ALPHA_ALWAYS");
    }
};
inline void run() {
    PolicyEnvironment restore;
    NSView *legacyView = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, extent, extent)];
    NSView *nativeView = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, extent, extent)];
    setenv("DARK_METAL_NATIVE_ALPHA_ALWAYS", "0", 1);
    EnginePreviewMetal legacy((__bridge void *)legacyView, extent, extent);
    setenv("DARK_METAL_NATIVE_ALPHA_ALWAYS", "1", 1);
    EnginePreviewMetal specialized((__bridge void *)nativeView, extent, extent);
    std::array<EnginePreviewMetal *, 2> renderers{&legacy, &specialized};
    const auto geometry = quad();
    auto probe = draw(geometry, {0, 0, 1, 1});
    put(probe.attributes.data() + 92, 0x1100002);
    probe.attributes[96] = 3; // Equal, without writing depth.
    auto coverage = [&](unsigned function, unsigned alpha, bool atc) {
        auto red = draw(geometry, {1, 0, 0, float(alpha) / 255.0f});
        put(red.attributes.data() + 92, 0x1100004 | unsigned(atc));
        red.attributes[97] = uint8_t(function);
        const bool passes = atc ? alpha != 0 : accepted(function, alpha);
        const Observation expected{passes ? (uint32_t(alpha) << 24) | 0xff : 0xff000000,
                                   passes ? extent * extent : 0};
        std::array<Observation, 2> first{}, depth{};
        for (unsigned i = 0; i != renderers.size(); ++i) {
            first[i] = measured(*renderers[i], {clear()}, red);
            expect(first[i], expected, "color/coverage function=" + std::to_string(function) +
                       " alpha=" + std::to_string(alpha) + " ATC=" + std::to_string(atc));
            // Separate frame deliberately retains the previous world depth.
            depth[i] = measured(*renderers[i], {}, probe);
            expect(depth[i], {passes ? 0xffff0000u : 0xff000000u, passes ? extent * extent : 0},
                   "retained depth Equal");
        }
        if (first[0] != first[1] || depth[0] != depth[1])
            throw std::runtime_error("Always-alpha legacy/native coverage parity");
    };
    for (unsigned fn = 1; fn <= 8; ++fn)
        for (unsigned alpha : {0u, 128u, 255u})
            coverage(fn, alpha, false);
    // ATC replaces the software Never test with Always; hardware still rejects
    // alpha0 and retains alpha1, including their depth/visibility effects.
    coverage(1, 0, true);
    coverage(1, 255, true);

    // No query boundaries between these draws: transition the cached generic
    // and specialized pipelines within one encoder, in both directions.
    constexpr unsigned functions[8]{8, 1, 2, 8, 5, 8, 3, 8};
    for (auto *renderer : renderers) {
        std::vector<SimpleMesh> commands{clear()};
        for (unsigned band = 0; band != 8; ++band) {
            auto d = draw(geometry, {1, 0, 0, 128.0f / 255.0f});
            d.attributes[97] = uint8_t(functions[band]);
            put(d.attributes.data() + 92, 0x1100020);
            put(d.attributes.data() + 112, band * 4);
            put(d.attributes.data() + 116, (extent << 16) | ((band + 1) * 4));
            commands.push_back(command(d));
        }
        present(commands);
        renderer->render(commands);
        for (unsigned band = 0; band != 8; ++band) {
            const auto wanted = accepted(functions[band], 128) ? 0x800000ffu : 0xff000000u;
            if (renderer->readPixel(band * 4 + 2, extent / 2) != wanted)
                throw std::runtime_error("Always-alpha cached generic/specialized transition");
        }
    }

    // Replacing stencil on a surviving Always fragment must work. A following
    // Never fragment must leave that value intact, even with Replace configured.
    for (auto *renderer : renderers) {
        auto first = draw(geometry, {1, 0, 0, 1});
        put(first.attributes.data() + 92, 0x1104000);
        first.attributes[120] = 0x80; // stencil Always, fail Keep
        first.attributes[121] = 2; // depth pass Replace
        first.attributes[124] = 3;
        first.attributes[125] = first.attributes[126] = 255;
        auto rejected = first;
        rejected.attributes[97] = 1;
        rejected.attributes[124] = 7;
        auto stencilProbe = draw(geometry, {0, 0, 1, 1});
        put(stencilProbe.attributes.data() + 92, 0x1104000);
        stencilProbe.attributes[120] = 0x30; // Equal, all operations Keep
        stencilProbe.attributes[124] = 3;
        stencilProbe.attributes[125] = stencilProbe.attributes[126] = 255;
        expect(measured(*renderer, {clear(), command(first), command(rejected)}, stencilProbe),
               {0xffff0000u, extent * extent}, "stencil replacement and Never retention");
    }

    // ShadowProj8 contains an original KIL independently of wrapper alpha. The
    // Always specialization must preserve that discard, including visibility.
    auto shadow = draw(quad(true), {1, 1, 1, 1});
    shadow.material = WorldMaterial::post;
    shadow.fragmentName = "XREngine_ShadowProj";
    shadow.fragmentFlags = 8;
    shadow.options.modes.fill(4);
    shadow.options.modes[0] = 0;
    shadow.fragmentConstants[1] = {0, 0, 1, 1};
    shadow.fragmentConstants[2] = {0, 0, 1, 1};
    for (unsigned row = 0; row != 3; ++row)
        shadow.fragmentConstants[3 + row][row] = 1;
    shadow.fragmentConstants[9] = {.125f, .125f, 0, 0};
    for (unsigned slot = 0; slot != 2; ++slot) {
        auto image = std::make_shared<ColorImage>();
        image->width = image->height = 8;
        image->pixels.resize(8 * 8 * 4, slot == 0 ? 255 : 0);
        for (unsigned pixel = 0; pixel != 64; ++pixel)
            image->pixels[pixel * 4 + 3] = 255;
        shadow.textures[slot] = image;
        shadow.textureObjects[slot] = {7910 + slot * 2, 7911 + slot * 2, 8, 8, 6, 0};
        shadow.samplers[slot].valid = true;
        shadow.samplers[slot].baseOnly = true;
    }
    for (float sign : {-1.0f, 1.0f}) {
        shadow.fragmentConstants[6] = {0, 0, 0, sign};
        const auto a = measured(legacy, {clear()}, shadow);
        const auto b = measured(specialized, {clear()}, shadow);
        if (a != b || a.samples != (sign < 0 ? 0u : extent * extent))
            throw std::runtime_error("Always-alpha must retain original ShadowProj8 KIL");
    }
}
} // namespace DarkRecomp::MetalAlphaSpecializationRegression

inline void runMetalAlphaSpecializationTests() {
    DarkRecomp::MetalAlphaSpecializationRegression::run();
}
