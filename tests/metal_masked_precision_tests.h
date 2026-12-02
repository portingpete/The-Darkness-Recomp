#pragma once
#include "engine_world_fragments.generated.h"
#include "renderer/metal/shader_translation.h"
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <string_view>

namespace DarkRecomp::MetalMaskedPrecisionRegression {
inline void require(bool value,const char* reason) {if(!value)throw std::runtime_error(reason);}
inline void run() {
    id<MTLDevice> device=MTLCreateSystemDefaultDevice();require(bool(device),"Create masked-precision Metal device");
    auto queue=[device newCommandQueue];require(bool(queue),"Create masked-precision command queue");
    auto compile=[&](const Metal::TranslatedShader& shader) {
        auto options=[MTLCompileOptions new];options.fastMathEnabled=NO;options.preserveInvariance=YES;
        NSError* error=nil;
        auto library=[device newLibraryWithSource:[NSString stringWithUTF8String:shader.source.c_str()]
                                         options:options error:&error];
        if(!library)throw std::runtime_error(error?error.localizedDescription.UTF8String:"Compile masked-precision MSL");
        auto function=[library newFunctionWithName:[NSString stringWithUTF8String:shader.entry.c_str()]];
        require(bool(function),"Find masked-precision shader entry");return function;
    };
    const auto vertex=compile(Metal::translateHlsl(R"(
float4 vertexMain(uint id:SV_VertexID):SV_Position {
    return float4(id==1?3:-1,id==2?3:-1,.5,1);
})","vertexMain",true));
    std::array<std::array<float,4>,256> uniforms{};
    uniforms[0].fill(std::bit_cast<float>(uint32_t(0x3f800001))); // 1+2^-23
    uniforms[1].fill(std::bit_cast<float>(uint32_t(0x3f7ffffe))); // 1-2^-23
    uniforms[2].fill(-1);uniforms[3]={.25f,.5f,.75f,1};
    auto constants=[device newBufferWithBytes:uniforms.data() length:sizeof(uniforms) options:MTLResourceStorageModeShared];
    require(bool(constants),"Allocate masked-precision uniforms");
    auto descriptor=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
        width:1 height:1 mipmapped:NO];
    descriptor.storageMode=MTLStorageModeShared;descriptor.usage=MTLTextureUsageRenderTarget;
    auto target=[device newTextureWithDescriptor:descriptor];require(bool(target),"Allocate unquantized precision target");
    auto sample=[&](const Metal::TranslatedShader& fragment,const char* label) {
        auto state=[MTLRenderPipelineDescriptor new];state.vertexFunction=vertex;state.fragmentFunction=compile(fragment);
        state.colorAttachments[0].pixelFormat=MTLPixelFormatRGBA32Float;
        NSError* error=nil;auto pipeline=[device newRenderPipelineStateWithDescriptor:state error:&error];
        if(!pipeline)throw std::runtime_error(error?error.localizedDescription.UTF8String:"Link masked-precision pipeline");
        auto pass=[MTLRenderPassDescriptor renderPassDescriptor];pass.colorAttachments[0].texture=target;
        pass.colorAttachments[0].loadAction=MTLLoadActionClear;pass.colorAttachments[0].storeAction=MTLStoreActionStore;
        pass.colorAttachments[0].clearColor=MTLClearColorMake(-4,-4,-4,-4);
        auto command=[queue commandBuffer];command.label=[NSString stringWithUTF8String:label];
        auto encoder=[command renderCommandEncoderWithDescriptor:pass];[encoder setRenderPipelineState:pipeline];
        [encoder setViewport:MTLViewport{0,0,1,1,0,1}];[encoder setScissorRect:MTLScissorRect{0,0,1,1}];
        [encoder setFragmentBuffer:constants offset:0 atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];[encoder endEncoding];
        [command commit];[command waitUntilCompleted];
        require(command.status==MTLCommandBufferStatusCompleted,"Execute masked-precision GPU fixture");
        std::array<float,4> result{};
        [target getBytes:result.data() bytesPerRow:sizeof(result) fromRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:0];
        return result;
    };
    // Positive control: the same GPU/target must expose the fused residual.
    // Inputs are uniforms, so neither generator nor compiler can fold them.
    const auto fused=Metal::translateHlsl(R"(
cbuffer Inputs:register(b0){float4 env[256];}
float4 pixelMain():SV_Target{return mad(env[0],env[1],env[2]);}
)","pixelMain",false);
    const auto fusedBody=fused.source.substr(fused.source.find("fragment "));
    require(fusedBody.find("fma(")!=std::string::npos,"Explicit MAD control lost its fused operation");
    const auto fusedResult=sample(fused,"explicit-fma-control");
    const auto fusedExpected=std::bit_cast<uint32_t>(-std::ldexp(1.0f,-46));
    for(float lane:fusedResult)require(std::bit_cast<uint32_t>(lane)==fusedExpected,
            "RGBA32Float control failed to preserve the negative fused cancellation residual");
    unsigned cases=0;
    for(const auto& fixture:MetalPrecisionFixtures::cases) {
        // Each source is produced by the real ARB lowering and contains one
        // MAD; no unrelated sampleScale/arithmetic helpers can satisfy this.
        const auto translated=Metal::translateHlsl(fixture.source,"pixelMain",false);
        const auto body=translated.source.substr(translated.source.find("fragment "));
        require(body.find("spvFMul(")!=std::string::npos&&body.find("spvFAdd(")!=std::string::npos,
                "Generated masked MAD lost its NoContraction multiply/add barriers");
        require(body.find("fma(")==std::string::npos,"Original masked MAD became an explicit fused operation");
        const auto observed=sample(translated,fixture.name);
        for(unsigned lane=0;lane<4;++lane) {
            const float expected=(fixture.laneMask&(1u<<lane))?0:uniforms[fixture.alias?0:3][lane];
            if(std::bit_cast<uint32_t>(observed[lane])!=std::bit_cast<uint32_t>(expected)) {
                std::fprintf(stderr,"[MetalMaskedPrecision] %s lane%u got=%08x expected=%08x\n",fixture.name,lane,
                    std::bit_cast<uint32_t>(observed[lane]),std::bit_cast<uint32_t>(expected));
                throw std::runtime_error("Masked MAD changed split rounding, alias lanes, SAT or KIL zero-survival");
            }
        }
        ++cases;
    }
    std::printf("[MetalMaskedPrecision] %u generated masked/alias/SAT/KIL cases preserve split0; explicit FMA control=-2^-46.\n",cases);
}
} // namespace DarkRecomp::MetalMaskedPrecisionRegression
inline void runMetalMaskedPrecisionTests(){DarkRecomp::MetalMaskedPrecisionRegression::run();}
