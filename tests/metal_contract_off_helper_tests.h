#pragma once
#include "engine_world_fragments.generated.h"
#include "renderer/metal/shader_translation.h"
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace DarkRecomp::MetalContractOffHelperRegression {
using Bits = std::array<uint32_t, 4>;
struct Input {std::array<float, 4> a, b, c;};
inline void require(bool value, const char *reason) {if (!value) throw std::runtime_error(reason);}
inline bool nan(uint32_t bits) {return (bits & 0x7f800000u) == 0x7f800000u && (bits & 0x7fffffu);}

inline void checkOnlyHelperAnnotationsChanged(const Metal::TranslatedShader &baseline,
                                             const Metal::TranslatedShader &candidate) {
    require(baseline.entry == candidate.entry && baseline.textures == candidate.textures &&
            baseline.cubes == candidate.cubes && baseline.varyingMask == candidate.varyingMask,
            "Fragment arithmetic policy changed reflection or entrypoint");
    std::string restored = candidate.source;
    unsigned changed = 0;
    for (const char *name : {"spvFAdd", "spvFSub", "spvFMul"}) {
        const std::string replacement = "inline T " + std::string(name) +
            "(T l, T r)\n{\n#pragma METAL fp contract(off)";
        const auto at = restored.find(replacement);
        if (at == std::string::npos) continue;
        restored.replace(at, replacement.size(), "[[clang::optnone]] T " + std::string(name) +
                                                "(T l, T r)\n{");
        ++changed;
    }
    require(restored == baseline.source && changed == candidate.contractOffHelperCount,
            "Policy changed helper arithmetic, matrix helpers, or unrelated shader source");
}

inline void run() {
    constexpr Metal::TranslationOptions enabled{.fragmentContractOffHelpers = true};
    const std::string vertexHlsl = R"(
float4 vertexMain(uint id:SV_VertexID):SV_Position{return float4(id==1?3:-1,id==2?3:-1,.5,1);}
)";
    const auto vertex = Metal::translateHlsl(vertexHlsl, "vertexMain", true);
    const auto vertexAgain = Metal::translateHlsl(vertexHlsl, "vertexMain", true, {});
    require(vertex.source == vertexAgain.source && vertex.contractOffHelperCount == 0,
            "Default vertex translation changed");
    bool rejected = false;
    try {Metal::translateHlsl(vertexHlsl, "vertexMain", true, enabled);}
    catch (const std::runtime_error &) {rejected = true;}
    require(rejected, "Fragment-only helper policy accepted a vertex shader");

    id<MTLDevice> device = MTLCreateSystemDefaultDevice();require(bool(device), "Create helper-policy device");
    auto queue = [device newCommandQueue];require(bool(queue), "Create helper-policy queue");
    auto compile = [&](const Metal::TranslatedShader &shader) {
        auto options = [MTLCompileOptions new];options.fastMathEnabled = NO;options.preserveInvariance = YES;
        NSError *error = nil;
        auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:shader.source.c_str()]
                                            options:options error:&error];
        if (!library) throw std::runtime_error(error ? error.localizedDescription.UTF8String : "Compile helper policy");
        auto function = [library newFunctionWithName:[NSString stringWithUTF8String:shader.entry.c_str()]];
        require(bool(function), "Find helper-policy shader entrypoint");return function;
    };
    const auto vertexFunction = compile(vertex);
    auto pipeline = [&](const Metal::TranslatedShader &shader) {
        auto desc = [MTLRenderPipelineDescriptor new];desc.vertexFunction = vertexFunction;
        desc.fragmentFunction = compile(shader);desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
        NSError *error = nil;auto result = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!result) throw std::runtime_error(error ? error.localizedDescription.UTF8String : "Link helper policy");
        return result;
    };
    auto sample = [&](id<MTLRenderPipelineState> state, id<MTLBuffer> buffer, unsigned width) {
        auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                      width:width height:1 mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;desc.usage = MTLTextureUsageRenderTarget;
        auto target = [device newTextureWithDescriptor:desc];require(bool(target), "Allocate helper float target");
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(-4, -4, -4, -4);
        auto command = [queue commandBuffer];auto encoder = [command renderCommandEncoderWithDescriptor:pass];
        [encoder setRenderPipelineState:state];[encoder setViewport:MTLViewport{0,0,double(width),1,0,1}];
        [encoder setScissorRect:MTLScissorRect{0,0,width,1}];[encoder setFragmentBuffer:buffer offset:0 atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];[encoder endEncoding];
        [command commit];[command waitUntilCompleted];
        require(command.status == MTLCommandBufferStatusCompleted, "Execute helper-policy GPU fixture");
        std::vector<Bits> result(width);
        [target getBytes:result.data() bytesPerRow:width*sizeof(Bits) fromRegion:MTLRegionMake2D(0,0,width,1) mipmapLevel:0];
        return result;
    };
    unsigned checks = 0;
    auto compare = [&](const std::vector<Bits> &a, const std::vector<Bits> &b, const char *name) {
        require(a.size() == b.size(), "Helper-policy output dimensions differ");
        for (size_t pixel=0; pixel<a.size(); ++pixel) for (unsigned lane=0; lane<4; ++lane) {
            ++checks;
            if (a[pixel][lane] == b[pixel][lane] || (nan(a[pixel][lane]) && nan(b[pixel][lane]))) continue;
            std::fprintf(stderr,"[MetalContractOff] %s pixel%zu lane%u baseline=%08x candidate=%08x\n",
                         name,pixel,lane,a[pixel][lane],b[pixel][lane]);
            throw std::runtime_error("Optimized fragment helpers changed float bits or NaN classification");
        }
    };
    std::vector<Input> inputs;
    auto add = [&](uint32_t a,uint32_t b,uint32_t c) {
        Input value;value.a.fill(std::bit_cast<float>(a));value.b.fill(std::bit_cast<float>(b));
        value.c.fill(std::bit_cast<float>(c));inputs.push_back(value);
    };
    add(0x3f800001,0x3f7ffffe,0xbf800000); // split +0; fused -2^-46.
    for (uint32_t a:{0u,0x80000000u,0x3f800000u,0xbf800000u})
        for (uint32_t b:{0u,0x80000000u,0x3f800000u,0xbf800000u})
            for (uint32_t c:{0u,0x80000000u,0x3f800000u,0xbf800000u}) add(a,b,c);
    for (uint32_t a:{1u,0x80000001u,0x007fffffu,0x807fffffu,0x00800000u,0x80800000u,
                     0x7f7fffffu,0xff7fffffu,0x7f800000u,0xff800000u,0x7fc12345u,0xffc23456u})
        for (uint32_t b:{0u,0x3f000000u,0x3f800000u,0x40000000u,0xbf800000u}) {add(a,b,0);add(a,b,a^0x80000000u);}
    add(0x3fa00000,0x40100000,0xbeaaaaab);add(0x3f800001,0x3f800001,0xbf800002);
    for (size_t i=1;i<inputs.size();++i) {
        inputs[i].a[1]=inputs[(i+1)%inputs.size()].a[0];inputs[i].b[2]=inputs[(i+7)%inputs.size()].b[0];
        inputs[i].c[3]=inputs[(i+13)%inputs.size()].c[0];
    }
    require(inputs.size() < 256, "Helper input constant budget");
    std::array<Input,256> constants{};std::copy(inputs.begin(),inputs.end(),constants.begin());
    auto buffer = [device newBufferWithBytes:constants.data() length:sizeof(constants) options:MTLResourceStorageModeShared];
    const std::string prefix = "struct InputCase{float4 a;float4 b;float4 c;};"
        "cbuffer Inputs:register(b0){InputCase data[256];}"
        "float4 pixelMain(float4 position:SV_Position):SV_Target{InputCase x=data[(uint)position.x];";
    std::vector<std::pair<std::string,std::string>> bodies{
        {"vectorMad","precise float4 p=x.a*x.b;precise float4 r=p+x.c;return r;"},
        {"vectorSub","precise float4 p=x.a*x.b;precise float4 r=p-x.c;return r;"},
        {"nestedMad","precise float4 p=x.a*x.b;precise float4 r=p+x.c;precise float4 q=r*x.a;precise float4 s=q+x.b;return s;"}};
    for (const char *operation:{"+","-"}) {
        std::string body;
        for (char lane:std::string("xyzw")) body += "precise float p"+std::string(1,lane)+"=x.a."+lane+
            "*x.b."+lane+";precise float r"+lane+"=p"+lane+operation+"x.c."+lane+";";
        bodies.emplace_back(std::string(operation)=="+"?"scalarMad":"scalarSub",body+"return float4(rx,ry,rz,rw);");
    }
    const auto fused = Metal::translateHlsl(prefix+"return mad(x.a,x.b,x.c);}","pixelMain",false,enabled);
    require(fused.contractOffHelperCount == 0, "Explicit fused positive control should have no transformed helpers");
    const auto fusedObserved=sample(pipeline(fused),buffer,unsigned(inputs.size()));
    for (auto lane:fusedObserved[0])
        require(lane == 0xa8800000u, "Fused control must expose -2^-46 in RGBA32Float");
    for (const auto &[name,body]:bodies) {
        const auto source=prefix+body+"}";
        const auto baseline=Metal::translateHlsl(source,"pixelMain",false);
        const auto candidate=Metal::translateHlsl(source,"pixelMain",false,enabled);
        require(candidate.contractOffHelperCount>=2,"Precise production translation omitted helper policy");
        checkOnlyHelperAnnotationsChanged(baseline,candidate);
        auto a=sample(pipeline(baseline),buffer,unsigned(inputs.size()));
        auto b=sample(pipeline(candidate),buffer,unsigned(inputs.size()));
        if(name=="vectorMad"||name=="scalarMad")for(auto lane:a[0])require(lane==0,"Original MAD lost split +0");
        compare(a,b,name.c_str());
        if(name=="vectorMad") {
            auto malformed=baseline.source;auto at=malformed.find("return fma(l, r, T(0));");
            require(at!=std::string::npos,"Find pinned multiply body for rejection regression");
            malformed.replace(at,std::string("return fma(l, r, T(0));").size(),"return fma(l, r, T(1));");
            const auto unchanged=malformed;bool failed=false;
            try{Metal::Detail::applyFragmentContractOffHelpers(malformed);}catch(const std::runtime_error&){failed=true;}
            require(failed&&malformed==unchanged,"Unexpected helper shape must fail before any source mutation");
        }
    }
    // Actual ARB-generated masked stores, including alias, saturation and kill.
    std::array<std::array<float,4>,256> env{};
    for(const auto &fixture:MetalPrecisionFixtures::cases) {
        const auto baseline=Metal::translateHlsl(fixture.source,"pixelMain",false);
        const auto candidate=Metal::translateHlsl(fixture.source,"pixelMain",false,enabled);
        checkOnlyHelperAnnotationsChanged(baseline,candidate);
        auto a=pipeline(baseline),b=pipeline(candidate);
        for(unsigned phase=0;phase<3;++phase){
            env[0].fill(std::bit_cast<float>(uint32_t(0x3f800001)));env[1].fill(std::bit_cast<float>(uint32_t(0x3f7ffffe)));
            env[2].fill(phase==0?-1.0f:phase==1?-2.0f:0.0f);env[3]={.25f,.5f,.75f,1};
            auto values=[device newBufferWithBytes:env.data() length:sizeof(env) options:MTLResourceStorageModeShared];
            compare(sample(a,values,1),sample(b,values,1),fixture.name);
        }
    }
    const auto actualLf=Metal::translateHlsl(XRShader_FP20_LFSource,"pixelMain",false);
    const auto actualLfCandidate=Metal::translateHlsl(XRShader_FP20_LFSource,"pixelMain",false,enabled);
    checkOnlyHelperAnnotationsChanged(actualLf,actualLfCandidate);
    require(actualLfCandidate.contractOffHelperCount>=2,"Actual LF omitted opt-in helper policy");
    std::fprintf(stderr,"[MetalContractOff] PASS %u production-path float-bit/NaN-class checks; split+0, fused-2^-46; vertex/matrix/arithmetic unchanged.\n",checks);
}
} // namespace DarkRecomp::MetalContractOffHelperRegression
inline void runMetalContractOffHelperTests() {
    if (@available(macOS 15.0, *))
        DarkRecomp::MetalContractOffHelperRegression::run();
    else
        std::fprintf(stderr, "[MetalContractOff] SKIP optional pragma policy: macOS15 required; "
                             "original optnone helpers retained.\n");
}
