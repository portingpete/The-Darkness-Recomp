#pragma once
#include "metal_unused_depth_tests.h"
#include "renderer/metal/vertex_prefix_test_access.h"
#include "renderer/metal/vertex_constant_arena_test_access.h"
#include "runtime/native/frame_integrity.h"
#include <bit>
#include <cstring>
#include <limits>
#include <string>

namespace DarkRecomp::MetalVertexPrefixRegression {
using namespace Native;
using Access = MetalVertexPrefixTestAccess;
using Arena = MetalVertexConstantArenaTestAccess;
namespace U = MetalUnusedDepthRegression;
inline void require(bool ok, const char *why) { if (!ok) throw std::runtime_error(why); }
struct Environment {
    const char *key;
    bool existed;
    std::string value;
    Environment(const char *name, const char *replacement)
        : key(name), existed(std::getenv(name) != nullptr), value(existed ? std::getenv(name) : "") {
        require(!setenv(name, replacement, 1), "Prefix fixture environment");
    }
    ~Environment() { if (existed) setenv(key, value.c_str(), 1); else unsetenv(key); }
};
struct Pair {
    NSView *view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 16, 16)];
    std::unique_ptr<EnginePreviewMetal> full, prefix;
    explicit Pair(unsigned scale = 1) {
        Environment prefix128("DARK_METAL_VERTEX_PREFIX128","0"); // This pair explicitly controls64 versus full256.
        { Environment policy("DARK_METAL_VERTEX_PREFIX64", "0");
          full = std::make_unique<EnginePreviewMetal>((__bridge void *)view, 16 * scale, 16 * scale, scale); }
        { Environment policy("DARK_METAL_VERTEX_PREFIX64", "1");
          prefix = std::make_unique<EnginePreviewMetal>((__bridge void *)view, 16 * scale, 16 * scale, scale); }
    }
    void wait() { full->submitToGpu(); prefix->submitToGpu(); full->waitForGpu(); prefix->waitForGpu(); }
};
inline WorldDraw base() {
    auto draw = U::draw({.25f, .5f, .75f, 1}, .25f);
    draw.options.modes.fill(4);
    for (unsigned stage = 0; stage != 8; ++stage) draw.options.coordinates[stage] = uint8_t(stage);
    for (unsigned row = 0; row != 256; ++row)
        draw.constants.vectors[row] = {.125f + float(row % 7) / 16, .25f, .5f, 1};
    for (unsigned row = 0; row != 4; ++row) {
        draw.constants.vectors[row] = {};
        draw.constants.vectors[row][row] = 1;
    }
    draw.constants.vectors[4] = {1, 0, 0, 0};
    draw.constants.vectors[5] = {0, 1, 0, 0};
    draw.constants.vectors[7] = {};
    draw.constants.vectors[8] = {0, 1, .5f, 3};
    draw.constants.references[0] = {80, 16, 12, 0};
    draw.constants.vectors[12] = {.25f, .5f, .75f, 1};
    draw.constants.vectors[16] = {.5f, .75f, 1, 1};
    draw.constants.vectors[17] = {.125f, -.125f, 0, 0};
    draw.constants.vectors[20] = {.5f, .75f, 1, 1};
    draw.constants.vectors[21] = {.125f, 0, .125f, 0};
    for (unsigned row = 0; row != 4; ++row) {
        draw.constants.vectors[24 + row] = {};
        draw.constants.vectors[24 + row][row] = 1;
    }
    for (unsigned stage = 0; stage != 8; ++stage)
        draw.constants.references[stage + 1] = {20, 24, 28, 0};
    for (unsigned joint = 0; joint != 10; ++joint)
        for (unsigned row = 0; row != 3; ++row) {
            draw.constants.vectors[80 + joint * 3 + row] = {};
            draw.constants.vectors[80 + joint * 3 + row][row] = 1;
        }
    return draw;
}
inline std::vector<WorldVertex> inputs(unsigned weights = 0) {
    std::vector<WorldVertex> result(6);
    const EngineVector positions[]{{-.5f,-.5f,.25f,1}, {-.5f,.5f,.5f,1}, {.5f,.5f,.75f,1},
                                   {-.5f,-.5f,.25f,1}, {.5f,.5f,.75f,1}, {.5f,-.5f,.5f,1}};
    for (unsigned v = 0; v != result.size(); ++v) {
        auto &input = result[v];
        input.position = positions[v];
        input.normal = {0, 0, 1, 0};
        input.color = {.5f, .25f, 1, 1};
        for (unsigned stage = 0; stage != 8; ++stage)
            input.tex[stage] = {.125f * float(stage + 1), .25f, .5f, 1};
        input.indices = input.indices2 = {0, 1, 2, 3};
        for (unsigned influence = 0; influence != weights; ++influence)
            (influence < 4 ? input.weights : input.weights2)[influence % 4] = 1.0f / weights;
    }
    return result;
}
enum class Oracle { none, identity, color, position, tangent, matrix, bump, lightField };
struct Case { std::string name; WorldDraw draw; unsigned bytes = 1024; Oracle oracle = Oracle::none; };
inline std::vector<Case> cases() {
    std::vector<Case> result;
    auto add = [&](const char *name, WorldDraw draw, unsigned bytes = 1024, Oracle oracle = Oracle::none) {
        result.push_back({name, std::move(draw), bytes, oracle});
    };
    auto d = base(); add("unconditional-color", d, 1024, Oracle::identity);
    d.constants.references[0][2] = 63; d.constants.vectors[63] = {.5f,.25f,.75f,1};
    add("color63", d, 1024, Oracle::color);
    d.options.vertexColor = true; add("vertex-color63", d, 1024, Oracle::color);
    d.options.vertexColor = false;
    d.constants.references[0][2] = 64; d.constants.vectors[64] = {1,.5f,.25f,1};
    add("color64-full", d, 4096, Oracle::color);
    d = base(); d.depthRange = {.125f,.875f,0,0}; add("native-depth-range", d);
    d = base(); d.options.positionConversion = true; d.constants.references[0][1] = 62;
    d.constants.vectors[62] = {.5f,.75f,1,1}; d.constants.vectors[63] = {.125f,-.125f,0,0};
    add("position62-plus1", d, 1024, Oracle::position);
    d.constants.references[0][1] = 63;
    d.constants.vectors[63] = {.5f,.75f,1,1}; d.constants.vectors[64] = {.125f,-.125f,0,0};
    add("position63-plus1-full", d, 4096, Oracle::position);
    d = base(); d.options.tangents = true;
    d.options.conversions[2] = d.options.conversions[3] = true;
    d.options.modes[4] = 23; d.options.modes[5] = 24; // Global tangent work, while stages2/3 remain mode4.
    d.constants.references[3][0] = d.constants.references[4][0] = 62;
    d.constants.vectors[62] = {.5f,.75f,1,1}; d.constants.vectors[63] = {.125f,0,.125f,0};
    add("global-tangents-mode4-62-plus1", d, 1024, Oracle::tangent);
    d.constants.references[3][0] = 63;
    d.constants.vectors[63] = {.5f,.75f,1,1}; d.constants.vectors[64] = {.125f,0,.125f,0};
    add("global-tangents-mode4-63-plus1-full", d, 4096, Oracle::tangent);
    d = base(); d.options.modes[0] = 7; d.options.conversions[0] = true;
    d.constants.references[1][2] = 63; d.constants.vectors[63] = {0,0,0,2};
    add("mode7-position-displacement", d);
    d = base(); d.options.normal = d.options.tangents = true; d.options.modes[1] = 18;
    d.constants.references[2][2] = 56;
    for (unsigned row = 0; row != 3; ++row) {
        d.constants.vectors[56 + row] = {}; d.constants.vectors[56 + row][row] = 1;
    }
    d.constants.vectors[59] = {1,1,1,1}; d.constants.vectors[63] = {2,3,4,1};
    add("mode18-stage1-56-plus7", d, 1024, Oracle::bump);
    d.constants.references[2][2] = 57;
    for (unsigned row = 0; row != 3; ++row) {
        d.constants.vectors[57 + row] = {}; d.constants.vectors[57 + row][row] = 1;
    }
    d.constants.vectors[60] = {1,1,1,1}; d.constants.vectors[64] = {3,4,5,1};
    add("mode18-stage1-57-plus7-full", d, 4096, Oracle::bump);
    d = base(); d.options.normal = true; d.options.modes[5] = 17;
    d.constants.references[6][2] = 58; d.constants.vectors[63] = {.125f,.25f,.375f,1};
    add("LightField-stage5-58-plus5", d, 1024, Oracle::lightField);
    d.constants.references[6][2] = 59; d.constants.vectors[64] = {.25f,.375f,.5f,1};
    add("LightField-stage5-59-plus5-full", d, 4096, Oracle::lightField);
    d = base(); d.options.modes[0] = 0; d.options.matrices[0] = true;
    d.constants.references[1][1] = 60;
    for (unsigned row = 0; row != 4; ++row) {
        d.constants.vectors[60 + row] = {}; d.constants.vectors[60 + row][row] = 1;
    }
    add("matrix60-plus3", d, 1024, Oracle::matrix);
    d.constants.references[1][1] = 61;
    for (unsigned row = 0; row != 4; ++row) {
        d.constants.vectors[61 + row] = {}; d.constants.vectors[61 + row][row] = 1;
    }
    add("matrix61-plus3-full", d, 4096, Oracle::matrix);
    d = base(); d.options.normal = d.options.tangents = d.options.normalizeNormal = d.options.vertexColor = true;
    d.options.modes = {0,1,8,9,16,17,20,0};
    d.options.matrices[0] = d.options.conversions[0] = true;
    add("supported-mixed-linear-distance-constant-tslv", d);
    d = base(); d.options.normal = d.options.tangents = true; d.options.modes = {13,10,4,11,23,24,4,4};
    add("environment-wspos-water-basis", d);
    d = base(); d.options.normal = d.options.tangents = true; d.options.modes[0] = 22;
    d.options.conversions[0] = true;
    d.constants.vectors[28] = {2,3,4,1}; // Nonzero normal denominator for every authored probe vertex.
    add("depthoffset", d);
    d = base(); d.options.normal = d.options.tangents = true; d.options.modes[5] = 18;
    add("mode18-stage5", d);
    for (unsigned weights : {1u,4u,8u}) {
        d = base(); d.options.weights = weights; d.options.normal = true;
        add(("skinning" + std::to_string(weights) + "-full").c_str(), d, 4096);
    }
    return result;
}
inline const uint32_t *words(const Access::Capture &c) {
    require(c.bytes && c.bytes.contents && c.wordsPerVertex == 40 &&
            c.bytes.length >= c.vertices * 40 * sizeof(uint32_t), "Raw vertex prefix capture shape");
    return static_cast<const uint32_t *>(c.bytes.contents);
}
inline void word(uint32_t actual, float expected, const std::string &name) {
    if (actual != std::bit_cast<uint32_t>(expected)) {
        std::fprintf(stderr, "[MetalVertexPrefix] %s got=%08x expected=%08x\n", name.c_str(),
                     actual, std::bit_cast<uint32_t>(expected));
        throw std::runtime_error("Independent vertex prefix numeric witness");
    }
}
inline void oracle(const Case &c, const std::vector<WorldVertex> &input, const Access::Capture &capture) {
    const auto *actual = words(capture);
    for (size_t v = 0; v != input.size(); ++v) {
        const auto *out = actual + v * 40;
        if (c.oracle == Oracle::identity || c.oracle == Oracle::color)
            for (unsigned lane = 0; lane != 4; ++lane) word(out[lane], input[v].position[lane], c.name);
        if (c.oracle == Oracle::identity || c.oracle == Oracle::color)
            for (unsigned lane = 0; lane != 4; ++lane) {
                auto color = c.draw.constants.vectors[c.draw.constants.references[0][2]][lane];
                if (c.draw.options.vertexColor) color *= input[v].color[lane];
                word(out[36 + lane], color, c.name);
            }
        if (c.oracle == Oracle::position)
            for (unsigned lane = 0; lane != 4; ++lane) {
                const auto row = c.draw.constants.references[0][1];
                word(out[lane], input[v].position[lane] * c.draw.constants.vectors[row][lane] +
                               c.draw.constants.vectors[row + 1][lane], c.name);
            }
        if (c.oracle == Oracle::matrix)
            for (unsigned lane = 0; lane != 4; ++lane) word(out[4 + lane], input[v].tex[0][lane], c.name);
        if (c.oracle == Oracle::tangent)
            for (unsigned stage : {4u,5u})
                for (unsigned lane = 0; lane != 4; ++lane) {
                    const unsigned coordinate = stage == 4 ? 2 : 3;
                    const auto row = c.draw.constants.references[coordinate + 1][0];
                    word(out[4 + stage * 4 + lane], input[v].tex[coordinate][lane] *
                         c.draw.constants.vectors[row][lane] + c.draw.constants.vectors[row + 1][lane], c.name);
                }
        if (c.oracle == Oracle::bump) {
            const auto row = c.draw.constants.references[2][2];
            for (unsigned axis = 0; axis != 3; ++axis)
                word(out[4 + (1 + axis) * 4 + 3], c.draw.constants.vectors[row + 7][axis] -
                     input[v].position[axis], c.name);
        }
        if (c.oracle == Oracle::lightField) {
            const auto row = c.draw.constants.references[6][2];
            for (unsigned lane = 0; lane != 3; ++lane)
                word(out[4 + 5 * 4 + lane], 2 * c.draw.constants.vectors[row + 5][lane], c.name);
            word(out[4 + 5 * 4 + 3], 1, c.name);
        }
    }
}
inline void rawPrograms() {
    Pair pair;
    const auto all = cases();
    std::vector<Access::Capture> full, prefix;
    for (const auto &c : all) {
        const auto input = inputs(c.draw.options.weights);
        full.push_back(Access::probe(*pair.full, c.draw, input));
        prefix.push_back(Access::probe(*pair.prefix, c.draw, input));
        require(full.back().bankBytes == 4096 && prefix.back().bankBytes == c.bytes,
                ("Real reflected bank length/proof selection: " + c.name).c_str());
    }
    // Both clip paths use the same prefix/full projection; clip2 includes its
    // three-corner work. These are additional variants of the same valid bank.
    for (unsigned clip : {1u,2u}) {
        auto d = base(); d.clipPlanes.control = clip == 1 ? 1 : 0x20001;
        d.clipPlanes.planes[0] = {1,0,0,0};
        full.push_back(Access::probe(*pair.full, d, inputs(), clip));
        prefix.push_back(Access::probe(*pair.prefix, d, inputs(), clip));
        require(full.back().bankBytes == 4096 && prefix.back().bankBytes == 1024, "Clipped prefix reflection");
    }
    pair.wait();
    for (size_t n = 0; n != full.size(); ++n) {
        const auto bytes = full[n].vertices * 40 * sizeof(uint32_t);
        require(full[n].vertices == 6 && prefix[n].vertices == 6 &&
                !std::memcmp(words(full[n]), words(prefix[n]), bytes),
                n < all.size() ? ("Full/prefix vertex raw-bit mismatch: " + all[n].name).c_str()
                               : "Full/prefix clipped raw-bit mismatch");
        if (n < all.size()) oracle(all[n], inputs(all[n].draw.options.weights), prefix[n]);
    }
    // Invalid selectors are only classified: full-bank fallback cannot make
    // UINT32_MAX or an out-of-range vertex input a safe GPU access.
    for (unsigned variant = 0; variant != 7; ++variant) {
        auto d = base();
        if (variant == 0) d.constants.references[0][2] = UINT32_MAX;
        if (variant == 1) { d.options.positionConversion = true; d.constants.references[0][1] = UINT32_MAX; }
        if (variant == 2) d.options.coordinates[0] = 8;
        if (variant == 3) d.options.modes[0] = 255;
        if (variant == 4) d.options.modes[0] = 17; // Unsupported stage, not a guessed program.
        if (variant == 5) { d.options.modes[1] = 18; d.constants.references[2][2] = UINT32_MAX - 6; }
        if (variant == 6) { d.options.modes[5] = 17; d.constants.references[6][2] = UINT32_MAX - 4; }
        require(Access::bankBytes(*pair.prefix, d) == 4096, "Unknown/overflow prefix must use full bank");
    }
    std::vector<MetalFrameTimings> timings;
    pair.prefix->takeCompletedTimings(timings);
    require(timings.empty(), "Raw vertex probe cannot invent logical frame/proof IDs");
}
inline void rawCacheBits() {
    Pair pair;
    auto d = base(); d.constants.references[0][2] = 63;
    std::vector<Access::Capture> full, prefix;
    std::vector<std::array<uint32_t,4>> colors;
    auto add = [&](std::array<uint32_t,4> bits, unsigned row = 63) {
        std::memcpy(d.constants.vectors[row].data(), bits.data(), sizeof(bits));
        d.constants.references[0][2] = row;
        full.push_back(Access::probe(*pair.full,d,inputs()));
        prefix.push_back(Access::probe(*pair.prefix,d,inputs()));
        colors.push_back(bits);
        require(full.back().bankBytes == 4096 && prefix.back().bankBytes == (row == 63 ? 1024u : 4096u),
                "Raw prefix cache must retain actual reflected binding length");
    };
    // MOV-only varying bits cannot affect raster position. Payload-only
    // changes catch numerical equality masquerading as byte equality.
    std::array<uint32_t,4> bits{0x00000000u,0x3e800000u,0x3f000000u,0x3f800000u};
    add(bits);
    bits[0] = 0x80000000u; add(bits);
    bits[1] = 0x7fc12345u; add(bits); add(bits);
    bits[1] = 0x7fc12346u; add(bits);
    bits[3] = 0x3e800000u; add(bits); // Only high byte of vector63.w/byte1023 changes.
    const auto beforeFull = pair.prefix->vertexPrefixInfo();
    require(beforeFull.compactUploads == 5 && beforeFull.compactHits == 1,
            "Compact bitwise cache must upload signedzero/payload/tailbyte changes and hit identical NaNs");
    add({0x3f800000u,0x3e800000u,0x3f000000u,0x3f800000u},64);
    // Same first1024 bytes as both preceding bindings. Length must be part
    // of slot0 cache validity even when every compared prefix byte matches.
    add(bits); add(bits);
    const auto final = pair.prefix->vertexPrefixInfo();
    require(final.compactUploads == 6 && final.compactHits == 2 && final.fullUploads == 1,
            "Same encoder compact/full/compact must rebind each width and preserve exact repeat hits");
    pair.wait();
    for (size_t n = 0; n != full.size(); ++n) {
        require(!std::memcmp(words(full[n]),words(prefix[n]),6 * 40 * sizeof(uint32_t)),
                "Raw bit-only compact cache changed any original vertex output");
        for (unsigned vertex = 0; vertex != 6; ++vertex)
            for (unsigned lane = 0; lane != 4; ++lane)
                require(words(prefix[n])[vertex * 40 + 36 + lane] == colors[n][lane],
                        "Compact MOV-only color lost signedzero/NaN payload/finalbyte bits");
    }
}
struct Collection {
    Collection() { require(!integrityCollectionEpoch(), "Prefix collection isolation"); setFrameIntegrityCollectionEnabled(true); }
    ~Collection() { setFrameIntegrityCollectionEnabled(false); }
};
struct Release {
    id<MTLSharedEvent> event;
    ~Release() { signal(); }
    void signal() noexcept { if (event) event.signaledValue = 1; }
};
inline bool sameProof(const FrameIntegrityProof &a, const FrameIntegrityProof &b) {
    return a.epoch == b.epoch && a.frameId == b.frameId && a.known == b.known && a.sealed == b.sealed &&
           a.cancelled == b.cancelled && a.reasons == b.reasons && a.counts.attempted == b.counts.attempted &&
           a.counts.accepted == b.counts.accepted && a.counts.safeEmpty == b.counts.safeEmpty &&
           a.counts.fallback == b.counts.fallback && a.counts.rejected == b.counts.rejected &&
           a.counts.unknown == b.counts.unknown && a.counts.outstanding == b.counts.outstanding;
}
struct WorldResult {
    Arena::ColorCapture pixels;
    std::shared_ptr<WorldQueryResult> covered, rejected;
};
inline WorldResult worldFrame(EnginePreviewMetal &renderer, unsigned frame) {
    FrameIntegrityAccumulator source; source.begin(integrityCollectionEpoch(), frame);
    auto q = std::make_shared<WorldQuery>(); q->result = std::make_shared<WorldQueryResult>();
    SimpleMesh begin, end; begin.worldQuery = end.worldQuery = q; begin.worldQueryBegin = true;
    auto draw = [&](unsigned color, unsigned row, unsigned x0, unsigned y0, unsigned x1, unsigned y1) {
        EngineVector rgba{}; rgba[(color + frame - 1) % 3] = rgba[3] = 1;
        auto d = U::probe(rgba, .25f, 3);
        d.options.modes.fill(4);
        d.constants.references[0][2] = row; d.constants.vectors[row] = rgba;
        U::scissor(d, x0,y0,x1,y1);
        return d;
    };
    auto red = draw(0,63,0,0,8,16), green = draw(1,64,8,0,16,16), blue = draw(2,63,0,8,16,16);
    std::vector<SimpleMesh> first{U::clear(16,.25f,3), begin, U::command(red)};
    for (const auto &m : first) { (void)m; source.record(FrameIntegrityOutcome::accepted); }
    PreviewFramePart part; part.first = true; part.last = false; part.integrity = source.part(0,false);
    renderer.render(first, part);
    U::Batch last; last.commands = {U::command(green), U::command(blue), end};
    auto wrongDepth = U::probe({1,1,1,1}, .5f, 3), wrongStencil = U::probe({1,1,1,1}, .25f, 4);
    U::query(last, {wrongDepth,wrongStencil}, 0);
    U::present(last);
    for (const auto &m : last.commands) { (void)m; source.record(FrameIntegrityOutcome::accepted); }
    part.first = false; part.last = true; part.integrity = source.part(1,true);
    renderer.render(last.commands, part);
    // Later caller storage changes must not alter the already-bound bytes.
    red.constants.vectors[63].fill(9); green.constants.vectors[64].fill(7); blue.constants.vectors[63].fill(5);
    WorldResult result{Arena::captureTarget(renderer),q->result,last.queries.front().result};
    renderer.submitToGpu();
    return result;
}
inline void world(unsigned scale) {
    Collection collection;
    Pair pair(scale);
    // Guards are destroyed before the renderer pair on every failure path.
    Release full{Arena::makeEvent(*pair.full)}, prefix{Arena::makeEvent(*pair.prefix)};
    require(full.event && prefix.event, "Prefix held-command shared events");
    Arena::holdCommand(*pair.full, full.event, 1); Arena::holdCommand(*pair.prefix, prefix.event, 1);
    std::vector<WorldResult> expected, actual;
    for (unsigned frame = 1; frame != 4; ++frame) {
        expected.push_back(worldFrame(*pair.full, frame));
        actual.push_back(worldFrame(*pair.prefix, frame));
    }
    const auto off = pair.full->vertexPrefixInfo(), on = pair.prefix->vertexPrefixInfo();
    require(!off.requested && on.requested && on.appliedDraws >= 6 && on.fullCalls >= 3 &&
            on.compactUploads && on.fullUploads,
            "Actual world draw path must apply both reflected bank widths, independently of raw probes");
    full.signal(); prefix.signal();
    pair.full->waitForGpu(); pair.prefix->waitForGpu();
    std::vector<MetalFrameTimings> a,b;
    pair.full->takeCompletedTimings(a); pair.prefix->takeCompletedTimings(b);
    require(a.size() == 3 && b.size() == 3, "Prefix three ordered actual GPU completions");
    for (unsigned frame = 0; frame != 3; ++frame) {
        require(a[frame].completedFrameId == frame + 1 && b[frame].completedFrameId == frame + 1 &&
                a[frame].gpuSucceeded && b[frame].gpuSucceeded && a[frame].completedIntegrity.complete() &&
                b[frame].completedIntegrity.complete() && sameProof(a[frame].completedIntegrity,b[frame].completedIntegrity),
                "Prefix partial-frame source/encode/GPU identity/completeness changed");
        require(expected[frame].covered->samples.load() == 384 && actual[frame].covered->samples.load() == 384 &&
                !expected[frame].rejected->samples.load() && !actual[frame].rejected->samples.load(),
                "Prefix mixed64/256/64 must preserve logical query samples and exact depth/stencil");
        for (unsigned y = 0; y != 16 * scale; ++y)
            for (unsigned x = 0; x != 16 * scale; ++x) {
                const unsigned color = ((y / scale >= 8 ? 2 : x / scale < 8 ? 0 : 1) + frame) % 3;
                for (unsigned side = 0; side != 2; ++side) {
                    const auto &capture = side ? actual[frame].pixels : expected[frame].pixels;
                    const auto *pixel = static_cast<const uint8_t *>(capture.bytes.contents) + y * capture.rowBytes + x * 4;
                    for (unsigned lane = 0; lane != 4; ++lane)
                        require(pixel[lane] == ((lane == color || lane == 3) ? 255 : 0),
                                "Prefix held per-command raw color differs from independent region oracle");
                }
            }
    }
    require(pair.full->resizeRenderTarget(32,32,scale) && pair.prefix->resizeRenderTarget(32,32,scale),
            "Prefix target resize after held retirement");
    auto d = base();
    const auto c = Access::probe(*pair.prefix,d,inputs());
    pair.prefix->submitToGpu(); pair.prefix->waitForGpu();
    require(c.bankBytes == 1024, "Prefix program/binding selection survives resize");
    oracle({"post-resize",d,1024,Oracle::identity},inputs(),c);
}
inline void run() {
    Environment arena("DARK_METAL_VERTEX_CONSTANT_ARENA","0");
    Environment cache("DARK_METAL_VERTEX_CONSTANT_ARENA_CACHE","0");
    rawPrograms();
    rawCacheBits();
    world(1); world(2);
    std::puts("[MetalVertexPrefix] PASS raw production outputs, boundary/fallback families, mixed partial/held proofs.");
}
} // namespace DarkRecomp::MetalVertexPrefixRegression
inline void runMetalVertexPrefixTests() { DarkRecomp::MetalVertexPrefixRegression::run(); }
