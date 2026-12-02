#include "metal_alpha_specialization_tests.h"
#include "metal_adjacent_clear_tests.h"
#include "metal_calibration_load_tests.h"
#include "metal_color_lut_tests.h"
#include "metal_coalesced_queries_tests.h"
#include "metal_depth_vertex_tests.h"
#include "metal_display_fetch_tests.h"
#include "metal_display_precision_tests.h"
#include "metal_frame_integrity_tests.h"
#include "metal_inactive_helper_bind_tests.h"
#include "metal_in_encoder_stencil_tests.h"
#include "metal_in_encoder_partial_stencil_tests.h"
#include "metal_logical_bloom_dirty_tests.h"
#include "metal_native_bc_tests.h"
#include "metal_native_display_mrt_tests.h"
#include "metal_optimized_texture_tests.h"
#include "metal_original10_mrt_tests.h"
#include "metal_presentation_layout_tests.h"
#include "metal_present_blit_tests.h"
#include "metal_present_lineage_tests.h"
#include "metal_preclear_stencil_tests.h"
#include "metal_retained_depth_color_tests.h"
#include "metal_shadow_pcf_tests.h"
#include "metal_state_lookup_tests.h"
#include "metal_unused_depth_tests.h"
#include "metal_vertex_prefix_tests.h"
#include "metal_vertex_prefix128_tests.h"
#include "renderer/engine/display_gamma.h"
#include "renderer/engine/world_mesh.h"
#include "renderer/metal/engine_preview_metal.h"
#import <AppKit/AppKit.h>
#include <bit>
#include <cstdio>
#include <cstring>
#include <stdexcept>
using namespace DarkRecomp;
using namespace DarkRecomp::Native;
namespace {
void require(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}
void put(uint8_t *bytes, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i)
        bytes[i] = uint8_t(value >> (24 - i * 8));
}
std::shared_ptr<StoredGeometry> quad() {
    auto g = std::make_shared<StoredGeometry>();
    g->vertexCount = 4;
    g->stride = 16;
    g->formats[0] = 4;
    g->vertices.resize(64);
    g->indices = {0, 1, 2, 2, 1, 3};
    const float positions[4][4]{{-1, -1, .5f, 1}, {-1, 1, .5f, 1}, {1, -1, .5f, 1}, {1, 1, .5f, 1}};
    for (unsigned v = 0; v < 4; ++v)
        for (unsigned lane = 0; lane < 4; ++lane)
            put(g->vertices.data() + v * 16 + lane * 4, std::bit_cast<uint32_t>(positions[v][lane]));
    return g;
}
SimpleMesh clear(EngineVector color, bool depth = false) {
    SimpleMesh mesh;
    auto c = std::make_shared<WorldClear>();
    c->targets[0] = 1;
    c->targets[4] = depth ? 3 : 0;
    c->viewport = {0, 0, 64, 64};
    c->flags = depth ? 49 : 1;
    c->color = color;
    c->depth = 0;
    mesh.worldClear = c;
    return mesh;
}
WorldDraw draw(const std::shared_ptr<StoredGeometry> &geometry, EngineVector color) {
    WorldDraw result;
    result.geometry = {geometry, geometry, 0, 6};
    result.targets[0] = 1;
    result.viewport = {0, 0, 64, 64};
    result.material = WorldMaterial::fixed;
    result.fragmentName = "MRenderXenon_Attrib_TexEnvMode00";
    for (unsigned row = 0; row < 4; ++row)
        result.constants.vectors[row][row] = 1;
    result.constants.references[0][2] = 10;
    result.constants.vectors[10] = color;
    put(result.attributes.data() + 92, 0x1100000);
    result.attributes[97] = 8;
    return result;
}
void appendPresent(std::vector<SimpleMesh> &commands) {
    auto r = std::make_shared<WorldResolve>();
    r->targets[0] = 1;
    r->viewport = {0, 0, 64, 64};
    r->rectangle = {0, 0, 64, 64};
    r->destination = {2, 4096, 64, 64, 6, 0};
    SimpleMesh resolve;
    resolve.worldResolve = r;
    commands.push_back(resolve);
    SimpleMesh present;
    present.worldPresent = std::make_shared<WorldTexture>(r->destination);
    commands.push_back(present);
}
void expectPixel(EnginePreviewMetal &renderer, unsigned x, unsigned y, uint32_t expected, const char *cause) {
    const auto value = renderer.readPixel(x, y);
    if (value != expected) {
        std::fprintf(stderr, "%s pixel%u,%u got=%08x expected=%08x\n", cause, x, y, value, expected);
        throw std::runtime_error(cause);
    }
}
} // namespace
int main(int argc, const char **argv) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        NSView *view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 64, 64)];
        try {
            if (argc == 2 && std::strcmp(argv[1], "--in-encoder-partial-stencil-only") == 0) {
                id<MTLDevice> device = MTLCreateSystemDefaultDevice();
                if (!device || ![device.name isEqualToString:@"Apple M4"] || ![device supportsFamily:MTLGPUFamilyApple9]) {
                    std::fprintf(stderr, "[MetalInEncoderPartialStencil] SKIP: M4/Apple9 required\n");
                    return 77;
                }
                runMetalInEncoderPartialStencilTests();
                return 0;
            }
            if (argc == 2 && std::strcmp(argv[1], "--in-encoder-stencil-only") == 0) {
                id<MTLDevice> device = MTLCreateSystemDefaultDevice();
                if (!device || ![device.name isEqualToString:@"Apple M4"] || ![device supportsFamily:MTLGPUFamilyApple9]) {
                    std::fprintf(stderr, "[MetalInEncoderStencil] SKIP: M4/Apple9 required\n");
                    return 77;
                }
                runMetalInEncoderStencilTests();
                return 0;
            }
            if (argc == 2 && std::strcmp(argv[1], "--present-lineage-only") == 0) {
                id<MTLDevice> device = MTLCreateSystemDefaultDevice();
                if (!device || ![device.name isEqualToString:@"Apple M4"] || ![device supportsFamily:MTLGPUFamilyApple9]) {
                    std::fprintf(stderr, "[MetalPresentLineage] SKIP: joint stencil witness requires M4/Apple9\n");
                    return 77;
                }
                runMetalPresentLineageTests();
                return 0;
            }
            if (argc == 2 && std::strcmp(argv[1], "--original10-mrt-only") == 0) {
                id<MTLDevice> device = MTLCreateSystemDefaultDevice();
                if (!device || ![device.name isEqualToString:@"Apple M4"] || ![device supportsFamily:MTLGPUFamilyApple9]) {
                    std::fprintf(stderr, "[MetalOriginal10Mrt] SKIP: M4/Apple9 required\n");
                    return 77;
                }
                runMetalOriginal10MrtTests();
                return 0;
            }
            if (argc == 2 && std::strcmp(argv[1], "--inactive-helper-binds-only") == 0) {
                runMetalInactiveHelperBindTests();
                return 0;
            }
            if (argc == 2 && std::strcmp(argv[1], "--preclear-stencil-only") == 0) {
                id<MTLDevice> device = MTLCreateSystemDefaultDevice();
                if (!device || ![device.name hasPrefix:@"Apple M4"] || ![device supportsFamily:MTLGPUFamilyApple9]) {
                    std::fprintf(stderr, "[MetalPreclearStencil] SKIP: M4/Apple9 required\n");
                    return 77;
                }
                runMetalPreclearStencilTests();
                return 0;
            }
            if (argc == 2 && std::strcmp(argv[1], "--display-fetch-only") == 0) {
                id<MTLDevice> device = MTLCreateSystemDefaultDevice();
                if (!device || ![device.name hasPrefix:@"Apple M4"] ||
                    ![device supportsFamily:MTLGPUFamilyApple9] || !device.rasterOrderGroupsSupported) {
                    std::fprintf(stderr, "[MetalDisplayFetch] SKIP: M4/Apple9/raster-order-groups required\n");
                    return 77;
                }
                runMetalDisplayFetchTests();
                return 0;
            }
            if (argc != 1)
                throw std::runtime_error("Unknown MetalWorldTests arguments");
            EnginePreviewMetal renderer((__bridge void *)view, 64, 64, 1);
            std::vector<SimpleMesh> commands{clear({1, 0, 0, 1})};
            appendPresent(commands);
            renderer.render(commands);
            expectPixel(renderer, 16, 32, 0xff0000ff, "retained color clear/resolve/present");
            auto partial = std::make_shared<WorldClear>(*commands[0].worldClear);
            partial->color = {0, 0, 1, 1};
            partial->rectangle = std::array<int32_t, 4>{0, 0, 32, 64};
            SimpleMesh p;
            p.worldClear = partial;
            commands = {p};
            appendPresent(commands);
            renderer.render(commands);
            expectPixel(renderer, 16, 32, 0xffff0000, "partial color clear");
            expectPixel(renderer, 48, 32, 0xff0000ff, "partial clear retains other pixels");
            std::vector<MetalFrameTimings> timings;
            renderer.takeCompletedTimings(timings);
            require(timings.size() == 2 && timings[0].completedFrameId == 1 &&
                        timings[1].completedFrameId == 2,
                    "unique GPU completion IDs match fully rendered frames");
            require(timings[0].gpuMilliseconds > 0 && timings[1].gpuMilliseconds > 0,
                    "completed GPU timing comes from actual Metal execution");
            renderer.takeCompletedTimings(timings);
            require(timings.empty(), "readback of completed frame must not duplicate GPU retirement");
            const auto geometry = quad();
            auto original = draw(geometry, {1, 0, 0, 1});
            SimpleMesh m;
            m.world = std::make_shared<WorldDraw>(original);
            commands = {clear({0, 0, 0, 1}), m};
            appendPresent(commands);
            renderer.render(commands);
            expectPixel(renderer, 16, 32, 0xff0000ff, "original vertex/material translation");
            // Original alpha-to-coverage also matters at one sample: alpha0
            // must not write color/depth, and alpha1 must retain full coverage.
            auto coverage = original;
            put(coverage.attributes.data() + 92, 0x1100001);
            coverage.attributes[97] = 1;
            for (float alpha : {0.0f, 1.0f}) {
                coverage.constants.vectors[10][3] = alpha;
                m.world = std::make_shared<WorldDraw>(coverage);
                commands = {clear({0, 0, 0, 1}), m};
                appendPresent(commands);
                renderer.render(commands);
                expectPixel(renderer, 32, 32, alpha == 0 ? 0xff000000 : 0xff0000ff,
                            "single-sample alpha-to-coverage endpoints");
            }
            auto textured = draw(geometry, {1, 1, 1, 1});
            textured.fragmentName = "MRenderXenon_Attrib_TexEnvMode01";
            auto blue = std::make_shared<ColorImage>();
            blue->width = blue->height = 2;
            blue->pixels = {0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 255, 255};
            textured.textures[0] = blue;
            textured.textureObjects[0] = {11, 12, 2, 2, 6, 0};
            m.world = std::make_shared<WorldDraw>(textured);
            commands = {clear({0, 0, 0, 1}), m};
            appendPresent(commands);
            renderer.render(commands);
            expectPixel(renderer, 32, 32, 0xffff0000, "original material texture/mip upload/sampling");
            // Keep one encoder alive while shaders, constants, textures and
            // scissors change, then restore prior bindings. Cache hits must
            // preserve exactly the same original material output.
            auto green = std::make_shared<ColorImage>(*blue);
            for (size_t pixel = 0; pixel < green->pixels.size(); pixel += 4) {
                green->pixels[pixel + 1] = 255;
                green->pixels[pixel + 2] = 0;
            }
            commands = {clear({0, 0, 0, 1})};
            for (unsigned strip = 0; strip < 4; ++strip) {
                auto d = strip ? textured : original;
                put(d.attributes.data() + 92, 0x1100020);
                put(d.attributes.data() + 112, strip * 16);
                put(d.attributes.data() + 116, (64u << 16) | ((strip + 1) * 16));
                if (strip == 2) {
                    d.textures[0] = green;
                    d.textureObjects[0].object = 111;
                }
                SimpleMesh command;
                command.world = std::make_shared<WorldDraw>(d);
                commands.push_back(command);
                commands.push_back(command);
            }
            appendPresent(commands);
            renderer.render(commands);
            expectPixel(renderer, 8, 32, 0xff0000ff, "cached bindings retain original red material");
            expectPixel(renderer, 24, 32, 0xffff0000, "cached bindings switch shader and texture");
            expectPixel(renderer, 40, 32, 0xff00ff00, "cached texture binding changes within encoder");
            expectPixel(renderer, 56, 32, 0xffff0000, "cached texture binding restores previous resource");
            textured.attributes[97] = 2;
            textured.attributes[99] = 255;
            m.world = std::make_shared<WorldDraw>(textured);
            commands = {clear({0, 0, 0, 1}), m};
            appendPresent(commands);
            renderer.render(commands);
            expectPixel(renderer, 32, 32, 0xff000000, "original material alpha-test comparison/discard");
            // The original NDSEATP flags0 source issues samples into dead
            // temporaries for slots3/4/8. Optimized executable reflection must
            // require only0/1/2, matching the Windows shader compiler.
            auto litGeometry = std::make_shared<StoredGeometry>(*geometry);
            litGeometry->stride = 32;
            litGeometry->formats[1] = 4;
            litGeometry->vertices.resize(128);
            for (unsigned vertex = 0; vertex < 4; ++vertex) {
                std::memcpy(litGeometry->vertices.data() + vertex * 32,
                            geometry->vertices.data() + vertex * 16, 16);
                const float uv[4]{1, 0, 0, 1};
                for (unsigned lane = 0; lane < 4; ++lane)
                    put(litGeometry->vertices.data() + vertex * 32 + 16 + lane * 4,
                        std::bit_cast<uint32_t>(uv[lane]));
            }
            auto lit = draw(litGeometry, {1, 1, 1, 1});
            lit.fragmentName = "XRShader_FP20_NDSEATP";
            lit.material = WorldMaterial::ndsp;
            auto onePixel = [](std::array<uint8_t, 4> rgba) {
                auto image = std::make_shared<ColorImage>();
                image->width = image->height = 1;
                image->pixels.assign(rgba.begin(), rgba.end());
                return image;
            };
            lit.textures[0] = onePixel({255, 0, 0, 255});
            lit.textures[1] = onePixel({0, 0, 0, 255});
            lit.textures[2] = onePixel({128, 128, 128, 128});
            for (unsigned slot = 0; slot < 3; ++slot)
                lit.textureObjects[slot] = {30 + slot, 40 + slot, 1, 1, 6, 0};
            lit.fragmentConstants[0] = {1, 0, 0, 1};
            lit.fragmentConstants[1] = {0, 0, 1, 0};
            lit.fragmentConstants[2] = {1, 1, 1, 1};
            lit.fragmentConstants[3] = {0, 0, 0, 1};
            m.world = std::make_shared<WorldDraw>(lit);
            commands = {clear({0, 0, 0, 1}), m};
            appendPresent(commands);
            renderer.render(commands);
            expectPixel(renderer, 32, 32, 0xff0000ff,
                        "NDSEATP optimized shader does not require dead texture slots");
            auto query = std::make_shared<WorldQuery>();
            query->result = std::make_shared<WorldQueryResult>();
            SimpleMesh beginQuery, endQuery;
            beginQuery.worldQuery = endQuery.worldQuery = query;
            beginQuery.worldQueryBegin = true;
            m.world = std::make_shared<WorldDraw>(original);
            commands = {clear({0, 0, 0, 1}), beginQuery, m, endQuery};
            appendPresent(commands);
            renderer.render(commands);
            expectPixel(renderer, 32, 32, 0xff0000ff, "visibility-query draw output");
            const auto samples = query->result->samples.load();
            if (samples != 4096) {
                std::fprintf(stderr, "Visibility count got=%llu expected4096\n", samples);
                throw std::runtime_error("native exposure histogram sample count");
            }
            // Independent encoders must retain every exposure-bin result.
            auto secondQuery = std::make_shared<WorldQuery>();
            secondQuery->result = std::make_shared<WorldQueryResult>();
            SimpleMesh beginSecond, endSecond;
            beginSecond.worldQuery = endSecond.worldQuery = secondQuery;
            beginSecond.worldQueryBegin = true;
            commands = {clear({0, 0, 0, 1}), beginQuery, m, endQuery, beginSecond, m, endSecond};
            appendPresent(commands);
            renderer.render(commands);
            expectPixel(renderer, 32, 32, 0xff0000ff, "multiple queried encoders draw output");
            require(query->result->samples.load() == 4096 && secondQuery->result->samples.load() == 4096,
                    "later queried encoder must not reset earlier exposure bin");
            // A depth resolve applies the same original exponent as color.
            auto depthClear = std::make_shared<WorldClear>(*clear({0, 0, 0, 1}, true).worldClear);
            depthClear->depth = .25f;
            SimpleMesh clearDepth;
            clearDepth.worldClear = depthClear;
            auto depthCopy = std::make_shared<WorldResolve>();
            depthCopy->targets[4] = 3;
            depthCopy->flags = 4;
            depthCopy->viewport = {0, 0, 64, 64};
            depthCopy->rectangle = {0, 0, 64, 64};
            depthCopy->destination = {91, 92, 64, 64, 23, 0};
            depthCopy->exponent = 1;
            SimpleMesh depthResolve, depthPresent;
            depthResolve.worldResolve = depthCopy;
            depthPresent.worldPresent = std::make_shared<WorldTexture>(depthCopy->destination);
            renderer.render({clearDepth, depthResolve, depthPresent});
            expectPixel(renderer, 32, 32, 0xff000080, "depth resolve exponent scales sampled depth");
            auto clipped = original;
            clipped.clipPlanes.control = 1;
            clipped.clipPlanes.planes[0] = {1, 0, 0, 0};
            m.world = std::make_shared<WorldDraw>(clipped);
            commands = {clear({0, 0, 0, 1}), m};
            appendPresent(commands);
            renderer.render(commands);
            expectPixel(renderer, 16, 32, 0xff000000, "native clip plane rejects negative half");
            expectPixel(renderer, 48, 32, 0xff0000ff, "native clip plane retains positive half");
            clipped.clipPlanes.control |= 0x20000;
            m.world = std::make_shared<WorldDraw>(clipped);
            commands = {clear({0, 0, 0, 1}), m};
            appendPresent(commands);
            renderer.render(commands);
            expectPixel(renderer, 16, 32, 0xff0000ff, "cull-only plane retains crossing triangles");
            clipped.clipPlanes.planes[0] = {1, 0, 0, -2};
            m.world = std::make_shared<WorldDraw>(clipped);
            commands = {clear({0, 0, 0, 1}), m};
            appendPresent(commands);
            renderer.render(commands);
            expectPixel(renderer, 16, 32, 0xff000000, "cull-only plane rejects outside triangles");
            expectPixel(renderer, 48, 32, 0xff000000, "cull-only plane rejects complete quad");
            auto first = original;
            first.targets[4] = 3;
            put(first.attributes.data() + 92, 0x1100006);
            first.attributes[96] = 2;
            auto second = first;
            second.constants.vectors[2][3] = -.25f;
            second.constants.vectors[10] = {0, 1, 0, 1};
            SimpleMesh a, b;
            a.world = std::make_shared<WorldDraw>(first);
            b.world = std::make_shared<WorldDraw>(second);
            commands = {clear({0, 0, 0, 1}, true), a, b};
            appendPresent(commands);
            renderer.render(commands);
            expectPixel(renderer, 32, 32, 0xff0000ff, "reversed depth test/write preserves front draw");
            // Guest targets remain1280x720 while every native world pass,
            // retained resolve and readback operates at actual2560x1440.
            require(renderer.resizeRenderTarget(2560, 1440, 2), "resize native render target to1440p");
            auto highClear = std::make_shared<WorldClear>(*clear({0, 0, 0, 1}).worldClear);
            highClear->viewport = {0, 0, 1280, 720};
            SimpleMesh highC;
            highC.worldClear = highClear;
            auto high = original;
            high.viewport = {0, 0, 1280, 720};
            SimpleMesh highDraw;
            highDraw.world = std::make_shared<WorldDraw>(high);
            commands = {highC, beginQuery, highDraw, endQuery, beginSecond, highDraw, endSecond};
            auto highResolve = std::make_shared<WorldResolve>();
            highResolve->targets[0] = 1;
            highResolve->viewport = {0, 0, 1280, 720};
            highResolve->rectangle = {0, 0, 1280, 720};
            highResolve->destination = {200, 201, 1280, 720, 6, 0};
            SimpleMesh highR, highP;
            highR.worldResolve = highResolve;
            highP.worldPresent = std::make_shared<WorldTexture>(highResolve->destination);
            commands.push_back(highR);
            commands.push_back(highP);
            renderer.render(commands);
            expectPixel(renderer, 2400, 1300, 0xff0000ff,
                        "full1440p original world raster/resolve beyond guest extent");
            require(query->result->samples.load() == 1280ull * 720 &&
                        secondQuery->result->samples.load() == 1280ull * 720,
                    "scale2 visibility counts normalize actual1440p coverage");
            // A single physical bright pixel contributes one quarter of a
            // logical texel atscale2. The original Gaussian must preserve that
            // energy and produce constant2x2 output blocks, rather than sparse
            // high-resolution taps that leave visible bloom gaps.
            require(renderer.resizeRenderTarget(16, 16, 2), "small scale2 bloom target");
            auto postGeometry = std::make_shared<StoredGeometry>(*geometry);
            postGeometry->stride = 32;
            postGeometry->formats[1] = 4;
            postGeometry->vertices.resize(128);
            const float postUv[4][4]{{0, 1, 0, 1}, {0, 0, 0, 1}, {1, 1, 0, 1}, {1, 0, 0, 1}};
            for (unsigned vertex = 0; vertex < 4; ++vertex) {
                std::memcpy(postGeometry->vertices.data() + vertex * 32,
                            geometry->vertices.data() + vertex * 16, 16);
                for (unsigned lane = 0; lane < 4; ++lane)
                    put(postGeometry->vertices.data() + vertex * 32 + 16 + lane * 4,
                        std::bit_cast<uint32_t>(postUv[vertex][lane]));
            }
            auto tinyGeometry = std::make_shared<StoredGeometry>(*geometry);
            const float tinyPositions[4][4]{
                {-1, .875f, .5f, 1}, {-1, 1, .5f, 1}, {-.875f, .875f, .5f, 1}, {-.875f, 1, .5f, 1}};
            for (unsigned vertex = 0; vertex < 4; ++vertex)
                for (unsigned lane = 0; lane < 4; ++lane)
                    put(tinyGeometry->vertices.data() + vertex * 16 + lane * 4,
                        std::bit_cast<uint32_t>(tinyPositions[vertex][lane]));
            auto tiny = draw(tinyGeometry, {1, 0, 0, 1});
            tiny.viewport = {0, 0, 8, 8};
            auto bloomInput = std::make_shared<WorldResolve>();
            bloomInput->targets[0] = 1;
            bloomInput->viewport = {0, 0, 8, 8};
            bloomInput->rectangle = {0, 0, 8, 8};
            bloomInput->destination = {300, 301, 8, 8, 26, 0};
            auto gaussian = draw(postGeometry, {1, 1, 1, 1});
            gaussian.targets[0] = 4;
            gaussian.viewport = {0, 0, 8, 8};
            gaussian.fragmentName = "XREngine_GaussClamped";
            gaussian.material = WorldMaterial::post;
            gaussian.textureObjects[0] = bloomInput->destination;
            gaussian.samplers[0].valid = gaussian.samplers[0].minLinear = gaussian.samplers[0].magLinear =
                gaussian.samplers[0].baseOnly = true;
            gaussian.samplers[0].address.fill(2);
            gaussian.fragmentConstants[1] = {1, 1, 1, 1};
            gaussian.fragmentConstants[2] = {1, 1, 1, 1};
            gaussian.fragmentConstants[4] = {1, 1, 1, 1};
            gaussian.fragmentConstants[5] = {0, 0, 0, 1};
            auto bloomOutput = std::make_shared<WorldResolve>(*bloomInput);
            bloomOutput->targets[0] = 4;
            bloomOutput->destination.object = 302;
            auto smallClear = [&](unsigned target) {
                auto c = std::make_shared<WorldClear>(*clear({0, 0, 0, 1}).worldClear);
                c->targets[0] = target;
                c->viewport = {0, 0, 8, 8};
                SimpleMesh result;
                result.worldClear = c;
                return result;
            };
            SimpleMesh tinyCommand, inputResolve, gaussCommand, bloomResolve, bloomPresent;
            tinyCommand.world = std::make_shared<WorldDraw>(tiny);
            inputResolve.worldResolve = bloomInput;
            gaussCommand.world = std::make_shared<WorldDraw>(gaussian);
            bloomResolve.worldResolve = bloomOutput;
            bloomPresent.worldPresent = std::make_shared<WorldTexture>(bloomOutput->destination);
            renderer.render({smallClear(1), tinyCommand, inputResolve, smallClear(4), gaussCommand,
                             bloomResolve, bloomPresent});
            for (unsigned y = 0; y < 2; ++y)
                for (unsigned x = 0; x < 2; ++x)
                    expectPixel(renderer, x, y, 0xff000040,
                                "scale2 logical bloom retains subpixel energy in repeated blocks");
            expectPixel(renderer, 2, 0, 0xff000000, "scale2 logical bloom keeps adjacent texel dark");
            auto blurCopy = draw(postGeometry, {1, 1, 1, 1});
            blurCopy.targets[0] = 5;
            blurCopy.viewport = {0, 0, 8, 8};
            blurCopy.fragmentName = "MRenderXenon_Attrib_TexEnvMode01";
            blurCopy.textureObjects[0] = bloomOutput->destination;
            blurCopy.samplers[0] = gaussian.samplers[0];
            auto blurCopyOutput = std::make_shared<WorldResolve>(*bloomOutput);
            blurCopyOutput->targets[0] = 5;
            blurCopyOutput->destination.object = 303;
            SimpleMesh copyCommand, copyResolve, copyPresent;
            copyCommand.world = std::make_shared<WorldDraw>(blurCopy);
            copyResolve.worldResolve = blurCopyOutput;
            copyPresent.worldPresent = std::make_shared<WorldTexture>(blurCopyOutput->destination);
            renderer.render({smallClear(5), copyCommand, copyResolve, copyPresent});
            expectPixel(renderer, 1, 0, 0xff000030, "proven Gaussian copy interpolates logical neighbors");
            expectPixel(renderer, 2, 0, 0xff000010,
                        "proven Gaussian copy preserves fractional logical weight");
            auto ordinaryClear = std::make_shared<WorldClear>(*smallClear(4).worldClear);
            ordinaryClear->rectangle = std::array<int32_t, 4>{7, 7, 8, 8};
            ordinaryClear->color = {0, 0, 1, 1};
            SimpleMesh overwrite;
            overwrite.worldClear = ordinaryClear;
            renderer.render({overwrite, bloomResolve, smallClear(5), copyCommand, copyResolve, copyPresent});
            expectPixel(renderer, 1, 0, 0xff000040,
                        "ordinary overlapping write invalidates Gaussian block proof");
            runMetalColorLutTests(renderer);
            // Submit a sequence without CPU readback between frames. Each
            // retained query must retire once, in order, with its own real
            // covered-sample count despite changing constants and display LUTs.
            require(renderer.resizeRenderTarget(64, 64, 1), "restore small native test target");
            renderer.takeCompletedTimings(timings);
            const uint64_t firstAsync = renderer.timings().submittedFrameId + 1;
            std::vector<std::shared_ptr<WorldQueryResult>> asyncResults;
            for (unsigned frame = 0; frame < 12; ++frame) {
                auto q = std::make_shared<WorldQuery>();
                q->result = std::make_shared<WorldQueryResult>();
                asyncResults.push_back(q->result);
                SimpleMesh qb, qe;
                qb.worldQuery = qe.worldQuery = q;
                qb.worldQueryBegin = true;
                auto colored = original;
                colored.constants.vectors[10] = {float(frame % 2), float(!(frame % 2)), 0, 1};
                SimpleMesh geometryCommand;
                geometryCommand.world = std::make_shared<WorldDraw>(colored);
                auto lut = std::make_shared<DisplayGamma>();
                lut->piecewise = false;
                for (auto &entry : lut->entries)
                    entry = {frame * 100, 0};
                SimpleMesh display;
                display.displayGamma = lut;
                commands = {clear({0, 0, 0, 1}), display, qb};
                for (unsigned drawIndex = 0; drawIndex <= frame % 3; ++drawIndex)
                    commands.push_back(geometryCommand);
                commands.push_back(qe);
                appendPresent(commands);
                renderer.render(commands);
                renderer.copyToDisplay();
            }
            renderer.waitForGpu();
            renderer.takeCompletedTimings(timings);
            require(timings.size() == 12, "every asynchronous guest frame has one GPU completion record");
            for (unsigned frame = 0; frame < 12; ++frame) {
                require(timings[frame].completedFrameId == firstAsync + frame,
                        "asynchronous completion IDs remain unique and ordered");
                require(timings[frame].gpuMilliseconds > 0 && timings[frame].droppedCompletionRecords == 0,
                        "asynchronous timings use actual GPU execution with no lost records");
                require(asyncResults[frame]->samples.load() == 4096 * (1 + frame % 3),
                        "asynchronous queries retain each frame's real sample count");
            }
            expectPixel(renderer, 32, 32, 0xff0000ff, "asynchronous final frame retains latest world output");
            // A depth-only shader must write exactly the same position bits
            // as the full original vertex shader. Equal-depth color coverage
            // catches even a one-ULP change in the original transform.
            for (unsigned clipping = 0; clipping < 3; ++clipping) {
                auto depthOnly = original;
                depthOnly.targets[0] = 0;
                depthOnly.targets[4] = 3;
                depthOnly.material = WorldMaterial::depth;
                depthOnly.fragmentName.clear();
                put(depthOnly.attributes.data() + 92, 6);
                depthOnly.attributes[96] = 8;
                if (clipping) {
                    depthOnly.clipPlanes.control = clipping == 1 ? 1 : 0x20001;
                    depthOnly.clipPlanes.planes[0] = {1, 0, 0, 0};
                }
                auto equalColor = original;
                equalColor.targets[4] = 3;
                equalColor.constants.vectors[10] = {0, 1, 0, 1};
                equalColor.clipPlanes = depthOnly.clipPlanes;
                put(equalColor.attributes.data() + 92, 0x1100002);
                equalColor.attributes[96] = 3;
                SimpleMesh depthCommand, colorCommand;
                depthCommand.world = std::make_shared<WorldDraw>(depthOnly);
                colorCommand.world = std::make_shared<WorldDraw>(equalColor);
                commands = {clear({0, 0, 0, 1}, true), depthCommand, colorCommand};
                appendPresent(commands);
                renderer.render(commands);
                expectPixel(renderer, 48, 32, 0xff00ff00,
                            "position-only depth matches full vertex position exactly");
                expectPixel(renderer, 16, 32, clipping == 1 ? 0xff000000 : 0xff00ff00,
                            "position-only depth preserves original clip/cull coverage");
            }
            runMetalDepthVertexTests(renderer);
            runMetalAlphaSpecializationTests();
            runMetalShadowPcfTests();
            runMetalOptimizedTextureTests();
            runMetalNativeBcTests();
            runMetalCoalescedQueryTests();
            runMetalUnusedDepthTests();
            runMetalRetainedDepthColorTests();
            runMetalFrameIntegrityTests();
            runMetalCalibrationLoadTests();
            runMetalAdjacentClearTests();
            runMetalPresentationLayoutTests();
            runMetalNativeDisplayMrtTests();
            runMetalDisplayPrecisionTests();
            runMetalPresentBlitTests();
            runMetalVertexPrefixTests();
            runMetalVertexPrefix128Tests();
            runMetalLogicalBloomDirtyTests();
            runMetalStateLookupTests();
            std::fprintf(stderr, "[MetalWorld] PASS clear, partial retain, resolve/present, original "
                                 "vertex/material, clip, exact cull, reversed depth.\n");
            return 0;
        } catch (const std::exception &e) {
            std::fprintf(stderr, "[MetalWorld] FAIL %s\n", e.what());
            return 1;
        }
    }
}
