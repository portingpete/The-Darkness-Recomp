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

namespace DarkRecomp::MetalCoalescedQueryRegression {
using namespace Native;
constexpr unsigned extent = 16;
constexpr uint32_t colorA = 8701, depthA = 8702, colorB = 8703, depthB = 8704;
inline void require(bool value, const char *message) {
    if (!value)
        throw std::runtime_error(message);
}
inline void put(uint8_t *p, uint32_t value) {
    for (unsigned i = 0; i != 4; ++i)
        p[i] = uint8_t(value >> (24 - i * 8));
}
inline std::shared_ptr<StoredGeometry> geometry() {
    auto g = std::make_shared<StoredGeometry>();
    g->vertexCount = 4;
    g->stride = 16;
    g->formats[0] = 4;
    g->vertices.resize(64);
    g->indices = {0, 1, 2, 2, 1, 3};
    constexpr float positions[4][4]{{-1, -1, .5f, 1}, {-1, 1, .5f, 1},
                                    {1, -1, .5f, 1}, {1, 1, .5f, 1}};
    for (unsigned v = 0; v != 4; ++v)
        for (unsigned c = 0; c != 4; ++c)
            put(g->vertices.data() + v * 16 + c * 4, std::bit_cast<uint32_t>(positions[v][c]));
    return g;
}
inline WorldDraw draw(unsigned right = extent, unsigned bottom = extent, unsigned left = 0,
                      unsigned top = 0, uint32_t target = colorA) {
    static const auto g = geometry();
    WorldDraw d;
    d.geometry = {g, g, 0, 6};
    d.targets[0] = target;
    d.targets[4] = target == colorA ? depthA : depthB;
    d.viewport = {0, 0, extent, extent};
    d.material = WorldMaterial::fixed;
    d.fragmentName = "MRenderXenon_Attrib_TexEnvMode00";
    for (unsigned row = 0; row != 4; ++row)
        d.constants.vectors[row][row] = 1;
    d.constants.references[0][2] = 10;
    d.constants.vectors[10] = {1, 0, 0, 1};
    put(d.attributes.data() + 92, 0x1100020);
    d.attributes[97] = 8;
    put(d.attributes.data() + 112, (top << 16) | left);
    put(d.attributes.data() + 116, (bottom << 16) | right);
    return d;
}
inline SimpleMesh command(const WorldDraw &draw) {
    SimpleMesh m;
    m.world = std::make_shared<WorldDraw>(draw);
    return m;
}
inline SimpleMesh clear(uint32_t target = colorA) {
    auto c = std::make_shared<WorldClear>();
    c->targets[0] = target;
    c->targets[4] = target == colorA ? depthA : depthB;
    c->viewport = {0, 0, extent, extent};
    c->flags = 49;
    c->color = {0, 0, 0, 1};
    SimpleMesh m;
    m.worldClear = c;
    return m;
}
inline SimpleMesh resolve(uint32_t object = 8710) {
    auto r = std::make_shared<WorldResolve>();
    r->targets[0] = colorA;
    r->viewport = r->rectangle = {0, 0, extent, extent};
    r->destination = {object, object + 1, extent, extent, 6, 0};
    SimpleMesh m;
    m.worldResolve = r;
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
inline void query(Batch &batch, std::vector<SimpleMesh> body, uint64_t expected,
                  std::shared_ptr<WorldQueryResult> shared = {}, bool verify = true) {
    auto q = std::make_shared<WorldQuery>();
    q->result = shared ? std::move(shared) : std::make_shared<WorldQueryResult>();
    SimpleMesh begin, end;
    begin.worldQuery = end.worldQuery = q;
    begin.worldQueryBegin = true;
    batch.commands.push_back(begin);
    batch.commands.insert(batch.commands.end(), body.begin(), body.end());
    batch.commands.push_back(end);
    if (verify)
        batch.queries.push_back({q->result, expected});
}
inline void present(Batch &batch, std::array<float, 4> color) {
    auto final = draw();
    final.constants.vectors[10] = color;
    batch.commands.push_back(command(final)); // Deliberately outside every query.
    auto r = resolve();
    SimpleMesh display;
    display.worldPresent = std::make_shared<WorldTexture>(r.worldResolve->destination);
    batch.commands.push_back(r);
    batch.commands.push_back(display);
}
inline void verify(const Batch &batch) {
    for (unsigned index = 0; index != batch.queries.size(); ++index) {
        const auto &q = batch.queries[index];
        const auto actual = q.result->samples.load();
        if (actual != q.samples)
            throw std::runtime_error("Coalesced query " + std::to_string(index) + " got=" +
                                     std::to_string(actual) + " expected=" + std::to_string(q.samples));
    }
}
inline std::vector<uint32_t> pixels(EnginePreviewMetal &renderer, uint32_t expected) {
    std::vector<uint32_t> result;
    for (unsigned y = 0; y != renderer.renderHeight(); ++y)
        for (unsigned x = 0; x != renderer.renderWidth(); ++x) {
            const auto pixel = renderer.readPixel(x, y);
            require(pixel == expected, "Coalescing changed retained framebuffer/state output");
            result.push_back(pixel);
        }
    return result;
}
inline Batch spill() {
    Batch b;
    b.commands.push_back(clear());
    query(b, {}, 0);
    for (unsigned count = 1; count <= 257; ++count) {
        std::vector<SimpleMesh> body;
        const auto rows = count / extent, remainder = count % extent;
        if (rows)
            body.push_back(command(draw(extent, rows)));
        if (remainder) {
            // Count257 reuses one top-left pixel after its full256-pixel draw.
            const unsigned top = rows == extent ? 0 : rows;
            body.push_back(command(draw(remainder, top + 1, 0, top)));
        }
        query(b, std::move(body), count);
        if (count % 17 == 0) {
            b.commands.push_back(command(draw())); // Must never add to a query.
            query(b, {}, 0); // No slot or buffer may be consumed by an empty scope.
        }
    }
    query(b, {}, 0);
    present(b, {0, 0, 1, 1});
    return b;
}
inline Batch boundaries() {
    Batch b;
    b.commands = {clear(), clear(colorB)};
    query(b, {}, 0);
    // The same logical query crosses three encoders, two attachment sets and
    // a full-screen resolve helper that must contribute no visibility samples.
    query(b, {command(draw(3, 2)), command(draw(5, 3, 0, 0, colorB)), resolve(8720),
              command(draw(4, 4))}, 6 + 15 + 16);
    auto partial = std::make_shared<WorldClear>();
    partial->targets[0] = colorA;
    partial->viewport = {0, 0, extent, extent};
    partial->flags = 1;
    partial->color = {0, 0, 1, 1};
    partial->rectangle = std::array<int32_t, 4>{4, 4, 12, 10};
    SimpleMesh partialClear;
    partialClear.worldClear = partial;
    // The partial clear draws a helper triangle over48 logical pixels. Only
    // the two surrounding world draws may contribute to this query's result.
    query(b, {command(draw(2, 3)), partialClear, command(draw(7, 2))}, 6 + 14);
    b.commands.push_back(command(draw()));
    auto never = draw();
    never.attributes[97] = 1;
    query(b, {command(never)}, 0);
    auto less = draw(5, 7);
    less.attributes[97] = 2;
    less.attributes[99] = 128;
    less.constants.vectors[10][3] = 0;
    query(b, {command(less)}, 35);
    // Establish complete retained depth/stencil, then run an unqueried Never
    // draw configured to replace both. It must neither count nor change them.
    auto write = draw();
    put(write.attributes.data() + 92, 0x1104024);
    write.attributes[120] = 0x80;
    write.attributes[121] = 2;
    write.attributes[124] = 3;
    write.attributes[125] = write.attributes[126] = 255;
    query(b, {command(write)}, extent * extent);
    auto rejected = write;
    rejected.attributes[97] = 1;
    rejected.attributes[124] = 7;
    b.commands.push_back(command(rejected));
    auto equal = draw(6, 9);
    put(equal.attributes.data() + 92, 0x1104022);
    equal.attributes[96] = 3;
    equal.attributes[120] = 0x30;
    equal.attributes[124] = 3;
    equal.attributes[125] = equal.attributes[126] = 255;
    query(b, {command(equal)}, 54);
    auto depthNever = draw();
    put(depthNever.attributes.data() + 92, 0x1100022);
    depthNever.attributes[96] = 1;
    query(b, {command(depthNever)}, 0);
    query(b, {}, 0);
    present(b, {0, 1, 0, 1});
    return b;
}
inline void asynchronous(EnginePreviewMetal &renderer) {
    std::vector<MetalFrameTimings> completed;
    renderer.takeCompletedTimings(completed); // Drain earlier fixture records.
    std::array<Batch, 3> pending;
    const auto latest = std::make_shared<WorldQueryResult>();
    for (unsigned frame = 0; frame != pending.size(); ++frame) {
        auto &batch = pending[frame];
        batch.commands.push_back(clear());
        query(batch, {command(draw((frame + 1) * 2))}, (frame + 1) * 2 * extent);
        query(batch, {command(draw(frame * 2 + 1))}, 0, latest, false);
        present(batch, {0, 0, 1, 1});
        renderer.render(batch.commands);
        renderer.submitToGpu(); // Real command submission; no drawable or CPU readback wait.
    }
    renderer.waitForGpu();
    for (const auto &batch : pending)
        verify(batch);
    require(latest->samples.load() == 5 * extent,
            "Asynchronous query publication overwrote a newer result with an older frame");
    renderer.takeCompletedTimings(completed);
    require(completed.size() == pending.size(), "Missing asynchronous ordered completion record");
    for (unsigned i = 1; i != completed.size(); ++i)
        require(completed[i].completedFrameId > completed[i - 1].completedFrameId,
                "Asynchronous completion records were not published in frame order");
    pixels(renderer, 0xffff0000);
}
inline void run() {
    struct Restore {
        bool existed = std::getenv("DARK_METAL_COALESCE_QUERIES") != nullptr;
        std::string old = existed ? std::getenv("DARK_METAL_COALESCE_QUERIES") : "";
        ~Restore() {
            if (existed)
                setenv("DARK_METAL_COALESCE_QUERIES", old.c_str(), 1);
            else
                unsetenv("DARK_METAL_COALESCE_QUERIES");
        }
    } restore;
    for (unsigned scale : {1u, 2u}) {
        const unsigned physical = extent * scale;
        NSView *a = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, physical, physical)];
        NSView *b = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, physical, physical)];
        setenv("DARK_METAL_COALESCE_QUERIES", "0", 1);
        EnginePreviewMetal legacy((__bridge void *)a, physical, physical, scale);
        setenv("DARK_METAL_COALESCE_QUERIES", "1", 1);
        EnginePreviewMetal coalesced((__bridge void *)b, physical, physical, scale);
        require(!legacy.queryInfo().coalescingRequested && coalesced.queryInfo().coalescingRequested,
                "Query coalescing constructor policy was not captured");
        auto first = boundaries(), second = boundaries();
        legacy.render(first.commands);
        coalesced.render(second.commands);
        require(pixels(legacy, 0xff00ff00) == pixels(coalesced, 0xff00ff00),
                "Coalescing changed exact boundary/depth/stencil pixels");
        verify(first);
        verify(second);
        if (scale == 1) {
            const auto beforeLegacy = legacy.queryInfo(), beforeNative = coalesced.queryInfo();
            first = spill();
            second = spill();
            legacy.render(first.commands);
            coalesced.render(second.commands);
            require(pixels(legacy, 0xffff0000) == pixels(coalesced, 0xffff0000),
                    "Query capacity spill changed exact pixels");
            verify(first);
            verify(second);
            const auto afterLegacy = legacy.queryInfo(), afterNative = coalesced.queryInfo();
            require(afterNative.visibilityBuffers - beforeNative.visibilityBuffers == 2 &&
                        afterNative.capacitySplits - beforeNative.capacitySplits == 1 &&
                        afterNative.segments - beforeNative.segments == 257 &&
                        afterNative.reusedQueryRegions - beforeNative.reusedQueryRegions == 255,
                    "257 query regions did not use256 unique slots then one fresh encoder buffer");
            require(afterLegacy.visibilityBuffers - beforeLegacy.visibilityBuffers == 257 &&
                        afterLegacy.segments - beforeLegacy.segments == 257,
                    "Legacy query control did not retain independent per-encoder buffers");
            require(afterNative.renderEncoders - beforeNative.renderEncoders <
                        afterLegacy.renderEncoders - beforeLegacy.renderEncoders,
                    "Coalescing did not reduce actual render encoder creation");
            asynchronous(legacy);
            asynchronous(coalesced);
        }
    }
    std::fprintf(stderr, "[MetalCoalescedQueries] PASS unique257-slot spill, exact pixels, RT/helper/empty "
                         "scopes, alpha/depth/stencil, scale2 logical counts, ordered async publication\n");
}
} // namespace DarkRecomp::MetalCoalescedQueryRegression

inline void runMetalCoalescedQueryTests() {
    DarkRecomp::MetalCoalescedQueryRegression::run();
}
