#pragma once
#include "renderer/engine/world_mesh.h"
#include "renderer/metal/engine_preview_metal.h"
#include <array>
#include <bit>
#include <cstdio>
#include <stdexcept>

namespace DarkRecomp::MetalDepthVertexRegression {
using namespace Native;
inline void require(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}
inline void put(uint8_t *p, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i)
        p[i] = uint8_t(value >> (24 - i * 8));
}
inline std::shared_ptr<StoredGeometry> geometry(unsigned weights) {
    auto g = std::make_shared<StoredGeometry>();
    g->vertexCount = 4;
    g->stride = 240;
    for (unsigned slot = 0; slot < 16; ++slot)
        if (slot != 11)
            g->formats[slot] = 4;
    g->vertices.resize(4 * g->stride);
    g->indices = {0, 1, 2, 0, 2, 3};
    const EngineVector position[4]{
        {-.73f, -.71f, .351f, 1}, {-.73f, .72f, .423f, 1}, {.74f, .72f, .557f, 1}, {.74f, -.71f, .485f, 1}};
    for (unsigned v = 0; v < 4; ++v) {
        std::array<EngineVector, 16> slots{};
        slots[0] = position[v];
        for (unsigned stage = 0; stage < 8; ++stage)
            slots[stage + 1] = {.017f + v * .001f, .2f + stage * .03f, .3f + v * .02f, 1};
        slots[3] = {1, .2f, .1f, 1};
        slots[4] = {.1f, .9f, .3f, 1};
        slots[9] = {.13f, .27f, .95f, 0};
        slots[10] = {1, 1, 1, 1};
        slots[12] = {2, 3, 4, 5};
        slots[14] = {6, 7, 8, 9};
        for (unsigned lane = 0; lane < weights; ++lane)
            (lane < 4 ? slots[13] : slots[15])[lane % 4] = 1.0f / weights;
        unsigned offset = v * g->stride;
        for (unsigned slot = 0; slot < 16; ++slot)
            if (g->formats[slot])
                for (float value : slots[slot]) {
                    put(g->vertices.data() + offset, std::bit_cast<uint32_t>(value));
                    offset += 4;
                }
    }
    return g;
}
inline WorldDraw richDraw(unsigned weights, unsigned clip) {
    WorldDraw d;
    auto g = geometry(weights);
    d.geometry = {g, g, 0, 6};
    d.targets[0] = 7801;
    d.targets[4] = 7802;
    d.viewport = {0, 0, 64, 64};
    d.material = WorldMaterial::fixed;
    d.fragmentName = "MRenderXenon_Attrib_TexEnvMode00";
    d.options.weights = weights;
    d.options.positionConversion = weights != 1;
    d.options.normal = d.options.normalizeNormal = d.options.tangents = d.options.vertexColor = true;
    // MODE_0=7 displaces position before projection, using converted texcoord0.
    // It must remain live even when all returned varyings are removed.
    d.options.modes = {7, 1, 8, 9, 10, 11, 13, 20};
    d.options.conversions.fill(true);
    d.options.matrices.fill(true);
    for (unsigned stage = 0; stage < 8; ++stage)
        d.options.coordinates[stage] = uint8_t(stage);
    d.constants.vectors[0] = {.89f, .037f, .017f, .013f};
    d.constants.vectors[1] = {-.029f, .93f, .011f, -.019f};
    d.constants.vectors[2] = {.041f, -.023f, .79f, .071f};
    d.constants.vectors[3] = {.013f, .007f, .009f, 1.04f};
    d.constants.vectors[7] = {.017f, -.023f, .011f, 0};
    d.constants.vectors[8] = {0, 1, 2, 3};
    d.constants.references[0] = {64, 16, 12, 0};
    d.constants.vectors[12] = {1, 0, 0, 1};
    d.constants.vectors[16] = {.91f, .83f, 1.07f, 1};
    d.constants.vectors[17] = {.013f, -.017f, .019f, 0};
    for (unsigned joint = 0; joint < 10; ++joint) {
        const float j = float(joint);
        d.constants.vectors[64 + joint * 3] = {1 + .007f * j, .003f * j, -.002f * j, .011f * j};
        d.constants.vectors[65 + joint * 3] = {-.002f * j, 1 - .005f * j, .001f * j, -.009f * j};
        d.constants.vectors[66 + joint * 3] = {.001f * j, -.003f * j, 1 + .004f * j, .005f * j};
    }
    for (unsigned stage = 0; stage < 8; ++stage) {
        const unsigned base = 104 + stage * 16;
        d.constants.references[stage + 1] = {base, base + 2, base + 6, 0};
        d.constants.vectors[base] = {.8f, .9f, 1.1f, 1};
        d.constants.vectors[base + 1] = {.01f, -.02f, .03f, 0};
        for (unsigned row = 0; row < 4; ++row)
            d.constants.vectors[base + 2 + row][row] = 1;
        d.constants.vectors[base + 6] = {0, 0, 1.5f, 2.5f};
        for (unsigned i = 1; i < 6; ++i)
            d.constants.vectors[base + 6 + i] = {.2f, .3f, .7f, 1};
    }
    d.depthRange = {.07f, .91f, 0, 0};
    if (clip) {
        d.clipPlanes.control = 1 | (clip == 2 ? 0x20000 : 0);
        d.clipPlanes.planes[0] = {1, 0, 0, 0};
    }
    put(d.attributes.data() + 92, 0x01100004);
    d.attributes[97] = 8;
    return d;
}
inline SimpleMesh command(const WorldDraw &d) {
    SimpleMesh m;
    m.world = std::make_shared<WorldDraw>(d);
    return m;
}
struct Observation {
    uint64_t samples = 0;
    std::array<uint32_t, 49> pixels{};
};
inline Observation frame(EnginePreviewMetal &renderer, const WorldDraw *before, const WorldDraw &measured) {
    auto clear = std::make_shared<WorldClear>();
    clear->targets = measured.targets;
    clear->targets[0] = 7801;
    clear->viewport = {0, 0, 64, 64};
    clear->flags = 49;
    clear->color = {0, 0, 0, 1};
    clear->depth = 0;
    SimpleMesh c;
    c.worldClear = clear;
    std::vector<SimpleMesh> commands{c};
    if (before)
        commands.push_back(command(*before));
    auto query = std::make_shared<WorldQuery>();
    query->result = std::make_shared<WorldQueryResult>();
    SimpleMesh begin, end;
    begin.worldQuery = end.worldQuery = query;
    begin.worldQueryBegin = true;
    commands.push_back(begin);
    commands.push_back(command(measured));
    commands.push_back(end);
    auto resolve = std::make_shared<WorldResolve>();
    resolve->targets[0] = 7801;
    resolve->viewport = {0, 0, 64, 64};
    resolve->rectangle = {0, 0, 64, 64};
    resolve->destination = {7803, 7804, 64, 64, 6, 0};
    SimpleMesh r, p;
    r.worldResolve = resolve;
    p.worldPresent = std::make_shared<WorldTexture>(resolve->destination);
    commands.push_back(r);
    commands.push_back(p);
    renderer.render(commands);
    Observation result;
    unsigned index = 0;
    for (unsigned y = 8; y < 64; y += 8)
        for (unsigned x = 8; x < 64; x += 8)
            result.pixels[index++] = renderer.readPixel(x, y);
    result.samples = query->result->samples.load();
    return result;
}
inline void run(EnginePreviewMetal &renderer) {
    const auto oldWidth = renderer.renderWidth(), oldHeight = renderer.renderHeight(),
               oldScale = renderer.renderScale();
    require(renderer.resizeRenderTarget(64, 64, 1), "Depth equivalence fixture target selection failed");
    unsigned cases = 0;
    for (unsigned weights : {1u, 4u, 8u})
        for (unsigned clip : {0u, 1u, 2u}) {
            const auto full = richDraw(weights, clip);
            const auto reference = frame(renderer, nullptr, full);
            require(reference.samples > 64 && reference.samples < 4096,
                    "Rich full-vertex reference produced no bounded coverage");
            auto depth = full;
            depth.material = WorldMaterial::depth;
            depth.fragmentName.clear();
            depth.targets[0] = 0;
            put(depth.attributes.data() + 92, 4);
            auto equal = full;
            put(equal.attributes.data() + 92, 0x01100002);
            equal.attributes[96] = 3;
            const auto forward = frame(renderer, &depth, equal);
            if (forward.samples != reference.samples || forward.pixels != reference.pixels) {
                std::fprintf(stderr, "MetalDepth weights=%u clip=%u reference=%llu optimized=%llu\n", weights,
                             clip, static_cast<unsigned long long>(reference.samples),
                             static_cast<unsigned long long>(forward.samples));
                throw std::runtime_error(
                    "Position-only depth differs from full vertex output under exact Equal depth");
            }
            // Reverse the roles: write depth with the full-color vertex function,
            // then count the position-only function at Equal. This catches coverage
            // changes in either direction, including clip/cull triangle handling.
            auto depthEqual = depth;
            put(depthEqual.attributes.data() + 92, 2);
            depthEqual.attributes[96] = 3;
            const auto reverse = frame(renderer, &full, depthEqual);
            require(reverse.samples == reference.samples && reverse.pixels == reference.pixels,
                    "Full/position-only depth equivalence failed in reverse direction");
            // A visibly small but many-ULP depth displacement must fail Equal.
            // This positive control prevents an accidentally disabled depth test
            // from making the two equivalence checks pass vacuously.
            equal.constants.vectors[2][3] += .01f;
            const auto shifted = frame(renderer, &depth, equal);
            require(shifted.samples == 0,
                    "Depth equivalence control did not reject displaced projected depth");
            ++cases;
        }
    require(renderer.resizeRenderTarget(oldWidth, oldHeight, oldScale),
            "Depth equivalence fixture target restoration failed");
    std::printf("MetalDepth: %u skinned1/4/8, radial-position, conversion, perspective and clip/cull "
                "Equal-depth cases passed.\n",
                cases);
}
} // namespace DarkRecomp::MetalDepthVertexRegression

inline void runMetalDepthVertexTests(DarkRecomp::EnginePreviewMetal &renderer) {
    DarkRecomp::MetalDepthVertexRegression::run(renderer);
}
