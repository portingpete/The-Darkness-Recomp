#pragma once

// Deliberately unreferenced until the isolated RSQ experiment is authorized.
// This fixture compiles its own compute shader; it does not change production
// shader generation or enable fast math. Call run(reportPath) from an ObjC++
// test harness after other performance measurements have finished.
#if defined(__APPLE__) && defined(__OBJC__)
#import <Metal/Metal.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cfenv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace DarkRecomp::MetalRsqrtRegression {
inline void require(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}
struct Summary {
    std::string device;
    size_t cases = 0, finiteCompared = 0, subnormals = 0;
    size_t legacyFlushed = 0, intrinsicFlushed = 0, subnormalClassMismatches = 0;
    size_t specialFailures = 0, numericFailures = 0, differingFiniteResults = 0;
    uint32_t maximumLegacyUlp = 0, maximumIntrinsicUlp = 0, maximumPairUlp = 0;
    uint32_t worstLegacyInput = 0, worstIntrinsicInput = 0;
    double maximumLegacyRelative = 0, maximumIntrinsicRelative = 0;
};
struct Case {
    uint32_t bits;
    const char *group;
    bool report = false;
};
struct Pair { uint32_t legacy, intrinsic; };
static_assert(sizeof(Pair) == 8);

// Decode through integers and double arithmetic. Converting a subnormal float
// directly to double can itself flush on a host thread with FPCR.FZ enabled.
inline double magnitude(uint32_t bits) {
    const auto exponent = (bits >> 23) & 255;
    const auto mantissa = bits & 0x7fffff;
    if (exponent == 255)
        return mantissa ? std::numeric_limits<double>::quiet_NaN()
                        : std::numeric_limits<double>::infinity();
    return exponent ? std::ldexp(double(0x800000u | mantissa), int(exponent) - 150)
                    : std::ldexp(double(mantissa), -149);
}
inline bool nanBits(uint32_t bits) { return (bits & 0x7fffffff) > 0x7f800000; }
inline bool subnormalBits(uint32_t bits) {
    const auto absolute = bits & 0x7fffffff;
    return absolute && absolute < 0x00800000;
}
inline uint32_t ulps(uint32_t a, uint32_t b) {
    // All finite RSQ outputs are nonnegative; raw FP32 bits are monotonic.
    return a > b ? a - b : b - a;
}
inline std::vector<Case> cases() {
    std::vector<Case> result;
    result.reserve(50000);
    auto signs = [&](uint32_t bits, const char *group, bool report = false) {
        bits &= 0x7fffffff;
        result.push_back({bits, group, report});
        result.push_back({bits | 0x80000000u, group, report});
    };
    for (uint32_t bits : {0u, 0x7f800000u, 0x7fc00000u, 0x7fc12345u})
        signs(bits, "special", true);
    for (uint32_t bits : {1u, 2u, 3u, 0x1000u, 0x10000u, 0x3fffffu, 0x7ffffeu, 0x7fffffu})
        signs(bits, "subnormal-boundary", true);
    for (uint32_t bits : {0x00800000u, 0x00800001u, 0x3f7fffffu, 0x3f800000u,
                          0x3f800001u, 0x407fffffu, 0x40800000u, 0x40800001u, 0x7f7fffffu})
        signs(bits, "normal-boundary", true);
    for (uint32_t exponent = 1; exponent < 255; ++exponent)
        for (uint32_t mantissa : {0u, 1u, 0x3fffffu, 0x7ffffeu, 0x7fffffu})
            signs((exponent << 23) | mantissa, "exponent-boundary");
    // Original LF/LFM reconstruct sqrt(abs(1-g*g-b*b)) from normal-map lanes.
    // Exercise values on both sides of zero, including quantized 8-bit lanes.
    for (unsigned g = 0; g < 256; ++g)
        for (unsigned b = 0; b < 256; b += 17) {
            const double x = 2.0 * g / 255.0 - 1.0, y = 2.0 * b / 255.0 - 1.0;
            signs(std::bit_cast<uint32_t>(float(1.0 - x * x - y * y)), "normal-map");
        }
    for (unsigned i = 0; i <= 2048; ++i)
        signs(std::bit_cast<uint32_t>(float(double(i) / 2048)), "unit-range");
    uint32_t random = 0x5eedc0deu;
    for (unsigned i = 0; i < 32768; ++i) {
        random ^= random << 13;
        random ^= random >> 17;
        random ^= random << 5;
        // Include both signs and subnormals; reject nonfinite random encodings.
        uint32_t bits = random;
        if ((bits & 0x7f800000u) == 0x7f800000u)
            bits ^= 0x00800000u;
        result.push_back({bits, "random-finite", false});
    }
    return result;
}

inline Summary run(const std::filesystem::path &reportPath = {}) {
    @autoreleasepool {
        struct RestoreEnvironment {
            std::fenv_t saved{};
            RestoreEnvironment() {
                require(std::fegetenv(&saved) == 0 && std::fesetround(FE_TONEAREST) == 0,
                        "save RSQ oracle floating-point environment");
            }
            ~RestoreEnvironment() { std::fesetenv(&saved); }
        } environment;
        const auto input = cases();
        require(input.size() <= 65536, "bounded RSQ fixture input");
        std::vector<uint32_t> bits;
        bits.reserve(input.size());
        for (const auto &value : input)
            bits.push_back(value.bits);
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        require(device != nil, "Metal device for strict RSQ fixture");
        static constexpr char source[] = R"METAL(
#include <metal_stdlib>
using namespace metal;
kernel void compareRsqrt(device const uint *input [[buffer(0)]],
                         device uint2 *output [[buffer(1)]],
                         constant uint &count [[buffer(2)]],
                         uint index [[thread_position_in_grid]]) {
    if (index >= count) return;
    float x = abs(as_type<float>(input[index]));
    float root = sqrt(x);
    float legacy = 1.0f / root;
    float intrinsic = rsqrt(x);
    output[index] = uint2(as_type<uint>(legacy), as_type<uint>(intrinsic));
}
)METAL";
        MTLCompileOptions *options = [MTLCompileOptions new];
        options.fastMathEnabled = NO; // Same strict setting as production, macOS14 compatible.
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:[NSString stringWithUTF8String:source]
                                                   options:options error:&error];
        if (!library)
            throw std::runtime_error("Compile strict RSQ fixture: " +
                                     std::string(error ? error.localizedDescription.UTF8String : "nil library"));
        id<MTLFunction> function = [library newFunctionWithName:@"compareRsqrt"];
        require(function != nil, "strict RSQ compute entry");
        id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:function error:&error];
        require(pipeline != nil, "strict RSQ compute pipeline");
        id<MTLBuffer> inputBuffer = [device newBufferWithBytes:bits.data() length:bits.size() * sizeof(uint32_t)
                                                     options:MTLResourceStorageModeShared];
        id<MTLBuffer> outputBuffer = [device newBufferWithLength:bits.size() * sizeof(Pair)
                                                       options:MTLResourceStorageModeShared];
        require(inputBuffer && outputBuffer, "strict RSQ compute buffers");
        id<MTLCommandQueue> queue = [device newCommandQueue];
        require(queue != nil, "strict RSQ command queue");
        id<MTLCommandBuffer> command = [queue commandBuffer];
        require(command != nil, "strict RSQ command buffer");
        command.label = @"DarkRecomp strict RSQ contract";
        id<MTLComputeCommandEncoder> encoder = [command computeCommandEncoder];
        require(encoder != nil, "strict RSQ compute encoder");
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:inputBuffer offset:0 atIndex:0];
        [encoder setBuffer:outputBuffer offset:0 atIndex:1];
        const uint32_t count = uint32_t(bits.size());
        [encoder setBytes:&count length:sizeof(count) atIndex:2];
        const auto width = std::min(NSUInteger(256), pipeline.maxTotalThreadsPerThreadgroup);
        require(width != 0, "strict RSQ threadgroup extent");
        [encoder dispatchThreadgroups:MTLSizeMake((count + width - 1) / width, 1, 1)
                threadsPerThreadgroup:MTLSizeMake(width, 1, 1)];
        [encoder endEncoding];
        [command commit];
        [command waitUntilCompleted];
        require(command.status == MTLCommandBufferStatusCompleted, "strict RSQ compute execution");
        const auto *output = static_cast<const Pair *>(outputBuffer.contents);
        Summary summary;
        summary.device = device.name.UTF8String;
        summary.cases = input.size();
        NSMutableArray *observations = [NSMutableArray new];
        constexpr double relativeBound = 4.0 * std::numeric_limits<float>::epsilon();
        for (size_t i = 0; i < input.size(); ++i) {
            const auto sourceBits = input[i].bits & 0x7fffffff;
            const auto value = output[i];
            if (input[i].report) {
                [observations addObject:@{@"group": [NSString stringWithUTF8String:input[i].group],
                                          @"input_bits": @(input[i].bits), @"legacy_bits": @(value.legacy),
                                          @"intrinsic_bits": @(value.intrinsic)}];
                std::fprintf(stderr, "[MetalRsqrtCase] group=%s input=%08X legacy=%08X intrinsic=%08X\n",
                             input[i].group, input[i].bits, value.legacy, value.intrinsic);
            }
            if (!sourceBits || sourceBits >= 0x7f800000u) {
                const bool matches = nanBits(sourceBits) ? nanBits(value.legacy) && nanBits(value.intrinsic)
                                     : sourceBits == 0 ? value.legacy == 0x7f800000u && value.intrinsic == 0x7f800000u
                                                       : value.legacy == 0 && value.intrinsic == 0;
                summary.specialFailures += !matches;
                continue;
            }
            if (subnormalBits(sourceBits)) {
                ++summary.subnormals;
                const bool legacyFlushed = value.legacy == 0x7f800000u;
                const bool intrinsicFlushed = value.intrinsic == 0x7f800000u;
                summary.legacyFlushed += legacyFlushed;
                summary.intrinsicFlushed += intrinsicFlushed;
                summary.subnormalClassMismatches += legacyFlushed != intrinsicFlushed;
                if (legacyFlushed || intrinsicFlushed)
                    continue; // FTZ is allowed; require both implementations to agree on its class below.
            }
            if (value.legacy >= 0x7f800000u || value.intrinsic >= 0x7f800000u ||
                !value.legacy || !value.intrinsic) {
                ++summary.numericFailures;
                continue;
            }
            const double oracle = 1.0 / std::sqrt(magnitude(sourceBits));
            const auto oracleBits = std::bit_cast<uint32_t>(float(oracle));
            const int exponent = int((sourceBits >> 23) & 255) - 127;
            const bool exactPowerOfFour = !(sourceBits & 0x7fffff) && exponent % 2 == 0;
            const auto legacyUlp = ulps(value.legacy, oracleBits);
            const auto intrinsicUlp = ulps(value.intrinsic, oracleBits);
            const auto pairUlp = ulps(value.legacy, value.intrinsic);
            const double legacyRelative = std::abs(magnitude(value.legacy) - oracle) / oracle;
            const double intrinsicRelative = std::abs(magnitude(value.intrinsic) - oracle) / oracle;
            ++summary.finiteCompared;
            summary.differingFiniteResults += value.legacy != value.intrinsic;
            if (legacyUlp > summary.maximumLegacyUlp) {
                summary.maximumLegacyUlp = legacyUlp;
                summary.worstLegacyInput = input[i].bits;
            }
            if (intrinsicUlp > summary.maximumIntrinsicUlp) {
                summary.maximumIntrinsicUlp = intrinsicUlp;
                summary.worstIntrinsicInput = input[i].bits;
            }
            summary.maximumPairUlp = std::max(summary.maximumPairUlp, pairUlp);
            summary.maximumLegacyRelative = std::max(summary.maximumLegacyRelative, legacyRelative);
            summary.maximumIntrinsicRelative = std::max(summary.maximumIntrinsicRelative, intrinsicRelative);
            // Correct rounding may use ties-even or toward-zero in Metal.
            // Permit1ULP from the CPU RNE oracle for rsqrt,3 for two rounded operations.
            summary.numericFailures += intrinsicUlp > 1 || legacyUlp > 3 ||
                                       legacyRelative > relativeBound || intrinsicRelative > relativeBound ||
                                       (exactPowerOfFour &&
                                        (value.legacy != oracleBits || value.intrinsic != oracleBits));
        }
        NSDictionary *report = @{
            @"device": device.name, @"fast_math": @NO, @"cases": @(summary.cases),
            @"finite_compared": @(summary.finiteCompared), @"subnormal_inputs": @(summary.subnormals),
            @"legacy_subnormal_flushed": @(summary.legacyFlushed),
            @"intrinsic_subnormal_flushed": @(summary.intrinsicFlushed),
            @"subnormal_class_mismatches": @(summary.subnormalClassMismatches),
            @"special_failures": @(summary.specialFailures), @"numeric_failures": @(summary.numericFailures),
            @"differing_finite_results": @(summary.differingFiniteResults),
            @"maximum_legacy_ulp": @(summary.maximumLegacyUlp),
            @"maximum_intrinsic_ulp": @(summary.maximumIntrinsicUlp), @"maximum_pair_ulp": @(summary.maximumPairUlp),
            @"worst_legacy_input_bits": @(summary.worstLegacyInput),
            @"worst_intrinsic_input_bits": @(summary.worstIntrinsicInput),
            @"maximum_legacy_relative": @(summary.maximumLegacyRelative),
            @"maximum_intrinsic_relative": @(summary.maximumIntrinsicRelative),
            @"relative_bound": @(relativeBound), @"legacy_ulp_bound": @3, @"intrinsic_ulp_bound": @1,
            @"exact_powers_of_four": @YES,
            @"oracle": @"bit-decoded input, CPU double1/sqrt, RNE FP32 reference; NaN payloads not compared",
            @"named_cases": observations
        };
        NSData *json = [NSJSONSerialization dataWithJSONObject:report options:NSJSONWritingPrettyPrinted error:&error];
        require(json != nil, "serialize strict RSQ fixture report");
        if (!reportPath.empty()) {
            NSString *path = [NSString stringWithUTF8String:reportPath.c_str()];
            require([json writeToFile:path options:NSDataWritingAtomic error:&error], "save strict RSQ fixture report");
        }
        std::fprintf(stderr, "[MetalRsqrt] device=%s cases=%zu finite=%zu maxUlp=%u/%u maxRelative=%.9g/%.9g "
                             "subnormalFlushed=%zu/%zu of %zu classMismatches=%zu failures=%zu/%zu\n",
                     summary.device.c_str(), summary.cases, summary.finiteCompared,
                     summary.maximumLegacyUlp, summary.maximumIntrinsicUlp,
                     summary.maximumLegacyRelative, summary.maximumIntrinsicRelative,
                     summary.legacyFlushed, summary.intrinsicFlushed, summary.subnormals,
                     summary.subnormalClassMismatches, summary.specialFailures, summary.numericFailures);
        require(summary.specialFailures == 0 && summary.numericFailures == 0,
                "strict RSQ special-value and finite precision contract");
        require(summary.subnormalClassMismatches == 0, "strict RSQ preserves existing subnormal result classes");
        return summary;
    }
}
} // namespace DarkRecomp::MetalRsqrtRegression
#endif
