#pragma once
#include "renderer/engine/world_mesh.h"
#include "renderer/metal/engine_preview_metal.h"
#import <AppKit/AppKit.h>
#include <array>
#include <bit>
#include <cstdlib>
#include <set>
#include <stdexcept>

namespace DarkRecomp::MetalRsqrtImageRegression {
using namespace Native;
inline void require(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}
inline void put(uint8_t *p, float value) {
    const auto bits = std::bit_cast<uint32_t>(value);
    for (unsigned lane = 0; lane < 4; ++lane)
        p[lane] = uint8_t(bits >> (24 - 8 * lane));
}
inline std::shared_ptr<StoredGeometry> geometry() {
    auto result = std::make_shared<StoredGeometry>();
    result->vertexCount = 4;
    result->stride = 144;
    result->vertices.resize(576);
    result->indices = {0, 1, 2, 2, 1, 3};
    for (unsigned attribute = 0; attribute < 9; ++attribute)
        result->formats[attribute] = 4;
    const float position[4][4]{{-1, -1, .5, 1}, {-1, 1, .5, 1}, {1, -1, .5, 1}, {1, 1, .5, 1}};
    const float uv[4][2]{{0, 1}, {0, 0}, {1, 1}, {1, 0}};
    for (unsigned vertex = 0; vertex < 4; ++vertex) {
        for (unsigned lane = 0; lane < 4; ++lane)
            put(result->vertices.data() + vertex * 144 + lane * 4, position[vertex][lane]);
        const EngineVector coordinates[8]{{uv[vertex][0], uv[vertex][1], 0, 1},
                                          {uv[vertex][0], uv[vertex][1], 0, 1},
                                          {0, 0, 1, 0},
                                          {.3f, .4f, 1, 1},
                                          {1, 0, 0, 0},
                                          {1, 0, 0, 0},
                                          {0, 1, 0, 0},
                                          {0, 0, 1, 0}};
        for (unsigned stage = 0; stage < 8; ++stage)
            for (unsigned lane = 0; lane < 4; ++lane)
                put(result->vertices.data() + vertex * 144 + (stage + 1) * 16 + lane * 4,
                    coordinates[stage][lane]);
    }
    return result;
}
inline std::shared_ptr<ColorImage> image(unsigned slot) {
    auto result = std::make_shared<ColorImage>();
    result->width = result->height = 16;
    result->authoredMips = true;
    result->pixels.resize(16 * 16 * 4);
    constexpr uint8_t maps[4][4]{{77, 33, 48, 11}, {14, 25, 35, 43}, {42, 61, 18, 53}, {23, 55, 47, 81}};
    for (unsigned y = 0; y < 16; ++y)
        for (unsigned x = 0; x < 16; ++x) {
            auto *p = result->pixels.data() + (y * 16 + x) * 4;
            if (slot == 0) {
                p[0] = uint8_t(48 + x * 9);
                p[1] = uint8_t(42 + y * 10);
                p[2] = uint8_t(64 + (x + y) * 4);
                p[3] = 255;
            } else if (slot == 1) {
                p[0] = 120;
                p[1] = 84;
                p[2] = 64;
                p[3] = 128;
            } else if (slot == 2) {
                p[0] = 128;
                p[1] = uint8_t(32 + x * 12);
                p[2] = 128;
                p[3] = uint8_t(32 + y * 12);
            } else
                for (unsigned lane = 0; lane < 4; ++lane)
                    p[lane] = maps[slot - 10][lane];
        }
    return result;
}
inline std::vector<SimpleMesh> frame(const char *program) {
    auto geometryData = geometry();
    auto draw = std::make_shared<WorldDraw>();
    draw->geometry = {geometryData, geometryData, 0, 6};
    draw->targets[0] = 1;
    draw->viewport = {0, 0, 32, 32};
    draw->material = WorldMaterial::ndsp;
    draw->fragmentName = program;
    for (unsigned row = 0; row < 4; ++row)
        draw->constants.vectors[row][row] = 1;
    draw->constants.references[0][2] = 10;
    draw->constants.vectors[10] = {1, 1, 1, 1};
    for (unsigned stage = 0; stage < 8; ++stage)
        draw->options.coordinates[stage] = stage;
    const uint32_t flags = 0x1100000;
    for (unsigned lane = 0; lane < 4; ++lane)
        draw->attributes[92 + lane] = uint8_t(flags >> (24 - 8 * lane));
    draw->attributes[97] = 8;
    for (unsigned slot : {0u, 1u, 2u, 10u, 11u, 12u, 13u}) {
        draw->textures[slot] = image(slot);
        draw->textureObjects[slot] = {100 + slot, 200 + slot, 16, 16, 6, 0};
        auto &sampler = draw->samplers[slot];
        sampler.valid = sampler.minLinear = sampler.magLinear = sampler.baseOnly = true;
        sampler.address.fill(2);
    }
    if (std::string_view(program) == "XRShader_FP20_LF") {
        draw->fragmentConstants[0] = {-.25f, .5f, -.75f, 0};
        draw->fragmentConstants[1] = {.75f, .6f, .5f, 1};
        draw->fragmentConstants[2] = {.2f, .15f, .1f, 4};
        for (unsigned index = 3; index <= 8; ++index)
            draw->fragmentConstants[index] = {.15f + index * .025f, .1f + index * .015f, .12f + index * .02f,
                                              1};
        draw->fragmentConstants[9] = {.4f, .3f, .5f, 1};
    } else {
        draw->fragmentConstants[2] = {.7f, .6f, .5f, 1};
        draw->fragmentConstants[3] = {.2f, .15f, .1f, 4};
    }
    auto clear = std::make_shared<WorldClear>();
    clear->targets[0] = 1;
    clear->viewport = draw->viewport;
    clear->flags = 1;
    clear->color = {0, 0, 0, 1};
    auto resolve = std::make_shared<WorldResolve>();
    resolve->targets[0] = 1;
    resolve->viewport = draw->viewport;
    resolve->rectangle = {0, 0, 32, 32};
    resolve->destination = {2, 4096, 32, 32, 6, 0};
    SimpleMesh c, d, r, p;
    c.worldClear = clear;
    d.world = draw;
    r.worldResolve = resolve;
    p.worldPresent = std::make_shared<WorldTexture>(resolve->destination);
    return {c, d, r, p};
}
inline void run() {
    struct RestorePolicy {
        bool existed;
        std::string old;
        RestorePolicy()
            : existed(std::getenv("DARK_METAL_NATIVE_RSQ") != nullptr),
              old(existed ? std::getenv("DARK_METAL_NATIVE_RSQ") : "") {}
        ~RestorePolicy() {
            if (existed)
                setenv("DARK_METAL_NATIVE_RSQ", old.c_str(), 1);
            else
                unsetenv("DARK_METAL_NATIVE_RSQ");
        }
    } restore;
    NSView *legacyView = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 32, 32)];
    NSView *nativeView = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 32, 32)];
    setenv("DARK_METAL_NATIVE_RSQ", "0", 1);
    EnginePreviewMetal legacy((__bridge void *)legacyView, 32, 32, 1);
    setenv("DARK_METAL_NATIVE_RSQ", "1", 1);
    EnginePreviewMetal native((__bridge void *)nativeView, 32, 32, 1);
    unsigned comparisons = 0, maximumDelta = 0;
    for (const char *program : {"XRShader_FP20_LF", "XRShader_FP20_LFM"}) {
        const auto commands = frame(program);
        legacy.render(commands);
        native.render(commands);
        std::set<uint32_t> colors;
        unsigned nonblack = 0;
        for (unsigned y = 0; y < 32; ++y)
            for (unsigned x = 0; x < 32; ++x) {
                const auto original = legacy.readPixel(x, y), candidate = native.readPixel(x, y);
                colors.insert(original);
                nonblack += (original & 0xffffff) != 0;
                require((original >> 24) == 255 && (candidate >> 24) == 255,
                        "Native RSQ altered opaque LF/LFM alpha");
                for (unsigned lane = 0; lane < 3; ++lane) {
                    const auto a = int((original >> (lane * 8)) & 255),
                               b = int((candidate >> (lane * 8)) & 255);
                    const unsigned delta = unsigned(std::abs(a - b));
                    maximumDelta = std::max(maximumDelta, delta);
                    ++comparisons;
                    if (delta > 1) {
                        std::fprintf(stderr,
                                     "MetalRSQImage program=%s pixel=%u,%u channel=%u legacy=%d native=%d\n",
                                     program, x, y, lane, a, b);
                        throw std::runtime_error("Native LF/LFM RSQ exceeds one 8-bit image code");
                    }
                }
            }
        require(nonblack > 512 && colors.size() > 8,
                "LF/LFM RSQ image fixture must contain nontrivial varied lighting");
    }
    std::fprintf(stderr, "[MetalRSQImage] PASS LF/LFM legacy/native comparisons=%u maximum8bitDelta=%u\n",
                 comparisons, maximumDelta);
}
} // namespace DarkRecomp::MetalRsqrtImageRegression
