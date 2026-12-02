#pragma once
#include "renderer/engine/world_mesh.h"
#include "renderer/metal/engine_preview_metal.h"
#import <AppKit/AppKit.h>
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace DarkRecomp::MetalUnusedDepthRegression {
using namespace Native;
constexpr unsigned extent = 16;
constexpr uint32_t colorTarget = 8801, depthTarget = 8802;
inline void require(bool value, const char *message) {
    if (!value)
        throw std::runtime_error(message);
}
inline void put(uint8_t *p, uint32_t value) {
    for (unsigned i = 0; i != 4; ++i)
        p[i] = uint8_t(value >> (24 - i * 8));
}
inline std::shared_ptr<StoredGeometry> geometry(float depth) {
    auto g = std::make_shared<StoredGeometry>();
    g->vertexCount = 4;
    g->stride = 32;
    g->formats[0] = g->formats[1] = 4;
    g->vertices.resize(128);
    g->indices = {0, 1, 2, 2, 1, 3};
    const float positions[4][4]{{-1, -1, depth, 1}, {-1, 1, depth, 1},
                                {1, -1, depth, 1}, {1, 1, depth, 1}};
    for (unsigned v = 0; v != 4; ++v) {
        for (unsigned c = 0; c != 4; ++c)
            put(g->vertices.data() + v * 32 + c * 4, std::bit_cast<uint32_t>(positions[v][c]));
        constexpr float uv[4]{.5f, .5f, 0, 1};
        for (unsigned c = 0; c != 4; ++c)
            put(g->vertices.data() + v * 32 + 16 + c * 4, std::bit_cast<uint32_t>(uv[c]));
    }
    return g;
}
inline WorldDraw draw(std::array<float, 4> color, float depth = .5f) {
    auto g = geometry(depth);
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
    return d;
}
inline WorldDraw probe(std::array<float, 4> color, float depth, uint8_t stencil) {
    auto d = draw(color, depth);
    put(d.attributes.data() + 92, 0x1104002);
    d.attributes[96] = 3; // Depth Equal.
    d.attributes[120] = 0x30; // Stencil Equal, all operations Keep.
    d.attributes[124] = stencil;
    d.attributes[125] = d.attributes[126] = 255;
    return d;
}
inline void scissor(WorldDraw &d, unsigned left, unsigned top, unsigned right, unsigned bottom) {
    uint32_t flags = 0;
    for (unsigned i = 0; i != 4; ++i)
        flags = flags << 8 | d.attributes[92 + i];
    put(d.attributes.data() + 92, flags | 0x20);
    put(d.attributes.data() + 112, top << 16 | left);
    put(d.attributes.data() + 116, bottom << 16 | right);
}
inline SimpleMesh command(const WorldDraw &d) {
    SimpleMesh m;
    m.world = std::make_shared<WorldDraw>(d);
    return m;
}
inline SimpleMesh clear(unsigned size, float depth, uint32_t stencil) {
    auto c = std::make_shared<WorldClear>();
    c->targets[0] = colorTarget;
    c->targets[4] = depthTarget;
    c->viewport = {0, 0, size, size};
    c->flags = 49;
    c->color = {0, 0, 0, 1};
    c->depth = depth;
    c->stencil = stencil;
    SimpleMesh m;
    m.worldClear = c;
    return m;
}
struct Expected {
    std::shared_ptr<WorldQueryResult> result;
    uint64_t samples;
};
struct Batch {
    std::vector<SimpleMesh> commands;
    std::vector<Expected> queries;
};
inline void query(Batch &batch, std::vector<WorldDraw> draws, uint64_t expected) {
    auto q = std::make_shared<WorldQuery>();
    q->result = std::make_shared<WorldQueryResult>();
    SimpleMesh begin, end;
    begin.worldQuery = end.worldQuery = q;
    begin.worldQueryBegin = true;
    batch.commands.push_back(begin);
    for (const auto &d : draws)
        batch.commands.push_back(command(d));
    batch.commands.push_back(end);
    batch.queries.push_back({q->result, expected});
}
inline void present(Batch &batch) {
    auto r = std::make_shared<WorldResolve>();
    r->targets[0] = colorTarget;
    r->viewport = r->rectangle = {0, 0, extent, extent};
    r->destination = {8810, 8811, extent, extent, 6, 0};
    SimpleMesh resolve, display;
    resolve.worldResolve = r;
    display.worldPresent = std::make_shared<WorldTexture>(r->destination);
    batch.commands.push_back(resolve);
    batch.commands.push_back(display);
}
inline void verify(const Batch &batch) {
    for (const auto &q : batch.queries)
        if (q.result->samples.load() != q.samples)
            throw std::runtime_error("Unused-depth logical samples got=" +
                                     std::to_string(q.result->samples.load()) + " expected=" +
                                     std::to_string(q.samples));
}
inline std::vector<uint32_t> pixels(EnginePreviewMetal &renderer, bool quadrants = false,
                                    uint32_t expected = 0xffff0000) {
    std::vector<uint32_t> result;
    const unsigned scale = renderer.renderScale();
    for (unsigned y = 0; y != renderer.renderHeight(); ++y)
        for (unsigned x = 0; x != renderer.renderWidth(); ++x) {
            const auto wanted = !quadrants ? expected : y / scale >= 8 ? 0xff0000ffu :
                                x / scale < 8 ? 0xff00ff00u : 0xffff0000u;
            const auto pixel = renderer.readPixel(x, y);
            require(pixel == wanted, "Unused-depth changed exact retained color/depth/stencil output");
            result.push_back(pixel);
        }
    return result;
}
inline Batch growth() {
    Batch b;
    b.commands.push_back(clear(8, .25f, 3));
    query(b, {draw({1, 0, 0, 1}, .75f)}, extent * extent);
    auto old = probe({0, 1, 0, 1}, .25f, 3);
    scissor(old, 0, 0, 8, 8);
    query(b, {old}, 64);
    auto added = probe({0, 0, 1, 1}, 0, 0);
    scissor(added, 8, 0, 16, 8);
    query(b, {added}, 64);
    present(b);
    return b;
}
inline Batch required(unsigned bit) {
    Batch b;
    b.commands.push_back(clear(extent, .5f, 7));
    const float writtenDepth = bit == 4 ? .75f : .5f;
    const uint8_t writtenStencil = bit == 0x4000 ? 3 : 7;
    auto control = draw({0, 1, 0, 1}, writtenDepth);
    put(control.attributes.data() + 92, 0x1100000 | bit);
    control.attributes[96] = 3;
    if (bit == 0x4000) {
        control.attributes[120] = 0x80; // Always, pass Replace3.
        control.attributes[121] = 2;
        control.attributes[124] = writtenStencil;
        control.attributes[125] = control.attributes[126] = 255;
    }
    query(b, {control}, extent * extent);
    query(b, {probe({0, 0, 1, 1}, writtenDepth, writtenStencil)}, extent * extent);
    present(b);
    return b;
}
inline Batch compatible() {
    Batch b;
    b.commands.push_back(clear(extent, .5f, 7));
    auto first = draw({0, 1, 0, 1});
    put(first.attributes.data() + 92, 0x1100002);
    first.attributes[96] = 8;
    // One scope keeps the required-depth encoder open for the eligible draw,
    // independently of whether query coalescing is enabled for the test run.
    query(b, {first, draw({0, 0, 1, 1})}, 2 * extent * extent);
    present(b);
    return b;
}
inline Batch uploadBoundary() {
    Batch b;
    b.commands.push_back(clear(extent, .5f, 7));
    auto first = draw({0, 1, 0, 1});
    put(first.attributes.data() + 92, 0x1100002);
    first.attributes[96] = 8;
    auto textured = draw({1, 1, 1, 1});
    textured.fragmentName = "MRenderXenon_Attrib_TexEnvMode01";
    auto image = std::make_shared<ColorImage>();
    image->width = image->height = 2;
    for (unsigned i = 0; i != 4; ++i)
        image->pixels.insert(image->pixels.end(), {0, 0, 255, 255});
    // The generated mip unconditionally closes the previous encoder, even if
    // the independent lossless-upload experiment is disabled.
    textured.textures[0] = image;
    textured.textureObjects[0] = {8820, 8821, 2, 2, 6, 0};
    textured.samplers[0].valid = textured.samplers[0].baseOnly = true;
    textured.samplers[0].address.fill(2);
    query(b, {first, textured}, 2 * extent * extent);
    query(b, {probe({0, 0, 1, 1}, .5f, 7)}, extent * extent);
    present(b);
    return b;
}
inline void run() {
    struct Restore {
        bool existed = std::getenv("DARK_METAL_OMIT_UNUSED_DEPTH") != nullptr;
        std::string old = existed ? std::getenv("DARK_METAL_OMIT_UNUSED_DEPTH") : "";
        ~Restore() {
            if (existed)
                setenv("DARK_METAL_OMIT_UNUSED_DEPTH", old.c_str(), 1);
            else
                unsetenv("DARK_METAL_OMIT_UNUSED_DEPTH");
        }
    } restore;
    for (unsigned scale : {1u, 2u}) {
        const unsigned physical = extent * scale;
        NSView *a = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, physical, physical)];
        NSView *b = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, physical, physical)];
        setenv("DARK_METAL_OMIT_UNUSED_DEPTH", "0", 1);
        EnginePreviewMetal legacy((__bridge void *)a, physical, physical, scale);
        setenv("DARK_METAL_OMIT_UNUSED_DEPTH", "1", 1);
        EnginePreviewMetal omitted((__bridge void *)b, physical, physical, scale);
        require(!legacy.attachmentInfo().omitUnusedDepthRequested &&
                    omitted.attachmentInfo().omitUnusedDepthRequested,
                "Unused-depth constructor policy was not captured");
        auto compare = [&](Batch first, Batch second, bool quadrants = false) {
            legacy.render(first.commands);
            omitted.render(second.commands);
            require(pixels(legacy, quadrants) == pixels(omitted, quadrants),
                    "Unused-depth legacy/native exact pixel mismatch");
            verify(first);
            verify(second);
        };
        compare(growth(), growth(), true);
        require(omitted.attachmentInfo().eligibleDraws == 1 &&
                    omitted.attachmentInfo().omittedDepthDraws == 1 &&
                    omitted.attachmentInfo().requiredDepthDraws == 2,
                "Eligible fresh encoder did not omit depth while preserving logical growth/history");
        require(legacy.attachmentInfo().retainedDepthDraws == 1 &&
                    legacy.attachmentInfo().omittedDepthDraws == 0,
                "Legacy eligible control did not retain its original depth attachment");
        for (unsigned bit : {2u, 4u, 0x4000u}) {
            const auto before = omitted.attachmentInfo();
            compare(required(bit), required(bit));
            const auto after = omitted.attachmentInfo();
            require(after.omittedDepthDraws == before.omittedDepthDraws &&
                        after.eligibleDraws == before.eligibleDraws &&
                        after.requiredDepthDraws - before.requiredDepthDraws == 2,
                    "Depth test/write/stencil bit incorrectly qualified for omission");
        }
        const auto before = omitted.attachmentInfo();
        const auto beforeLegacyEncoders = legacy.queryInfo().renderEncoders;
        const auto beforeOmittedEncoders = omitted.queryInfo().renderEncoders;
        compare(compatible(), compatible());
        const auto after = omitted.attachmentInfo();
        require(after.omittedDepthDraws == before.omittedDepthDraws &&
                    after.retainedDepthDraws - before.retainedDepthDraws == 1 &&
                    omitted.queryInfo().renderEncoders - beforeOmittedEncoders ==
                        legacy.queryInfo().renderEncoders - beforeLegacyEncoders,
                "Compatible required-depth encoder was split or its depth was dropped");
        const auto beforeUpload = omitted.attachmentInfo();
        compare(uploadBoundary(), uploadBoundary());
        const auto afterUpload = omitted.attachmentInfo();
        require(afterUpload.omittedDepthDraws - beforeUpload.omittedDepthDraws == 1 &&
                    afterUpload.retainedDepthDraws == beforeUpload.retainedDepthDraws &&
                    afterUpload.requiredDepthDraws - beforeUpload.requiredDepthDraws == 2,
                "Fresh image blit was not considered before selecting the reopened depth attachment");
    }
    std::fprintf(stderr, "[MetalUnusedDepth] PASS exact pixels/logical queries, preserved growth/history, "
                         "state-bit controls, compatible reuse and image-upload boundary atscale1/2\n");
}
} // namespace DarkRecomp::MetalUnusedDepthRegression

inline void runMetalUnusedDepthTests() {
    DarkRecomp::MetalUnusedDepthRegression::run();
}
