#pragma once
// Standalone numeric diagnostic. It does not enable native BC in the renderer.
// Compare float samples, byte rounding and the real /255 alpha-test thresholds
// before deciding whether the original-hardware interpretation is acceptable.
#include "bc_texture_fixtures.h"
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <limits>

namespace DarkRecomp::MetalBCRegression {
using namespace BCTextureFixtures;
struct alignas(16) Sample {
    std::array<float,4> native{},expanded{};
    uint32_t thresholds=0,comparisons=0,firstReference=0,nativeMask=0,expandedMask=0;
    uint32_t padding[3]{};
};
static_assert(sizeof(Sample)==64);
struct Summary {
    uint64_t texels=0,rgbFloatDifferences=0,alphaFloatDifferences=0;
    uint64_t rgbByteDifferences=0,alphaByteDifferences=0;
    uint64_t expandedHostFloatDifferences=0;
    uint64_t alphaThresholdDifferences=0,alphaComparisonDifferences=0;
    uint64_t referenceChannelChecks=0,exactZeroOneChecks=0,exactZeroOneViolations=0;
    uint64_t rgbBoundViolations=0,alphaBoundViolations=0,alphaEndpointViolations=0;
    double maxRgbLsb=0,maxAlphaLsb=0;
    double worstReferenceErrorRatio=0;
    bool exact() const noexcept {return !rgbFloatDifferences&&!alphaFloatDifferences&&!alphaComparisonDifferences;}
    bool conformant() const noexcept {
        return !exactZeroOneViolations&&!rgbBoundViolations&&!alphaBoundViolations&&!alphaEndpointViolations;
    }
};
inline constexpr const char* referenceSpec=
    "https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm#BCErrorTolerance";
struct Reference {
    std::array<double,4> value{},limit{};
    bool alphaEndpoint=false;
};
// Independent normalized reference, not the current CPU-floor RGBA decoder.
// BC1/3: D3D11.3 sections19.5.2/.3/.6/.8; alpha modes19.5.9.
// Endpoint normalization obeys3.2.3.2/.5; interpolation retains precision.
inline Reference referenceBlock(std::span<const uint8_t> block,OriginalBCFormat format,unsigned texel) {
    const bool bc3=format==OriginalBCFormat::bc3;
    require(texel<16&&block.size()==(bc3?16:8),"Invalid BC reference block");
    const auto* colors=block.data()+(bc3?8:0);
    const uint16_t c0=uint16_t(colors[0])|(uint16_t(colors[1])<<8);
    const uint16_t c1=uint16_t(colors[2])|(uint16_t(colors[3])<<8);
    const uint32_t indices=uint32_t(colors[4])|(uint32_t(colors[5])<<8)|
        (uint32_t(colors[6])<<16)|(uint32_t(colors[7])<<24);
    const unsigned code=(indices>>(2*texel))&3;
    Reference ref;
    for(unsigned channel=0;channel<3;++channel) {
        const unsigned bits=channel==1?6:5,shift=channel==0?11:channel==1?5:0;
        const unsigned mask=(1u<<bits)-1,q0=(c0>>shift)&mask,q1=(c1>>shift)&mask;
        const auto promote=[bits](unsigned q){return (q<<(8-bits))|(q>>(2*bits-8));};
        const double original0=float(q0)/float(mask),original1=float(q1)/float(mask);
        const double promoted0=float(promote(q0))/255.0f,promoted1=float(promote(q1))/255.0f;
        ref.limit[channel]=1.0/255.0+0.03*std::max(std::abs(original0-original1),std::abs(promoted0-promoted1));
        if(code<2)ref.value[channel]=code?promoted1:promoted0;
        else if(bc3||c0>c1)ref.value[channel]=code==2?(2*promoted0+promoted1)/3:(promoted0+2*promoted1)/3;
        else ref.value[channel]=code==2?(promoted0+promoted1)/2:0;
    }
    ref.value[3]=!bc3&&c0<=c1&&code==3?0:1;
    ref.limit[3]=1.0/255.0;
    if(bc3) {
        const double a0=float(block[0])/255.0f,a1=float(block[1])/255.0f;
        uint64_t alphaBits=0;for(unsigned i=0;i<6;++i)alphaBits|=uint64_t(block[i+2])<<(8*i);
        const unsigned alphaCode=(alphaBits>>(3*texel))&7;
        ref.alphaEndpoint=alphaCode<2;
        if(alphaCode<2)ref.value[3]=alphaCode?a1:a0;
        else if(block[0]>block[1])ref.value[3]=((8-alphaCode)*a0+(alphaCode-1)*a1)/7;
        else if(alphaCode<6)ref.value[3]=((6-alphaCode)*a0+(alphaCode-1)*a1)/5;
        else ref.value[3]=alphaCode==6?0:1;
        ref.limit[3]+=0.03*std::abs(a0-a1);
    }
    return ref;
}
struct Atlas {
    OriginalBCFormat format;
    std::vector<uint8_t> blocks,rgba;
    std::vector<std::array<uint16_t,4>> cases; // color0,color1,alpha0,alpha1
    explicit Atlas(OriginalBCFormat f):format(f) {
        // Every BC1 palette index, transparent index3, both endpoint orders,
        // equal endpoints, and nontrivial565 channel interpolation.
        constexpr std::array<std::array<uint16_t,2>,8> colors{{
            {0xf800,0x07e0},{0x001f,0xf800},{0x1367,0xaffe},{0xaffe,0x1367},
            {0x1234,0x1234},{0xffff,0x0000},{0x0000,0xffff},{0x0821,0x1042}}};
        constexpr std::array<std::array<uint8_t,2>,11> alpha{{
            {255,0},{0,255},{253,17},{17,253},{128,127},{127,128},
            {127,127},{1,0},{0,1},{255,254},{254,255}}};
        // Fixed byte oracles, independent of decodeColorBlocks. Deliberately
        // retain its integer-floor interpretation for comparison to hardware.
        constexpr uint8_t palette[2][8][4][4]{
          {
            {{255,0,0,255},{0,255,0,255},{170,85,0,255},{85,170,0,255}},
            {{0,0,255,255},{255,0,0,255},{127,0,127,255},{0,0,0,0}},
            {{16,109,57,255},{173,255,247,255},{94,182,152,255},{0,0,0,0}},
            {{173,255,247,255},{16,109,57,255},{120,206,183,255},{68,157,120,255}},
            {{16,69,165,255},{16,69,165,255},{16,69,165,255},{0,0,0,0}},
            {{255,255,255,255},{0,0,0,255},{170,170,170,255},{85,85,85,255}},
            {{0,0,0,255},{255,255,255,255},{127,127,127,255},{0,0,0,0}},
            {{8,4,8,255},{16,8,16,255},{12,6,12,255},{0,0,0,0}}
          },{
            {{255,0,0,255},{0,255,0,255},{170,85,0,255},{85,170,0,255}},
            {{0,0,255,255},{255,0,0,255},{85,0,170,255},{170,0,85,255}},
            {{16,109,57,255},{173,255,247,255},{68,157,120,255},{120,206,183,255}},
            {{173,255,247,255},{16,109,57,255},{120,206,183,255},{68,157,120,255}},
            {{16,69,165,255},{16,69,165,255},{16,69,165,255},{16,69,165,255}},
            {{255,255,255,255},{0,0,0,255},{170,170,170,255},{85,85,85,255}},
            {{0,0,0,255},{255,255,255,255},{85,85,85,255},{170,170,170,255}},
            {{8,4,8,255},{16,8,16,255},{10,5,10,255},{13,6,13,255}}
          }};
        constexpr uint8_t alphaPalette[11][8]{
            {255,0,218,182,145,109,72,36},{0,255,51,102,153,204,0,255},
            {253,17,219,185,151,118,84,50},{17,253,64,111,158,205,0,255},
            {128,127,127,127,127,127,127,127},{127,128,127,127,127,127,0,255},
            {127,127,127,127,127,127,0,255},{1,0,0,0,0,0,0,0},
            {0,1,0,0,0,0,0,255},{255,254,254,254,254,254,254,254},
            {254,255,254,254,254,254,0,255}};
        Upload source(f);
        const unsigned bytes=f==OriginalBCFormat::bc1?8:16;
        auto* header=source.memory.data()+source.image(0,0);
        be32(header+16,4);be32(header+20,4);be32(header+12,bytes+16);
        auto* stream=source.memory.data()+source.allocation(0,0);
        le32(stream+4,bytes);
        for(unsigned color=0;color<colors.size();++color)for(unsigned a=0;a<(bytes==8?1:alpha.size());++a) {
            const auto& endpoints=colors[color];
            auto* block=stream+16;
            if(bytes==16)alphaBlock(block,alpha[a][0],alpha[a][1]);
            colorBlock(block+(bytes==16?8:0),endpoints[0],endpoints[1]);
            ColorImage decoded;
            require(!Native::decodeUploadImage(source.memory.data(),source.image(0,0),
                    source.allocation(0,0)+16,decoded),"BC numeric fixture CImage decode failed");
            require(decoded.valid()&&decoded.originalBC.value&&decoded.originalBC.value->levels[0].size()==bytes,
                    "BC numeric fixture lacks authentic original source blocks");
            for(unsigned i=0;i<16;++i)for(unsigned c=0;c<4;++c) {
                const auto expected=c==3&&bytes==16?alphaPalette[a][i%8]:palette[bytes==16][color][i%4][c];
                require(decoded.pixels[i*4+c]==expected,"BC CImage decode differs from independent byte palette oracle");
            }
            blocks.insert(blocks.end(),block,block+bytes);
            rgba.insert(rgba.end(),decoded.pixels.begin(),decoded.pixels.end());
            cases.push_back({endpoints[0],endpoints[1],uint16_t(bytes==16?alpha[a][0]:0),
                             uint16_t(bytes==16?alpha[a][1]:0)});
        }
    }
};
inline NSString* shaderSource() {
    return @R"(#include <metal_stdlib>
using namespace metal;
struct Result {float4 nativeColor,expandedColor;uint thresholds,comparisons,firstReference,nativeMask,expandedMask;uint padding0,padding1,padding2;};
uint comparisonMask(float a,float r) {
    return uint(a<r)|(uint(a==r)<<1)|(uint(a<=r)<<2)|(uint(a>r)<<3)|(uint(a!=r)<<4)|(uint(a>=r)<<5);
}
kernel void compareBC(texture2d<float,access::sample> original [[texture(0)]],
    texture2d<float,access::sample> expanded [[texture(1)]],device Result* output [[buffer(0)]],
    device const float* references [[buffer(1)]],uint2 p [[thread_position_in_grid]]) {
    if(p.x>=original.get_width()||p.y>=original.get_height())return;
    constexpr sampler point(coord::normalized,address::clamp_to_edge,filter::nearest,mip_filter::none);
    float2 uv=(float2(p)+0.5f)/float2(original.get_width(),original.get_height());
    Result r={};r.nativeColor=original.sample(point,uv,level(0));r.expandedColor=expanded.sample(point,uv,level(0));
    for(uint i=0;i<258;++i) {
        uint n=comparisonMask(r.nativeColor.a,references[i]),e=comparisonMask(r.expandedColor.a,references[i]);
        if(n!=e) {if(!r.thresholds){r.firstReference=i<257?i:65535;r.nativeMask=n;r.expandedMask=e;}
            ++r.thresholds;r.comparisons+=popcount(n^e);}
    }
    output[p.y*original.get_width()+p.x]=r;
})";
}
inline unsigned quantize(float value) {
    return unsigned(std::clamp(std::lround(double(value)*255),0l,255l));
}
inline Summary compare(id<MTLDevice> device,id<MTLCommandQueue> queue,id<MTLComputePipelineState> pipeline,
                       const Atlas& source) {
    const unsigned height=unsigned(source.cases.size())*4,bytes=source.format==OriginalBCFormat::bc1?8:16;
    auto descriptor=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:
        source.format==OriginalBCFormat::bc1?MTLPixelFormatBC1_RGBA:MTLPixelFormatBC3_RGBA
        width:4 height:height mipmapped:NO];
    descriptor.storageMode=MTLStorageModeShared;descriptor.usage=MTLTextureUsageShaderRead;
    id<MTLTexture> original=[device newTextureWithDescriptor:descriptor];
    descriptor.pixelFormat=MTLPixelFormatRGBA8Unorm;
    id<MTLTexture> expanded=[device newTextureWithDescriptor:descriptor];
    require(original&&expanded,"Cannot allocate native/expanded BC diagnostic textures");
    const auto region=MTLRegionMake2D(0,0,4,height);
    [original replaceRegion:region mipmapLevel:0 withBytes:source.blocks.data() bytesPerRow:bytes];
    [expanded replaceRegion:region mipmapLevel:0 withBytes:source.rgba.data() bytesPerRow:16];
    std::array<float,258> references{};
    // These are computed on the CPU exactly like the production Alpha uniform,
    // then uploaded. A GPU divide could otherwise introduce a different ULP.
    for(unsigned raw=0;raw<=256;++raw)references[raw]=float(raw)/255.0f;
    references.back()=65535.0f/255.0f;
    id<MTLBuffer> refs=[device newBufferWithBytes:references.data() length:sizeof(references)
        options:MTLResourceStorageModeShared];
    id<MTLBuffer> results=[device newBufferWithLength:size_t(height)*4*sizeof(Sample) options:MTLResourceStorageModeShared];
    require(refs&&results,"Cannot allocate BC diagnostic readback");
    id<MTLCommandBuffer> command=[queue commandBuffer];id<MTLComputeCommandEncoder> encoder=[command computeCommandEncoder];
    [encoder setComputePipelineState:pipeline];[encoder setTexture:original atIndex:0];[encoder setTexture:expanded atIndex:1];
    [encoder setBuffer:results offset:0 atIndex:0];[encoder setBuffer:refs offset:0 atIndex:1];
    [encoder dispatchThreads:MTLSizeMake(4,height,1) threadsPerThreadgroup:MTLSizeMake(4,4,1)];
    [encoder endEncoding];[command commit];[command waitUntilCompleted];
    require(command.status==MTLCommandBufferStatusCompleted,"BC diagnostic GPU command failed");
    const auto* samples=static_cast<const Sample*>(results.contents);Summary report;bool printedAlpha=false,printedBound=false;
    for(unsigned pixel=0;pixel<height*4;++pixel) {
        const auto& sample=samples[pixel];++report.texels;
        const auto ref=referenceBlock(std::span<const uint8_t>(source.blocks.data()+(pixel/16)*bytes,bytes),
                                      source.format,pixel%16);
        for(unsigned c=0;c<4;++c) {
            require(std::isfinite(sample.native[c])&&std::isfinite(sample.expanded[c]),"BC sample was not finite");
            const bool different=std::bit_cast<uint32_t>(sample.native[c])!=std::bit_cast<uint32_t>(sample.expanded[c]);
            const bool byteDifferent=quantize(sample.native[c])!=quantize(sample.expanded[c]);
            const float host=float(source.rgba[pixel*4+c])/255.0f;
            report.expandedHostFloatDifferences+=std::bit_cast<uint32_t>(host)!=std::bit_cast<uint32_t>(sample.expanded[c]);
            require(quantize(sample.expanded[c])==source.rgba[pixel*4+c],"Expanded GPU point sample changed the CPU byte oracle");
            const double lsb=std::abs(double(sample.native[c])-sample.expanded[c])*255;
            const double error=std::abs(double(sample.native[c])-ref.value[c]);
            ++report.referenceChannelChecks;
            report.worstReferenceErrorRatio=std::max(report.worstReferenceErrorRatio,error/ref.limit[c]);
            if(ref.value[c]==0||ref.value[c]==1) {
                ++report.exactZeroOneChecks;
                report.exactZeroOneViolations+=sample.native[c]!=ref.value[c];
            }
            if(error>=ref.limit[c]) {
                if(c==3)++report.alphaBoundViolations;else ++report.rgbBoundViolations;
                if(!printedBound) {
                    std::printf("[BCNumeric] first spec bound violation: format=%u case=%u pixel=%u channel=%u "
                        "native=%.12g reference=%.12g error_LSB=%.12g bound_LSB=%.12g\n",
                        unsigned(source.format),pixel/16,pixel%16,c,double(sample.native[c]),ref.value[c],error*255,ref.limit[c]*255);
                    printedBound=true;
                }
            }
            if(c==3&&ref.alphaEndpoint)report.alphaEndpointViolations+=sample.native[c]!=float(ref.value[c]);
            if(c==3) {report.alphaFloatDifferences+=different;report.alphaByteDifferences+=byteDifferent;
                report.maxAlphaLsb=std::max(report.maxAlphaLsb,lsb);}
            else {report.rgbFloatDifferences+=different;report.rgbByteDifferences+=byteDifferent;
                report.maxRgbLsb=std::max(report.maxRgbLsb,lsb);}
        }
        const auto& inputs=source.cases[pixel/16];
        report.alphaThresholdDifferences+=sample.thresholds;report.alphaComparisonDifferences+=sample.comparisons;
        if(sample.thresholds&&!printedAlpha) {
            std::printf("[BCNumeric] first alpha comparison difference: format=%u case=%u pixel=%u endpoints=%u,%u "
                "native=%.9g expanded=%.9g rawReference=%u nativeMask=%02x expandedMask=%02x\n",
                unsigned(source.format),pixel/16,pixel%16,unsigned(inputs[2]),unsigned(inputs[3]),
                double(sample.native[3]),double(sample.expanded[3]),sample.firstReference,sample.nativeMask,sample.expandedMask);
            printedAlpha=true;
        }
    }
    std::printf("[BCNumeric] format=%u cases=%zu texels=%llu RGBfloatDifferent=%llu AlphafloatDifferent=%llu "
        "RGBbyteDifferent=%llu AlphabyteDifferent=%llu maxRGB_LSB=%.9g maxAlpha_LSB=%.9g "
        "alphaThresholdDifferences=%llu alphaComparisonDifferences=%llu expandedVsHostFloatDifferent=%llu "
        "byteAndFloatExact=%s nativeAllocated=%llu expandedAllocated=%llu\n",
        unsigned(source.format),source.cases.size(),report.texels,report.rgbFloatDifferences,report.alphaFloatDifferences,
        report.rgbByteDifferences,report.alphaByteDifferences,report.maxRgbLsb,report.maxAlphaLsb,
        report.alphaThresholdDifferences,report.alphaComparisonDifferences,report.expandedHostFloatDifferences,report.exact()?"yes":"NO",
        uint64_t(original.allocatedSize),uint64_t(expanded.allocatedSize));
    std::printf("[BCConformance] format=%u referenceChannels=%llu exactZeroOneChecks=%llu exactZeroOneViolations=%llu "
        "RGBboundViolations=%llu AlphaboundViolations=%llu alphaEndpointViolations=%llu worstErrorToBound=%.12g conforms=%s source=%s\n",
        unsigned(source.format),report.referenceChannelChecks,report.exactZeroOneChecks,report.exactZeroOneViolations,
        report.rgbBoundViolations,report.alphaBoundViolations,report.alphaEndpointViolations,
        report.worstReferenceErrorRatio,report.conformant()?"yes":"NO",referenceSpec);
    return report;
}
inline std::array<Summary,2> run() {
    @autoreleasepool {
        id<MTLDevice> device=MTLCreateSystemDefaultDevice();require(bool(device),"No native Metal device for BC numeric diagnostic");
        require(device.supportsBCTextureCompression,"Metal device does not support original BC texture compression");
        std::printf("[BCNumeric] device=%s supportsBC=%u fastMath=OFF pointSampling=YES\n",device.name.UTF8String,
                    unsigned(device.supportsBCTextureCompression));
        auto options=[MTLCompileOptions new];options.fastMathEnabled=NO;
        NSError* error=nil;auto library=[device newLibraryWithSource:shaderSource() options:options error:&error];
        if(!library)throw std::runtime_error(error.localizedDescription.UTF8String?error.localizedDescription.UTF8String:"BC Metal compile failed");
        auto pipeline=[device newComputePipelineStateWithFunction:[library newFunctionWithName:@"compareBC"] error:&error];
        if(!pipeline)throw std::runtime_error(error.localizedDescription.UTF8String?error.localizedDescription.UTF8String:"BC Metal pipeline failed");
        auto queue=[device newCommandQueue];require(bool(queue),"Cannot create BC diagnostic queue");
        return {compare(device,queue,pipeline,Atlas(OriginalBCFormat::bc1)),
                compare(device,queue,pipeline,Atlas(OriginalBCFormat::bc3))};
    }
}
} // namespace DarkRecomp::MetalBCRegression
