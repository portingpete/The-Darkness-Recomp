#include "engine_world_fragments.generated.h"
#include "metal_bc_texture_tests.h"
#include "metal_contract_off_helper_tests.h"
#include "metal_masked_precision_tests.h"
#include "metal_rsqrt_image_tests.h"
#include "metal_rsqrt_tests.h"
#include "metal_uniform_activity_tests.h"
#include "renderer/metal/engine_preview_metal.h"
#include "renderer/metal/shader_translation.h"
#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#include <cstdio>
#include <exception>
#include <stdexcept>
namespace {
using namespace DarkRecomp::Metal;
void require(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}
void validateGeneratedFragmentPrecision() {
    const std::string_view source = DarkRecomp::XRShader_FP20_LFSource;
    require(source.find("precise float4 _dark_metal_mask_") != std::string_view::npos,
            "Native fragment generation omitted masked precise-store legalization");
    const auto translated = translateHlsl(source, "pixelMain", false);
    require(translated.source.find("spvFMul") != std::string::npos &&
                translated.source.find("spvFAdd") != std::string::npos,
            "Actual LF shader lost unfused precise multiply/add helpers");
    std::fprintf(stderr, "[MetalPrecision] actual LF masked stores legalized; precise helpers retained.\n");
}
void validateVaryingMasks() {
    const std::string prefix = "struct Fragment{float4 position:SV_Position;float4 tex[8]:TEXCOORD0;float4 "
                               "color:COLOR0;};\nfloat4 pixelMain(Fragment input):SV_Target{return ";
    for (const auto &[expression, expected] :
         {std::pair{"input.tex[3]+input.color", 0x108u}, std::pair{"input.tex[7]", 0x80u},
          std::pair{"input.color", 0x100u}}) {
        const auto translated = translateHlsl(prefix + expression + ";}", "pixelMain", false);
        if (translated.varyingMask != expected) {
            std::fprintf(stderr, "Varying reflection for %s got=%03x expected=%03x\n", expression,
                         unsigned(translated.varyingMask), expected);
            throw std::runtime_error("Active fragment varying mask differs from original HLSL inputs");
        }
    }
    const auto unknown = translateHlsl(
        "struct F{float4 mystery:TEXCOORD3;};float4 pixelMain(F input):SV_Target{return input.mystery;}",
        "pixelMain", false);
    require(unknown.varyingMask == 0x1ff,
            "Unknown fragment interface must conservatively retain all varyings");
    const auto vertex = translateHlsl(R"(
struct Raster{float4 position:SV_Position;float4 tex3:TEXCOORD3;float4 tex7:TEXCOORD7;float4 color:COLOR0;};
Raster vertexMain(uint id:SV_VertexID){Raster o;o.position=float4(id==2?3:-1,id==1?3:-1,.5,1);
o.tex3=float4(.25,0,0,0);o.tex7=float4(0,.5,0,0);o.color=float4(0,0,.75,1);return o;}
)",
                                      "vertexMain", true);
    const auto fragment =
        translateHlsl(prefix + "input.tex[3]+input.tex[7]+input.color;}", "pixelMain", false);
    require(fragment.varyingMask == 0x188,
            "Sparse tex3/tex7/color mask must retain exactly its three fields");
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    require(device != nil, "Create sparse varying GPU device");
    auto compile = [&](const TranslatedShader &shader) {
        NSError *error = nil;
        MTLCompileOptions *options = [MTLCompileOptions new];
        options.fastMathEnabled = NO;
        options.preserveInvariance = YES;
        auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:shader.source.c_str()]
                                            options:options
                                              error:&error];
        if (!library)
            throw std::runtime_error(error ? error.localizedDescription.UTF8String
                                           : "Compile sparse varying MSL");
        auto function = [library newFunctionWithName:[NSString stringWithUTF8String:shader.entry.c_str()]];
        require(function != nil, "Find sparse varying entrypoint");
        return function;
    };
    auto descriptor = [MTLRenderPipelineDescriptor new];
    descriptor.vertexFunction = compile(vertex);
    descriptor.fragmentFunction = compile(fragment);
    descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    NSError *error = nil;
    auto pipeline = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
    if (!pipeline)
        throw std::runtime_error(error ? error.localizedDescription.UTF8String
                                       : "Link sparse tex3/tex7/color pipeline");
    auto imageDescriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                              width:8
                                                                             height:8
                                                                          mipmapped:NO];
    imageDescriptor.storageMode = MTLStorageModeShared;
    imageDescriptor.usage = MTLTextureUsageRenderTarget;
    auto image = [device newTextureWithDescriptor:imageDescriptor];
    require(image != nil, "Allocate sparse varying render target");
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = image;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto queue = [device newCommandQueue];
    auto command = [queue commandBuffer];
    auto encoder = [command renderCommandEncoderWithDescriptor:pass];
    [encoder setRenderPipelineState:pipeline];
    [encoder setViewport:MTLViewport{0, 0, 8, 8, 0, 1}];
    [encoder setScissorRect:MTLScissorRect{0, 0, 8, 8}];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
    [command commit];
    [command waitUntilCompleted];
    require(command.status == MTLCommandBufferStatusCompleted, "Execute sparse varying GPU regression");
    uint32_t pixel = 0;
    [image getBytes:&pixel bytesPerRow:4 fromRegion:MTLRegionMake2D(4, 4, 1, 1) mipmapLevel:0];
    if (pixel != 0xffbf8040) {
        std::fprintf(stderr, "Sparse varying pixel got=%08x expected=ffbf8040\n", pixel);
        throw std::runtime_error("Sparse vertex outputs lost original UV/color locations");
    }
    std::fprintf(
        stderr,
        "[MetalVaryings] PASS active sparse reflection, unknown fallback, tex3/tex7/color GPU pixel.\n");
}
} // namespace
int main() {
    @autoreleasepool {
        [NSApplication sharedApplication];
        try {
            const auto count = DarkRecomp::EnginePreviewMetal::validateShaders();
            validateGeneratedFragmentPrecision();
            runMetalMaskedPrecisionTests();
            runMetalContractOffHelperTests();
            validateVaryingMasks();
            DarkRecomp::MetalUniformActivityRegression::run();
            DarkRecomp::MetalRsqrtRegression::run();
            DarkRecomp::MetalRsqrtImageRegression::run();
            for (const auto &result : DarkRecomp::MetalBCRegression::run())
                if (!result.conformant())
                    throw std::runtime_error("Native BC sampling exceeded original format conformance bounds");
            if (count < 161) {
                std::fprintf(stderr, "Missing original shader permutations: %u\n", count);
                return 1;
            }
            return 0;
        } catch (const std::exception &e) {
            std::fprintf(stderr, "Native Metal shader regression: %s\n", e.what());
            return 1;
        }
    }
}
