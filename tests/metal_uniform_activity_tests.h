#pragma once
#include "renderer/metal/uniform_activity.h"
#import <Metal/Metal.h>
#include <array>
#include <cerrno>
#include <cstdio>
#include <initializer_list>
#include <stdexcept>

namespace DarkRecomp::MetalUniformActivityRegression {
namespace A = MetalUniformActivity;
inline void require(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}
inline std::runtime_error failure(const char *fallback, NSError *error) {
    const char *message = error ? error.localizedDescription.UTF8String : nullptr;
    return std::runtime_error(message ? message : fallback);
}
inline void verifyObservationState(MTLRenderPipelineReflection *reflection, A::Activity expected) {
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    A::Detail::ObservationGuard restoreCaller;
    for (uint64_t round = 0; round != 4; ++round)
        for (uint64_t sticky : {uint64_t{0}, uint64_t{0x9f}}) {
            const uint64_t control = (restoreCaller.control & ~(uint64_t{3} << 22)) | (round << 22);
            errno = 71;
            asm volatile("msr fpcr, %0\n\tmsr fpsr, %1\n\tisb" :: "r"(control), "r"(sticky) : "memory");
            const auto activity = A::fromReflection(reflection);
            uint64_t afterControl, afterStatus;
            asm volatile("mrs %0, fpcr\n\tmrs %1, fpsr" : "=r"(afterControl), "=r"(afterStatus) :: "memory");
            const int afterError = errno;
            require(afterControl == control && afterStatus == sticky && afterError == 71,
                    "Optional reflection observation changed its caller FPCR/FPSR/errno");
            require(activity.known == expected.known && activity.active == expected.active,
                    "Uniform activity changed under caller rounding/sticky state");
        }
#else
    (void)reflection;
    (void)expected;
#endif
}
inline void run() {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        require(device != nil, "Uniform activity requires a real Metal device");
        constexpr const char *source = R"METAL(
#include <metal_stdlib>
using namespace metal;
struct V { float4 position [[position]]; float2 uv; };
vertex V noVertexUse(uint id [[vertex_id]], constant float4& ignored [[buffer(3)]]) {
    V v; v.position=float4(id==2?3.0:-1.0,id==1?3.0:-1.0,.5,1);
    v.uv=v.position.xy*.5+.5; return v;
}
vertex V vertexUse(uint id [[vertex_id]], constant float4& clip [[buffer(3)]]) {
    V v; v.position=float4(id==2?3.0:-1.0,id==1?3.0:-1.0,.5,1)+clip;
    v.uv=v.position.xy*.5+.5; return v;
}
fragment float4 noFragmentUse(V v [[stage_in]],
    constant float4& f1 [[buffer(1)]],constant float4& f2 [[buffer(2)]],
    constant float4& f3 [[buffer(3)]],constant float4& f4 [[buffer(4)]],
    constant float4& f5 [[buffer(5)]],constant float4& f6 [[buffer(6)]]) {
    return float4(.125,.25,.5,1);
}
fragment float4 allFragmentUse(V v [[stage_in]],
    constant float4& f1 [[buffer(1)]],constant float4& f2 [[buffer(2)]],
    constant float4& f3 [[buffer(3)]],constant float4& f4 [[buffer(4)]],
    constant float4& f5 [[buffer(5)]],constant float4& f6 [[buffer(6)]]) {
    return f1+f2+f3+f4+f5+f6;
}
fragment float4 lastFragmentUse(V v [[stage_in]],
    constant float4& f1 [[buffer(1)]],constant float4& f2 [[buffer(2)]],
    constant float4& f3 [[buffer(3)]],constant float4& f4 [[buffer(4)]],
    constant float4& f5 [[buffer(5)]],constant float4& f6 [[buffer(6)]]) {
    return f6;
}
fragment float4 textureNamespace(V v [[stage_in]],constant float4& ignored [[buffer(3)]],
    texture2d<float> image [[texture(3)]],sampler sampling [[sampler(3)]]) {
    return image.sample(sampling,v.uv);
}
fragment float4 otherBuffer(V v [[stage_in]],constant float4& ignored [[buffer(3)]],
    constant float4& value [[buffer(8)]]) {
    return value;
}
)METAL";
        MTLCompileOptions *options = [MTLCompileOptions new];
        options.fastMathEnabled = NO;
        options.preserveInvariance = YES;
        NSError *error = nil;
        auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:source]
                                            options:options error:&error];
        if (!library)
            throw failure("Compile actual uniform activity fixture", error);
        struct Case {
            const char *vertex, *fragment;
            uint8_t active;
            bool textureNamespace = false, otherBuffer = false;
        };
        const std::array cases{
            Case{"noVertexUse", "noFragmentUse", 0},
            Case{"vertexUse", "noFragmentUse", 1},
            Case{"noVertexUse", "allFragmentUse", 0x7e},
            Case{"vertexUse", "lastFragmentUse", 0x41},
            Case{"noVertexUse", "textureNamespace", 0, true},
            Case{"vertexUse", "otherBuffer", 1, false, true},
        };
        for (const auto &c : cases) {
            @autoreleasepool {
                auto vertex = [library newFunctionWithName:[NSString stringWithUTF8String:c.vertex]];
                auto fragment = [library newFunctionWithName:[NSString stringWithUTF8String:c.fragment]];
                require(vertex != nil && fragment != nil, "Find actual uniform activity functions");
                auto descriptor = [MTLRenderPipelineDescriptor new];
                descriptor.vertexFunction = vertex;
                descriptor.fragmentFunction = fragment;
                descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
                MTLRenderPipelineReflection *reflection = nil;
                error = nil;
                auto pipeline = [device newRenderPipelineStateWithDescriptor:descriptor
                                                                     options:MTLPipelineOptionArgumentInfo
                                                                  reflection:&reflection error:&error];
                if (!pipeline)
                    throw failure("Compile actual uniform activity pipeline", error);
                require(reflection != nil && reflection.vertexBindings != nil &&
                            reflection.fragmentBindings != nil,
                        "ArgumentInfo did not supply complete modern binding arrays");
                const auto activity = A::fromReflection(reflection);
                if (activity.known != A::allMask || activity.active != c.active) {
                    std::fprintf(stderr,
                        "Uniform reflection vertex=%s fragment=%s known=%02x active=%02x expected=%02x\n",
                        c.vertex, c.fragment, unsigned(activity.known), unsigned(activity.active), unsigned(c.active));
                    throw std::runtime_error("Actual executable uniform activity differs from independent fixture use");
                }
                verifyObservationState(reflection, {A::allMask, c.active});
                if (c.textureNamespace || c.otherBuffer) {
                    bool texture = false, sampler = false, buffer = false;
                    for (id<MTLBinding> binding in reflection.fragmentBindings) {
                        texture |= binding.used && binding.type == MTLBindingTypeTexture && binding.index == 3;
                        sampler |= binding.used && binding.type == MTLBindingTypeSampler && binding.index == 3;
                        buffer |= binding.used && binding.type == MTLBindingTypeBuffer && binding.index == 8;
                    }
                    require(!c.textureNamespace || (texture && sampler),
                            "Namespace fixture did not preserve used texture3 and sampler3");
                    require(!c.otherBuffer || buffer, "Other-buffer fixture did not preserve used buffer8");
                }
            }
        }
        const auto unknown = A::fromReflection(nil);
        require(!unknown.known && !unknown.active, "Nil actual reflection became known-empty");
        verifyObservationState(nil, {});
        std::fprintf(stderr,
            "[MetalUniformActivity] PASS six actual ArgumentInfo PSOs: used/unused VS3+FS1..6, "
            "texture/sampler index3 isolation, unrelated buffer8 and caller FP/errno preservation. "
            "No commands encoded.\n");
    }
}
} // namespace DarkRecomp::MetalUniformActivityRegression
