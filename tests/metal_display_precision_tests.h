#pragma once
#include "metal_unused_depth_tests.h"
#include "renderer/metal/display_precision_test_access.h"
#include "renderer/metal/vertex_constant_arena_test_access.h"
#include "runtime/native/graphics_settings.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <unistd.h>

namespace DarkRecomp::MetalDisplayPrecisionRegression {
using namespace Native;
using Access = MetalDisplayPrecisionTestAccess;
namespace U = MetalUnusedDepthRegression;
constexpr unsigned rgba8 = 70, rgb10 = 90, bgra8 = 80;
inline void require(bool ok, const char *message) { if (!ok) throw std::runtime_error(message); }
inline void equal(uint32_t got, uint32_t expected, const char *what, unsigned x, unsigned y) {
    if (got != expected) {
        std::fprintf(stderr, "[MetalDisplayPrecision] %s x=%u y=%u got=%08x expected=%08x\n",
                     what, x, y, got, expected);
        throw std::runtime_error(what);
    }
}
// Integer/rational oracle, independent of GPU floating point and the production
// display shader. Every selected rounding case is away from a half-code tie.
inline uint32_t nearest(uint64_t numerator, uint64_t denominator) {
    return uint32_t((numerator + denominator / 2) / denominator);
}
inline uint32_t pack10(unsigned r, unsigned g, unsigned b, unsigned a = 3) {
    return r | g << 10 | b << 20 | a << 30;
}
inline unsigned channel(uint32_t word, unsigned format, unsigned c) {
    return format == rgb10 ? (word >> (c * 10)) & 1023 : (word >> (c * 8)) & 255;
}
inline uint32_t decoded8(uint32_t packed) {
    uint32_t result = ((packed >> 30) * 85) << 24;
    for (unsigned c = 0; c != 3; ++c)
        result |= nearest(uint64_t(channel(packed, rgb10, c)) * 255, 1023) << (c * 8);
    return result;
}
inline uint32_t calibrated(uint32_t input, unsigned format, const DisplayGamma &lut) {
    const unsigned maximum = format == rgb10 ? 1023 : 255;
    uint32_t result = format == rgb10 ? 3u << 30 : 255u << 24;
    for (unsigned c = 0; c != 3; ++c) {
        const unsigned sample = channel(input, format, c);
        const unsigned q = nearest(uint64_t(sample) * (lut.piecewise ? 1023 : 255), maximum);
        const auto entry = lut.entries[(lut.piecewise ? q / 8 : q) * 3 + c];
        const uint64_t numerator = lut.piecewise ? uint64_t(entry[0]) * 8 + (q % 8) * uint64_t(entry[1])
                                                : entry[0];
        const uint64_t denominator = uint64_t(64) * 1023 * (lut.piecewise ? 8 : 1);
        const auto code = std::min(maximum, nearest(numerator * maximum, denominator));
        result |= code << (c * (format == rgb10 ? 10 : 8));
    }
    return result;
}
inline uint32_t displayed(uint32_t input, unsigned format, unsigned brightness = 100) {
    uint32_t result = 0xff000000u;
    for (unsigned c = 0; c != 3; ++c) {
        const auto code = std::min(255u, nearest(uint64_t(channel(input, format, c)) * 255 * brightness,
                                               uint64_t(format == rgb10 ? 1023 : 255) * 100));
        result |= code << ((2 - c) * 8); // Actual final BGRA bytes.
    }
    return result;
}
inline uint32_t raw(id<MTLBuffer> buffer, size_t rowBytes, unsigned x, unsigned y) {
    uint32_t word = 0;
    require(buffer && buffer.contents && (size_t(y) * rowBytes + (x + 1) * 4 <= buffer.length),
            "Precision capture buffer bounds");
    std::memcpy(&word, static_cast<const uint8_t *>(buffer.contents) + y * rowBytes + x * 4, 4);
    return word;
}
inline std::shared_ptr<DisplayGamma> ramp(unsigned kind) {
    auto result = std::make_shared<DisplayGamma>();
    result->piecewise = kind != 3;
    for (unsigned i = 0; i != (result->piecewise ? 128u : 256u); ++i)
        for (unsigned c = 0; c != 3; ++c) {
            if (kind == 3) {
                const unsigned q = nearest(uint64_t(i) * i * 1023, 255 * 255);
                result->entries[i * 3 + c] = {q * 64, 0};
            } else if (kind == 4) {
                const unsigned lo = nearest(uint64_t(i * 8) * (i * 8), 1023);
                const unsigned hi = nearest(uint64_t((i + 1) * 8) * ((i + 1) * 8), 1023);
                result->entries[i * 3 + c] = {lo * 64, (hi - lo) * 64 + 1};
            } else
                result->entries[i * 3 + c] = {i * 512 + (kind == 2 ? 19u : 0u), 512};
        }
    if (kind == 1) {
        // Valid PWL base/delta words deliberately expose low-bit and segment
        // boundaries; q1/q2 must not collapse to q0, nor q7 jump to q8.
        result->entries[0] = {0, 4096};
        result->entries[1] = {128, 3072};
        result->entries[2] = {64, 8192};
        result->entries[3] = {8192, 2048};
        result->entries[4] = {16384, 1024};
        result->entries[5] = {4096, 512};
    }
    return result;
}
struct Restore {
    GraphicsSettings settings = graphicsSettings();
    std::optional<std::string> mrt;
    Restore() {
        require(!integrityCollectionEpoch(), "Precision fixture needs its own integrity collection");
        if (const auto *p = std::getenv("DARK_METAL_NATIVE_DISPLAY_MRT")) mrt = p;
        require(setenv("DARK_METAL_NATIVE_DISPLAY_MRT", "1", 1) == 0, "Precision MRT fallback policy");
        setFrameIntegrityCollectionEnabled(true);
    }
    ~Restore() {
        setFrameIntegrityCollectionEnabled(false);
        setGraphicsSettings(settings);
        if (mrt) setenv("DARK_METAL_NATIVE_DISPLAY_MRT", mrt->c_str(), 1);
        else unsetenv("DARK_METAL_NATIVE_DISPLAY_MRT");
    }
};
inline void settings(unsigned brightness = 100, AntialiasingMode aa = AntialiasingMode::Off) {
    auto value = graphicsSettings(); value.brightnessPercent = brightness; value.antialiasing = aa;
    require(setGraphicsSettings(value), "Precision graphics settings");
}
inline bool sameProof(const FrameIntegrityProof &a, const FrameIntegrityProof &b) {
    return a.epoch == b.epoch && a.frameId == b.frameId && a.known == b.known && a.sealed == b.sealed &&
           a.cancelled == b.cancelled && a.reasons == b.reasons &&
           a.counts.attempted == b.counts.attempted && a.counts.accepted == b.counts.accepted &&
           a.counts.safeEmpty == b.counts.safeEmpty && a.counts.fallback == b.counts.fallback &&
           a.counts.rejected == b.counts.rejected && a.counts.unknown == b.counts.unknown &&
           a.counts.outstanding == b.counts.outstanding;
}
struct Fixture {
    NSView *view;
    std::unique_ptr<EnginePreviewMetal> renderer;
    uint64_t frame = 0;
    FrameIntegrityProof source;
    std::vector<FrameIntegrityProof> pending;
    unsigned format;
    Fixture(unsigned w, unsigned h, bool original, unsigned scale = 1) : format(original ? rgb10 : rgba8) {
        view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, w, h)];
        if (original)
            renderer = std::make_unique<EnginePreviewMetal>((__bridge void *)view, w, h, scale,
                std::function<void()>{}, MetalDisplayPrecision::Original10);
        else // Historical constructor must retain its Compatibility8 default.
            renderer = std::make_unique<EnginePreviewMetal>((__bridge void *)view, w, h, scale);
        checkFormats();
    }
    void checkFormats() const {
        const auto info = renderer->displayPrecisionInfo();
        require(info.mode == (format == rgb10 ? MetalDisplayPrecision::Original10 : MetalDisplayPrecision::Compatibility8) &&
                    info.targetFormat == format && info.calibratedFormat == format,
                "Typed precision mode must describe actual target/calibrated allocations");
    }
    void render(const std::vector<SimpleMesh> &commands, bool split = false) {
        FrameIntegrityAccumulator evidence; evidence.begin(integrityCollectionEpoch(), ++frame);
        const auto count = split ? commands.size() / 2 : commands.size();
        for (size_t i = 0; i != count; ++i) evidence.record(FrameIntegrityOutcome::accepted);
        PreviewFramePart part; part.first = true; part.last = !split;
        part.integrity = evidence.part(0, !split);
        renderer->render(std::vector<SimpleMesh>(commands.begin(), commands.begin() + count), part);
        if (split) {
            require(renderer->frameInProgress(), "Precision original frame must remain open after partial packet");
            for (size_t i = count; i != commands.size(); ++i) evidence.record(FrameIntegrityOutcome::accepted);
            part.first = false; part.last = true; part.integrity = evidence.part(1, true);
            renderer->render(std::vector<SimpleMesh>(commands.begin() + count, commands.end()), part);
        }
        source = evidence.snapshot();
        require(source.complete() && source.counts.attempted == commands.size(), "Owned complete precision source receipt");
    }
    Access::Capture capture() {
        const auto result = Access::encode(*renderer);
        require(result.frameId == frame && result.targetFormat == format &&
                    result.calibratedFormat == format && result.displayedFormat == bgra8,
                "Raw capture must retain actual frame identity and actual storage formats");
        return result;
    }
    void submit() {
        renderer->submitToGpu();
        const auto proof = renderer->frameIntegrity();
        require(proof.complete() && proof.epoch == source.epoch && proof.frameId == source.frameId &&
                    proof.counts.attempted > 0, "Precision encode must remain complete for this source frame");
        pending.push_back(proof);
    }
    void wait() {
        renderer->waitForGpu();
        std::vector<MetalFrameTimings> completed; renderer->takeCompletedTimings(completed);
        require(completed.size() == pending.size(), "One precision GPU completion per submitted logical frame");
        for (size_t i = 0; i != pending.size(); ++i)
            require(completed[i].gpuSucceeded && completed[i].gpuMilliseconds > 0 &&
                        !completed[i].droppedCompletionRecords && completed[i].completedFrameId == pending[i].frameId &&
                        sameProof(completed[i].completedIntegrity, pending[i]),
                    "Precision GPU retirement must preserve exact ordered immutable encode proof");
        pending.clear();
    }
};
inline SimpleMesh gamma(const std::shared_ptr<DisplayGamma> &lut) { SimpleMesh m; m.displayGamma = lut; return m; }
inline SimpleMesh neutral() { return U::clear(U::extent, .5f, 7); }
constexpr std::array<unsigned, 16> codes{0, 1, 2, 3, 7, 8, 9, 15, 16, 31, 63, 127, 511, 512, 1022, 1023};
inline uint32_t stripe(unsigned x, unsigned salt = 0) {
    const auto q = codes[(x + salt) % codes.size()]; return pack10(q, q, q);
}
inline U::Batch chain(const std::shared_ptr<DisplayGamma> &lut, unsigned salt = 0) {
    U::Batch result; result.commands = {gamma(lut), neutral()};
    auto probe = U::probe({.3f, .4f, .5f, 1}, .5f, 7);
    U::scissor(probe, 0, 0, 1 + salt % 3, U::extent);
    U::query(result, {probe}, (1 + salt % 3) * U::extent);
    for (unsigned x = 0; x != U::extent; ++x) {
        auto c = std::make_shared<WorldClear>(); c->targets[0] = U::colorTarget;
        c->viewport = {0, 0, U::extent, U::extent}; c->flags = 1;
        const float q = float(codes[(x + salt) % codes.size()]) / 1023.0f;
        c->color = {q, q, q, 1};
        c->rectangle = std::array<int32_t, 4>{int32_t(x), 0, int32_t(x + 1), int32_t(U::extent)};
        SimpleMesh m; m.worldClear = c; result.commands.push_back(m);
    }
    auto r = std::make_shared<WorldResolve>(); r->targets[0] = U::colorTarget;
    r->viewport = r->rectangle = {0, 0, U::extent, U::extent};
    r->destination = {52900, 0x2000, U::extent, U::extent, 54, 0};
    SimpleMesh resolve, present; resolve.worldResolve = r;
    present.worldPresent = std::make_shared<WorldTexture>(r->destination);
    result.commands.push_back(resolve); result.commands.push_back(present);
    return result;
}
inline std::vector<uint32_t> stripes(unsigned scale, unsigned salt = 0) {
    const auto w = U::extent * scale; std::vector<uint32_t> result(size_t(w) * w);
    for (unsigned y = 0; y != w; ++y)
        for (unsigned x = 0; x != w; ++x) result[size_t(y) * w + x] = stripe(x / scale, salt);
    return result;
}
inline void verify(const Access::Capture &actual, const std::vector<uint32_t> &target,
                   const DisplayGamma &lut, unsigned brightness = 100) {
    require(target.size() == size_t(actual.width) * actual.height && actual.width == actual.displayWidth &&
                actual.height == actual.displayHeight, "Precision oracle extent");
    for (unsigned y = 0; y != actual.height; ++y)
        for (unsigned x = 0; x != actual.width; ++x) {
            const auto input = target[size_t(y) * actual.width + x];
            const auto calibratedWord = calibrated(input, actual.targetFormat, lut);
            equal(raw(actual.target, actual.rowBytes, x, y), input, "Pre-LUT raw target precision", x, y);
            equal(raw(actual.calibrated, actual.rowBytes, x, y), calibratedWord, "Rational raw calibrated storage", x, y);
            equal(raw(actual.displayed, actual.displayRowBytes, x, y),
                  displayed(calibratedWord, actual.calibratedFormat, brightness), "Calibrate before final8/brightness", x, y);
        }
}
inline void presentIdentity(const Fixture &f) {
    const auto info = f.renderer->displayPrecisionInfo();
    require(info.lastCapturedPresentObject == 52900 && info.lastCapturedPresentStorage == 0x2000 &&
                info.lastCapturedPresentKey == (uint64_t(52900) << 32 | 0x2000) &&
                info.lastCapturedPresentFormat == 54 && info.lastResolvedSourceFormat == rgb10 &&
                info.lastPresentFrameId == f.frame && info.lastPresentGammaPresent && info.lastPresentGammaPiecewise,
            "Real Resolve54/Present must retain the same captured resource/format and owned LUT provenance");
}
inline void displayIdentity(const Fixture &f, bool piecewise = true) {
    const auto info = f.renderer->displayPrecisionInfo();
    require(info.lastEncodedDisplayFrameId == f.frame && info.lastEncodedPresentKey == (uint64_t(52900) << 32 | 0x2000) &&
                info.lastEncodedCapturedPresentFormat == 54 && info.lastEncodedSourceFormat == rgb10 &&
                info.lastEncodedDisplayGammaPresent && info.lastEncodedDisplayGammaPiecewise == piecewise,
            "Encoded display provenance must own this frame's actual present source and final ordered gamma");
}
inline void publicReadback(Fixture &f, const Access::Capture &capture, const std::vector<uint32_t> &words,
                           const DisplayGamma &lut) {
    const auto calibration = f.renderer->readCalibrationPixels();
    const auto pixels = f.renderer->readPixels();
    require(calibration.size() == words.size() * 4, "Public calibrated readback remains RGBA8");
    require(pixels.size() == words.size() * 4, "Public full target readback remains RGBA8");
    for (unsigned y = 0; y != capture.height; ++y)
        for (unsigned x = 0; x != capture.width; ++x) {
            const auto word = words[size_t(y) * capture.width + x];
            equal(f.renderer->readPixel(x, y), f.format == rgb10 ? decoded8(word) : word,
                  "Public readPixel decodes packed10 on CPU", x, y);
            uint32_t targetRead = 0; std::memcpy(&targetRead, pixels.data() + (size_t(y) * capture.width + x) * 4, 4);
            equal(targetRead, f.format == rgb10 ? decoded8(word) : word, "Public full RGBA8 target decode", x, y);
            uint32_t read = 0; std::memcpy(&read, calibration.data() + (size_t(y) * capture.width + x) * 4, 4);
            const auto expected = calibrated(word, f.format, lut);
            equal(read, f.format == rgb10 ? decoded8(expected) : expected, "Public calibration RGBA8 decode", x, y);
        }
    auto name = (std::filesystem::temp_directory_path() / "dark-precision-XXXXXX").string();
    std::vector<char> path(name.begin(), name.end()); path.push_back(0);
    const int descriptor = mkstemp(path.data()); require(descriptor >= 0, "Precision BMP temporary file");
    close(descriptor);
    struct Remove { std::filesystem::path path; ~Remove() { std::error_code e; std::filesystem::remove(path, e); } } remove{path.data()};
    f.renderer->saveBmp(remove.path);
    std::ifstream file(remove.path, std::ios::binary);
    const std::vector<uint8_t> bmp((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    require(bmp.size() == 54 + words.size() * 4 && bmp[0] == 'B' && bmp[1] == 'M' && bmp[28] == 32,
            "Precision screenshot remains a32-bit BMP");
    for (size_t i = 0; i != words.size(); ++i) {
        const auto rgba = f.format == rgb10 ? decoded8(words[i]) : words[i];
        const uint32_t bgra = (rgba & 0xff00ff00u) | (rgba & 255u) << 16 | (rgba >> 16 & 255u);
        uint32_t got = 0; std::memcpy(&got, bmp.data() + 54 + i * 4, 4);
        equal(got, bgra, "Screenshot CPU decode/channel order", unsigned(i % capture.width), unsigned(i / capture.width));
    }
}
inline void originalChain(unsigned scale, bool original) {
    settings(); Fixture f(U::extent, U::extent, original);
    if (scale != 1) {
        require(f.renderer->resizeRenderTarget(U::extent * scale, U::extent * scale, scale), "Precision resize");
        f.checkFormats();
    }
    for (unsigned kind : {1u, 2u}) {
        const auto lut = ramp(kind); auto batch = chain(lut);
        f.render(batch.commands, true); presentIdentity(f);
        const auto capture = f.capture(); displayIdentity(f); f.submit(); f.wait(); U::verify(batch);
        auto expected = stripes(scale);
        if (!original) for (auto &word : expected) word = decoded8(word);
        verify(capture, expected, *lut); publicReadback(f, capture, expected, *lut);
        if (original && kind == 1) {
            equal(channel(raw(capture.calibrated, capture.rowBytes, scale, 0), rgb10, 0), 8, "q1 survives PWL", 1, 0);
            equal(channel(raw(capture.calibrated, capture.rowBytes, 2 * scale, 0), rgb10, 0), 16, "q2 survives PWL", 2, 0);
            equal(channel(raw(capture.calibrated, capture.rowBytes, 4 * scale, 0), rgb10, 0), 56, "q7 stays below segment", 4, 0);
            equal(channel(raw(capture.calibrated, capture.rowBytes, 5 * scale, 0), rgb10, 0), 128, "q8 selects next segment", 5, 0);
        } else if (kind == 1) {
            equal(channel(raw(capture.calibrated, capture.rowBytes, scale, 0), rgba8, 0), 0, "Legacy q1 loses low bits", 1, 0);
            equal(channel(raw(capture.calibrated, capture.rowBytes, 2 * scale, 0), rgba8, 0), 0, "Legacy q2 loses low bits", 2, 0);
            equal(channel(raw(capture.calibrated, capture.rowBytes, 4 * scale, 0), rgba8, 0), 32, "Legacy q7 jumps to next segment", 4, 0);
        }
        if (original && kind == 2) {
            // q2 +19/64 rounds back to10-bit2 before final8: direct8
            // calibration would round to1, while the correct staged result is0.
            equal(channel(raw(capture.calibrated, capture.rowBytes, 2 * scale, 0), rgb10, 0), 2,
                  "Calibrated10 quantization precedes display8", 2, 0);
            equal(raw(capture.displayed, capture.displayRowBytes, 2 * scale, 0) & 0xffffff, 0,
                  "Independent staged10-then8 witness", 2, 0);
        }
    }
    settings(120); const auto lut = ramp(1); const auto batch = chain(lut);
    f.render(batch.commands); const auto capture = f.capture(); displayIdentity(f); f.submit(); f.wait(); U::verify(batch);
    auto expected = stripes(scale); if (!original) for (auto &word : expected) word = decoded8(word);
    verify(capture, expected, *lut, 120);
    if (original)
        require(!f.renderer->nativeDisplayMrtInfo().applied && f.renderer->nativeDisplayMrtInfo().textureFallbacks >= 2,
                "Original10 must safely fall back from8-only MRT without reducing target precision");
}
inline void packedCodes() {
    for (const auto extent : {std::array<unsigned, 2>{64, 16}, std::array<unsigned, 2>{3440, 1440}}) {
        const auto width = extent[0], height = extent[1];
        const bool ultrawide = width == 3440;
        settings(); Fixture f(width, height, true, ultrawide ? 2 : 1);
        std::vector<uint32_t> words(size_t(width) * height);
        for (unsigned y = 0; y != height; ++y)
            for (unsigned x = 0; x != width; ++x) {
                const auto index = size_t(y) * width + x;
                if (!ultrawide) {
                    // The original power-of-two case exhausts every10-bit
                    // value independently in all RGB lanes and all2-bit alpha.
                    const unsigned q = unsigned(index);
                    words[index] = pack10(q, 1023 - q, q * 73 % 1024, q % 4);
                } else {
                    // Real native3440x1440 is not a power-of-two UV grid.
                    // Adjacent pixels alternate low codes and their bright
                    // complements, exposing even tiny unintended interpolation
                    // before PWL or at the final native-sized texel copy.
                    const unsigned low = codes[(x / 2 + y * 3) % codes.size()];
                    const bool bright = (x ^ y) & 1;
                    const unsigned r = bright ? 1023 - low : low;
                    const unsigned b = (x & 2) ? 1023 - r : bright ? 0 : 1023;
                    words[index] = pack10(r, 1023 - r, b, (x + y) % 4);
                }
            }
        for (unsigned kind : {0u, 1u, 2u, 3u}) {
            const auto lut = ramp(kind); f.render({gamma(lut), neutral()});
            Access::uploadTarget(*f.renderer, words);
            const auto capture = f.capture();
            require(capture.width == width && capture.height == height &&
                        capture.displayWidth == width && capture.displayHeight == height,
                    "Native precision texel oracle must use the actual requested full extent");
            f.submit(); f.wait(); verify(capture, words, *lut);
            // Full ultrawide verification reads every raw captured word in all
            // three planes. Public CPU decode/BMP APIs remain exhaustively
            // covered by the bounded case, avoiding millions of API calls.
            if (!ultrawide && kind == 0) publicReadback(f, capture, words, *lut);
        }
        std::fprintf(stderr, "[MetalDisplayPrecisionTexels] size=%ux%u targetFormat=90 calibratedFormat=90 "
                             "displayedFormat=80 allPixels=1 sharpAdjacent=%u ramps=4\n",
                     width, height, unsigned(ultrawide));
    }
}
inline std::vector<uint32_t> nonlinearPattern() {
    std::vector<uint32_t> result(16 * 16);
    for (unsigned y = 0; y != 16; ++y)
        for (unsigned x = 0; x != 16; ++x)
            result[y * 16 + x] = pack10((x * 73 + y * 37) % 1024, (x * 19 ^ y * 51) % 1024,
                                         (x * 11 + y * 127) % 1024);
    return result;
}
inline void aaOrdering() {
    settings(120, AntialiasingMode::FXAA);
    Fixture subject(16, 16, true), independentInput(16, 16, true);
    const auto lut = ramp(4); const auto words = nonlinearPattern();
    std::vector<uint32_t> cpuCalibrated;
    for (const auto word : words) cpuCalibrated.push_back(calibrated(word, rgb10, *lut));
    subject.render({gamma(lut), neutral()}); independentInput.render({neutral()});
    Access::uploadTarget(*subject.renderer, words); Access::uploadTarget(*independentInput.renderer, cpuCalibrated);
    const auto a = subject.capture(), b = independentInput.capture();
    subject.submit(); independentInput.submit(); subject.wait(); independentInput.wait();
    for (unsigned y = 0; y != 16; ++y)
        for (unsigned x = 0; x != 16; ++x) {
            equal(raw(a.calibrated, a.rowBytes, x, y), cpuCalibrated[y * 16 + x], "Independent pre-AA calibrated10", x, y);
            equal(raw(a.displayed, a.displayRowBytes, x, y), raw(b.displayed, b.displayRowBytes, x, y),
                  "Real AA/brightness must consume independently calibrated10 input", x, y);
        }
    settings(120); subject.render({gamma(lut), neutral()}); Access::uploadTarget(*subject.renderer, words);
    const auto noAA = subject.capture(); subject.submit(); subject.wait();
    bool differs = false;
    for (unsigned y = 0; y != 16; ++y)
        for (unsigned x = 0; x != 16; ++x)
            differs |= raw(a.displayed, a.displayRowBytes, x, y) != raw(noAA.displayed, noAA.displayRowBytes, x, y);
    require(differs, "AA sequencing witness must exercise actual nontrivial AA filtering");
}
inline void lateGamma() {
    settings(); Fixture f(16, 16, true);
    for (bool finalPiecewise : {true, false}) {
        const auto earlier = ramp(finalPiecewise ? 3 : 1), final = ramp(finalPiecewise ? 1 : 3);
        auto batch = chain(earlier);
        batch.commands.push_back(gamma(final)); // Original command ordering allows gamma after Present.
        f.render(batch.commands, true);
        const auto present = f.renderer->displayPrecisionInfo();
        require(present.lastPresentFrameId == f.frame && present.lastPresentGammaPresent &&
                    present.lastPresentGammaPiecewise == !finalPiecewise && present.gammaPiecewise == finalPiecewise,
                "WorldPresent-time gamma must remain distinct from the later completed display state");
        const auto capture = f.capture(); displayIdentity(f, finalPiecewise);
        f.submit(); f.wait(); U::verify(batch); verify(capture, stripes(1), *final);
    }
}
struct Release {
    id<MTLSharedEvent> event;
    ~Release() { signal(); }
    void signal() { if (event) event.signaledValue = 1; }
};
inline void heldFrames() {
    settings(); Fixture f(32, 32, true, 2);
    using Hold = MetalVertexConstantArenaTestAccess;
    Release release{Hold::makeEvent(*f.renderer)}; // Releases before renderer destruction on every unwind.
    require(release.event, "Precision held-frame shared event"); Hold::holdCommand(*f.renderer, release.event, 1);
    std::vector<Access::Capture> captures;
    std::vector<U::Batch> batches;
    std::vector<std::shared_ptr<DisplayGamma>> ramps;
    for (unsigned i = 0; i != 3; ++i) {
        ramps.push_back(ramp(i)); batches.push_back(chain(ramps.back(), i));
        f.render(batches.back().commands, true); presentIdentity(f);
        captures.push_back(f.capture()); displayIdentity(f); f.submit();
        batches.back().commands.clear(); // Submitted commands own resources/LUT buffers, not this vector.
    }
    std::vector<MetalFrameTimings> none; f.renderer->takeCompletedTimings(none);
    require(none.empty(), "Three precision commands must be genuinely in flight before release");
    release.signal(); f.wait();
    for (unsigned i = 0; i != 3; ++i) {
        require(captures[i].frameId == i + 1, "Held raw capture immutable command identity");
        verify(captures[i], stripes(2, i), *ramps[i]); U::verify(batches[i]);
    }
}
inline void run() {
    Restore restore;
    // Literal independent witnesses constrain the oracle itself, not merely
    // agreement between two renderers using the same shader implementation.
    const auto witness = ramp(1);
    require(channel(calibrated(pack10(1, 1, 1), rgb10, *witness), rgb10, 0) == 8 &&
                channel(calibrated(pack10(2, 2, 2), rgb10, *witness), rgb10, 0) == 16 &&
                channel(calibrated(pack10(7, 7, 7), rgb10, *witness), rgb10, 0) == 56 &&
                channel(calibrated(pack10(8, 8, 8), rgb10, *witness), rgb10, 0) == 128 &&
                calibrated(decoded8(pack10(1, 1, 1)), rgba8, *witness) != decoded8(calibrated(pack10(1, 1, 1), rgb10, *witness)),
            "Independent low-bit PWL counterexample must distinguish Compatibility8 from Original10");
    for (unsigned scale : {1u, 2u}) for (bool original : {false, true}) originalChain(scale, original);
    packedCodes(); aaOrdering(); lateGamma(); heldFrames();
    std::fprintf(stderr, "[MetalDisplayPrecision] PASS raw10/PWL-lowbits/originalResolve54/present/proofs/AA/brightness/resize/readback/BMP/held3\n");
}
} // namespace DarkRecomp::MetalDisplayPrecisionRegression
inline void runMetalDisplayPrecisionTests() { DarkRecomp::MetalDisplayPrecisionRegression::run(); }
