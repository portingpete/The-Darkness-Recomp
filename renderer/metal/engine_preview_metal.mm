#include "engine_preview_metal.h"
#include "engine_world_fragments.generated.h"
#include "engine_world_template.generated.h"
#include "geometry_lru.h"
#include "gpu_profiler.h"
#include "uniform_activity.h"
#include "command_timeline.h"
#include "presentation_layout.h"
#include "vertex_constant_arena.h"
#include "vertex_constant_arena_test_access.h"
#include "fragment_bank_test_access.h"
#include "native_display_mrt_test_access.h"
#include "original10_display_mrt_test_access.h"
#include "display_precision_test_access.h"
#include "present_blit_test_access.h"
#include "vertex_prefix_test_access.h"
#include "logical_bloom_dirty_test_access.h"
#include "preclear_stencil_test_access.h"
#include "in_encoder_stencil_test_access.h"
#include "in_encoder_partial_stencil_test_access.h"
#include "inactive_helper_bind_test_access.h"
#include "renderer/engine/display_gamma.h"
#include "renderer/engine/prompt_icons.h"
#include "renderer/engine/scaled_post_filters.h"
#include "renderer/engine/subtitle_font.h"
#include "renderer/engine/world_mesh.h"
#include "renderer/engine/world_vertex_prefix.h"
#include "runtime/native/graphics_settings.h"
#include "runtime/native/input.h"
#include "runtime/native/main_world_cpu_diagnostic.h"
#include "runtime/native/menu_pointer.h"
#include "shader_translation.h"
#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CATransaction.h>
#import <QuartzCore/CABase.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace DarkRecomp {
using namespace ScaledPostFilters;
namespace {
static_assert(MetalUniformActivity::helperCount == MetalWorldCpu::helperCount &&
              MetalUniformActivity::allMask == MetalWorldCpu::helperMask &&
              MetalWorldCpu::vertexClip == 0 && MetalWorldCpu::fragmentScales == 1 &&
              MetalWorldCpu::fragmentAlpha == 2 && MetalWorldCpu::fragmentColorLookup == 3 &&
              MetalWorldCpu::fragmentBloom == 4 && MetalWorldCpu::fragmentShadow == 5 &&
              MetalWorldCpu::fragmentLodBias == 6);
std::runtime_error failure(const char *operation, NSError *error) {
    return std::runtime_error(std::string(operation) + ": " +
                              (error ? error.localizedDescription.UTF8String : "Metal returned nil"));
}
uint32_t word(const uint8_t *p) {
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
// Match the Windows logical readback API. Raw RGB10A2 is retained in GPU
// storage through calibration; this conversion is exclusively a CPU readback.
uint32_t rgba8From10(uint32_t value) {
    const auto channel = [&](unsigned shift) { return (((value >> shift) & 1023) * 255 + 511) / 1023; };
    return channel(0) | (channel(10) << 8) | (channel(20) << 16) | ((value >> 30) * 85 << 24);
}
void decodeDisplayRow(uint8_t *destination, const uint8_t *source, size_t width, MTLPixelFormat format) {
    if (format == MTLPixelFormatRGBA8Unorm) {
        if (destination != source) std::memcpy(destination, source, width * 4);
        return;
    }
    if (format != MTLPixelFormatRGB10A2Unorm)
        throw std::logic_error("Unsupported native display readback format");
    for (size_t x = 0; x != width; ++x) {
        uint32_t packed;
        std::memcpy(&packed, source + x * 4, 4);
        const auto rgba = rgba8From10(packed);
        std::memcpy(destination + x * 4, &rgba, 4);
    }
}
constexpr char nativeShaders[] = R"METAL(
#include <metal_stdlib>
using namespace metal;
struct SimpleVertex {packed_float3 position;packed_float2 uv;packed_float4 color;};
struct SimpleFragment {float4 position [[position]];float2 uv;float4 color;};
vertex SimpleFragment simpleVertex(uint id [[vertex_id]],device const SimpleVertex* vertices [[buffer(16)]],constant float4* projection [[buffer(0)]]) {
    SimpleVertex v=vertices[id];float4 p=float4(v.position,1);
    SimpleFragment f;f.position=p.x*projection[0]+p.y*projection[1]+p.z*projection[2]+p.w*projection[3];
    f.uv=v.uv;f.color=v.color;return f;
}
fragment float4 alphaFragment(SimpleFragment f [[stage_in]],texture2d<float> image [[texture(0)]],sampler s [[sampler(0)]]) {
    return float4(f.color.rgb,f.color.a*image.sample(s,f.uv).r);
}
fragment float4 colorFragment(SimpleFragment f [[stage_in]],texture2d<float> image [[texture(0)]],sampler s [[sampler(0)]]) {
    return image.sample(s,f.uv)*f.color;
}
fragment float4 videoFragment(SimpleFragment f [[stage_in]],texture2d<float> yImage [[texture(0)]],texture2d<float> uvImage [[texture(1)]],sampler s [[sampler(0)]]) {
    float y=yImage.sample(s,f.uv).r;float2 uv=uvImage.sample(s,f.uv).gr-0.5;
    float3 rgb=y*1.164-0.07303529411764706;
    rgb+=float3(1.596*uv.y,-0.391*uv.x-0.813*uv.y,2.018*uv.x);
    return float4(clamp(rgb*f.color.rgb,0.0,1.0),0);
}
struct ScreenFragment {float4 position [[position]];float2 uv;};
vertex ScreenFragment screenVertex(uint id [[vertex_id]]) {
    float2 uv=float2((id<<1)&2,id&2);return {float4(uv*float2(2,-2)+float2(-1,1),0,1),uv};
}
struct Transfer {float4 region;float4 originScale;};
fragment float4 transferColor(ScreenFragment f [[stage_in]],texture2d<float> source [[texture(0)]],constant Transfer& t [[buffer(0)]]) {
    return source.read(uint2(f.position.xy-t.originScale.xy+t.region.xy))*t.originScale.z;
}
fragment float4 transferDepth(ScreenFragment f [[stage_in]],depth2d<float> source [[texture(0)]],constant Transfer& t [[buffer(0)]]) {
    return float4(source.read(uint2(f.position.xy-t.originScale.xy+t.region.xy))*t.originScale.z);
}
fragment float4 logicalBloomFragment(ScreenFragment f [[stage_in]],texture2d<float> source [[texture(0)]],constant uint4& control [[buffer(0)]]) {
    uint scale=control.x;uint2 base=uint2(f.position.xy)*scale;float4 total=0;
    for(uint y=0;y<scale;++y)for(uint x=0;x<scale;++x)total+=source.read(base+uint2(x,y));
    return total/float(scale*scale);
}
struct Clear {float4 color;float4 depth;};
vertex float4 clearVertex(uint id [[vertex_id]],constant Clear& c [[buffer(0)]]) {
    return float4(id==2?3.0:-1.0,id==1?3.0:-1.0,c.depth.x,1);
}
fragment float4 clearFragment(constant Clear& c [[buffer(0)]]) {return c.color;}
struct Display {uint gamma;uint piecewise;float gain;uint padding;};
float gammaChannel(float value,uint channel,constant uint2* ramp,bool piecewise) {
    uint q=uint(clamp(value,0.0,1.0)*(piecewise?1023.0:255.0)+0.5);
    uint2 r=ramp[(piecewise?q>>3:q)*3+channel];
    return clamp((float(r.x)+(piecewise?float((q&7)*r.y)/8.0:0.0))/(64.0*1023.0),0.0,1.0);
}
fragment float4 displayFragment(ScreenFragment f [[stage_in]],texture2d<float> source [[texture(0)]],sampler s [[sampler(0)]],constant Display& d [[buffer(0)]],constant uint2* ramp [[buffer(1)]]) {
    float4 c=source.sample(s,f.uv);
    if(d.gamma)c.rgb=float3(gammaChannel(c.r,0,ramp,d.piecewise),gammaChannel(c.g,1,ramp,d.piecewise),gammaChannel(c.b,2,ramp,d.piecewise));
    return float4(clamp(c.rgb*d.gain,0.0,1.0),1);
}
fragment float4 displayTexelFragment(ScreenFragment f [[stage_in]],texture2d<float> source [[texture(0)]],constant Display& d [[buffer(0)]],constant uint2* ramp [[buffer(1)]]) {
    float4 c=source.read(uint2(f.position.xy));
    if(d.gamma)c.rgb=float3(gammaChannel(c.r,0,ramp,d.piecewise),gammaChannel(c.g,1,ramp,d.piecewise),gammaChannel(c.b,2,ramp,d.piecewise));
    return float4(clamp(c.rgb*d.gain,0.0,1.0),1);
}
struct NativeDisplayMrtOutput {float4 calibrated [[color(0)]];float4 displayed [[color(1)]];};
fragment NativeDisplayMrtOutput nativeDisplayMrtFragment(ScreenFragment f [[stage_in]],texture2d<float> source [[texture(0)]],sampler s [[sampler(0)]],constant Display& d [[buffer(0)]],constant uint2* ramp [[buffer(1)]]) {
    float4 c=source.sample(s,f.uv);
    if(d.gamma)c.rgb=float3(gammaChannel(c.r,0,ramp,d.piecewise),gammaChannel(c.g,1,ramp,d.piecewise),gammaChannel(c.b,2,ramp,d.piecewise));
    float4 result=float4(clamp(c.rgb*d.gain,0.0,1.0),1);
    return {result,result};
}
fragment float4 fxaaFragment(ScreenFragment f [[stage_in]],texture2d<float> source [[texture(0)]],sampler s [[sampler(0)]],constant Display& d [[buffer(0)]]) {
    float2 texel=1.0/float2(source.get_width(),source.get_height());
    float4 center=source.sample(s,f.uv);
    float3 nw=source.sample(s,f.uv+texel*float2(-1,-1)).rgb;
    float3 ne=source.sample(s,f.uv+texel*float2(1,-1)).rgb;
    float3 sw=source.sample(s,f.uv+texel*float2(-1,1)).rgb;
    float3 se=source.sample(s,f.uv+texel*float2(1,1)).rgb;
    const float3 luma=float3(0.299,0.587,0.114);
    float m=dot(center.rgb,luma),a=dot(nw,luma),b=dot(ne,luma),c=dot(sw,luma),e=dot(se,luma);
    float low=min(m,min(min(a,b),min(c,e))),high=max(m,max(max(a,b),max(c,e)));
    if(high-low<max(1.0/32.0,high/8.0))return float4(clamp(center.rgb*d.gain,0.0,1.0),1);
    float2 direction=float2((c+e)-(a+b),(a+c)-(b+e));
    float reduction=max((a+b+c+e)/32.0,1.0/128.0);
    direction=clamp(direction/(min(abs(direction.x),abs(direction.y))+reduction),-8.0,8.0)*texel;
    float3 inner=0.5*(source.sample(s,f.uv-direction/6.0).rgb+source.sample(s,f.uv+direction/6.0).rgb);
    float3 outer=inner*0.5+0.25*(source.sample(s,f.uv-direction*0.5).rgb+source.sample(s,f.uv+direction*0.5).rgb);
    float value=dot(outer,luma);return float4(clamp((value<low||value>high?inner:outer)*d.gain,0.0,1.0),1);
}
)METAL";
// Source70's compensated-only candidate. The original nativeShaders literal
// remains untouched and this source is compiled only by the requested path.
constexpr char original10DisplayMrtShaders[] = R"ORIGINAL10(
uint original10Quantize(float c){
#pragma METAL fp contract(off)
    float p=c*1023.0f;
    float n=floor(p);
    float fraction=p-n;
    bool up=fraction>0.5f;
    if(fraction==0.5f){float error=fma(c,1023.0f,-p);up=error>0.0f||(error==0.0f&&(uint(n)&1u));}
    return uint(n)+uint(up);
}
struct Original10DisplayMrtOutput{float4 calibrated [[color(0)]];float4 displayed [[color(1)]];};
fragment Original10DisplayMrtOutput original10DisplayMrtFragment(ScreenFragment f [[stage_in]],texture2d<float> source [[texture(0)]],constant Display& d [[buffer(0)]],constant uint2* ramp [[buffer(1)]]) {
    float4 c=source.read(uint2(f.position.xy));
    if(d.gamma)c.rgb=float3(gammaChannel(c.r,0,ramp,d.piecewise),gammaChannel(c.g,1,ramp,d.piecewise),gammaChannel(c.b,2,ramp,d.piecewise));
    float4 result=float4(clamp(c.rgb*d.gain,0.0,1.0),1);
    uint3 q=uint3(original10Quantize(result.r),original10Quantize(result.g),original10Quantize(result.b));
    uint3 q8=(q*255u+511u)/1023u;
    return {result,float4(float3(q8)/255.0f,1)};
}
)ORIGINAL10";
// Source52's two-attachment oracle function, unchanged apart from names.
// Compiled only for the requested/supported pilot; the default native library
// and its original shader bodies remain unchanged on all other paths.
constexpr char displayFetchShaders[] = R"FETCH(
struct NativeDisplayFetchOutput {float4 displayed [[color(1)]];};
fragment NativeDisplayFetchOutput nativeDisplayFetchFragment(float4 c [[color(0)]],constant Display& d [[buffer(0)]]) {
    return {float4(clamp(c.rgb*d.gain,0.0,1.0),1)};
}
)FETCH";
MTLCompareFunction depthCompare(unsigned c) {
    constexpr MTLCompareFunction table[]{
        MTLCompareFunctionNever,    MTLCompareFunctionNever,        MTLCompareFunctionGreater,
        MTLCompareFunctionEqual,    MTLCompareFunctionGreaterEqual, MTLCompareFunctionLess,
        MTLCompareFunctionNotEqual, MTLCompareFunctionLessEqual,    MTLCompareFunctionAlways};
    return table[c <= 8 ? c : 0];
}
MTLCompareFunction stencilCompare(unsigned c) {
    return c >= 1 && c <= 8 ? MTLCompareFunction(c - 1) : MTLCompareFunctionNever;
}
MTLStencilOperation stencilOperation(unsigned c) {
    constexpr MTLStencilOperation table[]{
        MTLStencilOperationKeep,           MTLStencilOperationZero,           MTLStencilOperationReplace,
        MTLStencilOperationIncrementClamp, MTLStencilOperationDecrementClamp, MTLStencilOperationInvert,
        MTLStencilOperationIncrementWrap,  MTLStencilOperationDecrementWrap};
    return table[c & 7];
}
MTLBlendFactor blendFactor(unsigned c, bool alpha = false) {
    constexpr MTLBlendFactor table[]{MTLBlendFactorZero,
                                     MTLBlendFactorZero,
                                     MTLBlendFactorOne,
                                     MTLBlendFactorSourceColor,
                                     MTLBlendFactorOneMinusSourceColor,
                                     MTLBlendFactorSourceAlpha,
                                     MTLBlendFactorOneMinusSourceAlpha,
                                     MTLBlendFactorDestinationAlpha,
                                     MTLBlendFactorOneMinusDestinationAlpha,
                                     MTLBlendFactorDestinationColor,
                                     MTLBlendFactorOneMinusDestinationColor,
                                     MTLBlendFactorSourceAlphaSaturated};
    auto f = table[c < 12 ? c : 0];
    if (alpha) {
        if (c == 3)
            f = MTLBlendFactorSourceAlpha;
        if (c == 4)
            f = MTLBlendFactorOneMinusSourceAlpha;
        if (c == 9)
            f = MTLBlendFactorDestinationAlpha;
        if (c == 10)
            f = MTLBlendFactorOneMinusDestinationAlpha;
    }
    return f;
}
MTLSamplerAddressMode addressMode(unsigned c) {
    constexpr MTLSamplerAddressMode table[]{MTLSamplerAddressModeRepeat,
                                            MTLSamplerAddressModeMirrorRepeat,
                                            MTLSamplerAddressModeClampToEdge,
                                            MTLSamplerAddressModeMirrorClampToEdge,
                                            MTLSamplerAddressModeClampToEdge,
                                            MTLSamplerAddressModeClampToEdge,
                                            MTLSamplerAddressModeClampToBorderColor,
                                            MTLSamplerAddressModeClampToBorderColor};
    return table[c & 7];
}
std::string vertexDefines(const Native::WorldVertexOptions &o) {
    std::string s = "#define MWCOMP " + std::to_string(o.weights) + "\n#define POSITION_TRANS " +
                    std::to_string(o.positionConversion) + "\n#define USE_NORMAL " +
                    std::to_string(o.normal) + "\n#define USE_TANGENTS " + std::to_string(o.tangents) +
                    "\n#define NORMALIZE_NORMAL " + std::to_string(o.normalizeNormal) +
                    "\n#define VERTEX_COLOR " + std::to_string(o.vertexColor) + "\n";
    for (unsigned i = 0; i < 8; ++i) {
        auto n = std::to_string(i);
        s += "#define MODE_" + n + " " + std::to_string(o.modes[i]) + "\n#define COORD_" + n + " " +
             std::to_string(o.coordinates[i]) + "\n#define CONVERT_" + n + " " +
             std::to_string(o.conversions[i]) + "\n#define MATRIX_" + n + " " +
             std::to_string(o.matrices[i]) + "\n";
    }
    return s;
}
using VertexKey = std::array<uint8_t, 42>;
struct ByteKeyHash {
    template <size_t N> size_t operator()(const std::array<uint8_t, N> &key) const noexcept {
        return std::hash<std::string_view>{}({reinterpret_cast<const char *>(key.data()), key.size()});
    }
};
VertexKey vertexKey(const Native::WorldVertexOptions &o, unsigned clip, uint16_t varyingMask,
                    unsigned bankBytes = 4096) {
    VertexKey key{};
    size_t i = 0;
    for (unsigned value : {o.weights, unsigned(o.positionConversion), unsigned(o.normal),
                           unsigned(o.tangents), unsigned(o.normalizeNormal), unsigned(o.vertexColor)})
        key[i++] = uint8_t(value);
    for (unsigned stage = 0; stage < 8; ++stage) {
        key[i++] = o.modes[stage];
        key[i++] = o.coordinates[stage];
        key[i++] = o.conversions[stage];
        key[i++] = o.matrices[stage];
    }
    key[i++] = uint8_t(clip);
    key[i++] = uint8_t(varyingMask);
    key[i++] = uint8_t(varyingMask >> 8);
    key[i] = bankBytes == 1024 ? 1u : bankBytes == 2048 ? 2u : 0u;
    return key;
}
struct FragmentKey {
    std::string_view name;
    unsigned flags;
    bool alphaAlways = false, contractOffHelpers = false, compactFragmentBank = false;
    bool operator==(const FragmentKey &) const = default;
};
struct FragmentHash {
    size_t operator()(const FragmentKey &k) const noexcept {
        return std::hash<std::string_view>{}(k.name) ^ (size_t(k.flags) * 0x9e3779b97f4a7c15ull) ^
               (size_t(k.alphaAlways) * 0x85ebca6bu) ^ (size_t(k.contractOffHelpers) * 0xc2b2ae35u) ^
               (size_t(k.compactFragmentBank) * 0x27d4eb2fu);
    }
};
struct PipelineKey {
    uintptr_t vertex = 0, fragment = 0;
    uint32_t color = 0, depth = 0, flags = 0;
    uint8_t source = 0, destination = 0;
    bool simpleBlend = false, attributes = false, unusedColorAttachment = false;
    bool operator==(const PipelineKey &) const = default;
};
struct PipelineHash {
    size_t operator()(const PipelineKey &k) const noexcept {
        size_t h = 0;
        for (auto v : {uint64_t(k.vertex), uint64_t(k.fragment), uint64_t(k.color), uint64_t(k.depth),
                       uint64_t(k.flags), uint64_t(k.source), uint64_t(k.destination),
                       uint64_t(k.simpleBlend), uint64_t(k.attributes), uint64_t(k.unusedColorAttachment)})
            h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
        return h;
    }
};

} // namespace
struct EnginePreviewMetal::Impl {
    struct Shader;
    id<MTLDevice> device;
    std::unique_ptr<MetalGpuProfiler> gpuProfiler;
    MetalGpuProfiler::FramePtr profileFrame;
    size_t encoderProfile = MetalGpuProfiler::invalidPass;
    bool profilingRequested = false;
    bool nativeRsq = false, nativeAlphaAlways = false;
    bool contractOffHelpers = false;
    MetalFragmentBankInfo fragmentBankCounters;
    MetalVertexPrefixInfo vertexPrefixCounters;
    MetalVertexPrefixInfo vertexPrefix128Counters;
    MetalLogicalBloomDirtyInfo logicalBloomDirtyCounters;
    MetalNativeDisplayMrtInfo nativeDisplayMrtCounters;
    MetalDisplayFetchInfo displayFetchCounters;
    MetalOriginal10DisplayMrtInfo original10DisplayMrtCounters;
    id<MTLRenderPipelineState> original10DisplayMrtPipeline;
    bool original10DisplayMrtPipelineFailed = false;
    bool displayFetchSupported = false, displayFetchPipelineFailed = false;
    id<MTLRenderPipelineState> displayFetchCalibrationPipeline, displayFetchOutputPipeline;
    MetalDisplayPrecisionInfo displayPrecisionCounters;
    MetalPresentBlitInfo presentBlitCounters;
    MetalInactiveHelperBindInfo inactiveHelperBindCounters;
    MetalPreclearStencilInfo preclearStencilCounters;
    MetalInEncoderStencilInfo inEncoderStencilCounters;
    MetalInEncoderPartialStencilInfo inEncoderPartialStencilCounters;
    id<MTLDepthStencilState> inEncoderStencilState;
    bool inEncoderStencilPreflightMiss = false;
    bool inEncoderPartialStencilPreflightMiss = false;
    bool preclearAllStore = false, preclearFailAfterBegin = false, preclearStencilSupported = false;
    MetalPreclearStencilTestAccess::Fault preclearFault = MetalPreclearStencilTestAccess::Fault::None;
    id<MTLRenderPipelineState> preclearDepthProbePipeline;
    bool tracePresentFormats = false;
    unsigned presentFormatTraceRows = 0;
    uint64_t pendingPresentFormatTraceFrame = 0;
    std::chrono::steady_clock::time_point nextPresentFormatTrace{};
    id<MTLRenderPipelineState> nativeDisplayMrtPipeline;
    bool nativeDisplayMrtPipelineFailed = false;
    bool nativeBcRequested = false, nativeBcSupported = false;
    bool optimizeTextures = false;
    bool coalesceQueries = false;
    bool omitUnusedDepth = false;
    bool retainDepthColor = false;
    bool calibrationDontCare = false, calibrationInitialized = false;
    uint64_t calibrationPasses = 0, calibrationDontCarePasses = 0, calibrationFrameId = 0;
    MetalAdjacentClearInfo adjacentClearCounters;
    bool profileGeometry = false;
    bool encoderQueryEnabled = false;
    size_t encoderQuerySlots = 0;
    static constexpr size_t coalescedQueryCapacity = 256;
    MetalQueryInfo queryCounters;
    MetalAttachmentInfo attachmentCounters;
    id<MTLCommandQueue> queue;
    id<MTLDepthStencilState> disabledDepth;
    CAMetalLayer *layer;
    CALayer *presentationContainer;
    __weak NSView *presentationView;
    id<MTLLibrary> nativeLibrary;
    id<MTLCommandBuffer> command;
    std::unique_ptr<Metal::CommandTimeline> commandTimeline;
    Metal::CommandTimeline::Creation commandCreation;
    bool commandTimelineReported = false;
    id<MTLRenderCommandEncoder> encoder;
    id<MTLRenderCommandEncoder> deferredStencilOwner;
    uint64_t encoderGeneration = 0, deferredStencilGeneration = 0;
    id<MTLTexture> encodedColor, encodedDepth, target, calibrated;
    id<MTLBuffer> encoderVisibility, gammaBuffer;
    uint32_t width, height, scale;
    MetalDisplayPrecision displayPrecision;
    uint64_t commandFrameId = 0;
    const uint64_t integrityEpoch = Native::integrityCollectionEpoch();
    Native::FrameIntegrityAccumulator encodeIntegrity;
    Native::FrameIntegrityReceipt encodeSourceReceipt;
    bool encodeFrameActive = false, encodeTailSeen = false;
    MetalPresentLineage::Frame presentLineageFrame;
    MetalPresentLineage::Proof completedPresentLineage;
    MetalPresentLineage::Resource presentLineageTarget;
    bool lastLineageRenderEncoded = false;
    static uint64_t nextLineageAllocation() noexcept {
        static std::atomic<uint64_t> next{1};
        auto value = next.load(std::memory_order_relaxed);
        while (value != UINT64_MAX)
            if (next.compare_exchange_weak(value, value + 1, std::memory_order_relaxed))
                return value;
        return 0;
    }
    MetalPresentLineage::Resource lineageAllocation(id<MTLTexture> __unsafe_unretained t,
                                                     uint64_t key) noexcept {
        MetalUniformActivity::Detail::ObservationGuard preserve;
        if (!t || t.device != device || t.textureType != MTLTextureType2D || t.sampleCount != 1 ||
            t.arrayLength != 1 || t.mipmapLevelCount != 1 || t.depth != 1 || t.parentTexture ||
            t.buffer || t.heap || t.iosurface || t.remoteStorageTexture || t.shareable ||
            t.storageMode == MTLStorageModeMemoryless || !t.width || !t.height ||
            t.width > UINT32_MAX || t.height > UINT32_MAX)
            return {};
        return {nextLineageAllocation(), key, 1, uint32_t(t.width), uint32_t(t.height), uint32_t(t.pixelFormat)};
    }
    void lineageWrite(MetalPresentLineage::Resource &r) noexcept {
        if (r.version == UINT64_MAX) {
            r = {};
            presentLineageFrame.fail(MetalPresentLineage::counterOverflow);
        } else if (r.allocation)
            ++r.version;
    }
    void lineageCommand(const SimpleMesh &mesh) noexcept {
        using Kind = Native::RenderFrameWitness::Kind;
        const auto kind = mesh.displayGamma ? Kind::gamma : mesh.worldQuery ? Kind::query :
            mesh.worldClear ? Kind::clear : mesh.worldResolve ? Kind::resolve :
            mesh.worldPresent ? Kind::present : mesh.world ? Kind::draw :
            mesh.video ? Kind::video : Kind::legacyGui;
        const auto &source = mesh.renderWitness;
        presentLineageFrame.command(source.intervalOccurrence, source.intentOrdinal, source.issues,
                                    source.device, source.kind == kind,
                                    kind == Kind::query || kind == Kind::video);
    }
    using IntegrityOutcome = Native::FrameIntegrityOutcome;
    using IntegrityReason = Native::FrameIntegrityReason;
    struct EncodeWork {
        Impl &owner;
        Native::FrameIntegrityTicket ticket;
        EncodeWork *previous = nullptr;
        IntegrityOutcome outcome = IntegrityOutcome::accepted;
        IntegrityReason reason = IntegrityReason::none;
        bool equivalentFallback = false;
        explicit EncodeWork(Impl &value) : owner(value) {
            if (owner.integrityEpoch && owner.encodeFrameActive) {
                ticket = owner.encodeIntegrity.start();
                if (ticket.valid()) {
                    previous = owner.activeEncodeWork;
                    owner.activeEncodeWork = this;
                }
            }
        }
        void mark(IntegrityOutcome result, IntegrityReason cause = IntegrityReason::none) noexcept {
            if (result == IntegrityOutcome::fallback) {
                equivalentFallback = true;
                return;
            }
            if (owner.integrityEpoch &&
                (result == IntegrityOutcome::rejected || result == IntegrityOutcome::unknown))
                owner.presentLineageFrame.fail(MetalPresentLineage::encodeFailure);
            reason = IntegrityReason(uint64_t(reason) | uint64_t(cause));
            // A later success/safe-empty result cannot erase failed helper work
            // that belonged to this same top-level command.
            if (outcome != IntegrityOutcome::rejected && outcome != IntegrityOutcome::unknown) {
                outcome = result;
            }
        }
        void finish() noexcept {
            if (!ticket.valid())
                return;
            const auto result = outcome == IntegrityOutcome::accepted && equivalentFallback
                                    ? IntegrityOutcome::fallback : outcome;
            owner.encodeIntegrity.finish(ticket, result, reason);
            owner.activeEncodeWork = previous;
        }
        ~EncodeWork() {
            if (ticket.valid()) {
                owner.presentLineageFrame.fail(MetalPresentLineage::encodeFailure);
                owner.encodeIntegrity.finish(
                    ticket, outcome == IntegrityOutcome::rejected ? IntegrityOutcome::rejected
                                                                 : IntegrityOutcome::unknown,
                    IntegrityReason(uint64_t(reason) | uint64_t(IntegrityReason::exception)));
                owner.activeEncodeWork = previous;
            }
        }
    };
    EncodeWork *activeEncodeWork = nullptr;
    // This pointer is armed only across one adjacent clear/draw pair in one
    // render() call. Its clear ticket remains outstanding until that pair ends.
    // No pending state survives a packet, logical frame, or exception.
    struct PendingClear {
        const Native::WorldClear *source = nullptr;
        EncodeWork *work = nullptr;
        id<MTLTexture> color = nil, depth = nil;
        uint32_t colorWidth = 0, colorHeight = 0, depthWidth = 0, depthHeight = 0;
        bool resolved = false;
    };
    PendingClear *pendingClear = nullptr;
    enum class ClearFallback { ineligible, barrier, growth, attachment, drawEnd };
    void countClearFallback(ClearFallback reason) noexcept {
        ++adjacentClearCounters.fallbackEvents;
        switch (reason) {
        case ClearFallback::ineligible: ++adjacentClearCounters.ineligibleFallbacks; break;
        case ClearFallback::barrier: ++adjacentClearCounters.barrierFallbacks; break;
        case ClearFallback::growth: ++adjacentClearCounters.growthFallbacks; break;
        case ClearFallback::attachment: ++adjacentClearCounters.attachmentFallbacks; break;
        case ClearFallback::drawEnd: ++adjacentClearCounters.drawEndFallbacks; break;
        }
    }
    void flushAdjacentClear(ClearFallback reason = ClearFallback::barrier) {
        auto *pending = std::exchange(pendingClear, nullptr);
        if (!pending)
            return;
        countClearFallback(reason);
        // Helper failures belong to the still-open clear ticket, independently
        // of a rejected or safely empty draw in the nested encode scope.
        struct Restore {
            Impl &owner;
            EncodeWork *previous;
            ~Restore() { owner.activeEncodeWork = previous; }
        } restore{*this, activeEncodeWork};
        activeEncodeWork = pending->work;
        if (!clear(*pending->source))
            encodeOutcome(IntegrityOutcome::unknown, IntegrityReason::invalidState);
        pending->resolved = true;
    }
    void encodeOutcome(IntegrityOutcome result, IntegrityReason reason = IntegrityReason::none) noexcept {
        if (activeEncodeWork)
            activeEncodeWork->mark(result, reason);
    }
    void sealEncodeIntegrity() noexcept {
        if (!integrityEpoch || !encodeFrameActive || frameOpen)
            return;
        if (!encodeTailSeen || !encodeSourceReceipt.snapshot().sealed)
            encodeIntegrity.invalidate(IntegrityReason::partOrder);
        const auto proof = encodeIntegrity.snapshot();
        if (proof.frameId != commandFrameId || proof.epoch != integrityEpoch)
            encodeIntegrity.invalidate(IntegrityReason::identity);
        if (activeQuery != SIZE_MAX)
            encodeIntegrity.invalidate(IntegrityReason::invalidState);
        if (Native::integrityCollectionEpoch() != integrityEpoch)
            encodeIntegrity.cancel();
        encodeIntegrity.seal();
        if (!encodeIntegrity.snapshot().complete())
            presentLineageFrame.fail(MetalPresentLineage::encodeFailure);
        presentLineageFrame.seal();
        completedPresentLineage = presentLineageFrame.snapshot();
        encodeFrameActive = false;
    }
    MetalFrameTimings timing;
    std::array<MetalFrameTimings, 256> completedTimings{};
    size_t completionHead = 0, completionCount = 0;
    uint64_t constantUploads = 0, constantBytes = 0, constantSkips = 0, textureBinds = 0, stateBindings = 0;
    uint64_t contractOffFragmentCompiles = 0, contractOffHelperDefinitions = 0;
    id<MTLRenderPipelineState> boundPipeline = nil;
    id<MTLDepthStencilState> boundDepth = nil;
    id<MTLBuffer> boundVertex = nil, boundCullIndices = nil;
    bool worldStateValid = false;
    uint32_t boundStencil = 0;
    MTLCullMode boundCull = MTLCullModeNone;
    MTLWinding boundWinding = MTLWindingClockwise;
    std::array<float, 2> boundBias{};
    MTLViewport boundViewport{};
    MTLScissorRect boundScissor{};
    Native::GraphicsSettings frameSettings;
    NSMutableDictionary<NSString *, id<MTLFunction>> *nativeFunctions = [NSMutableDictionary new];
    struct Bytes {
        std::array<uint8_t, 4096> data;
        size_t size = 0;
        bool valid = false;
    };
    std::array<Bytes, 5> vertexBytesCache;
    MetalVertexConstantArena vertexConstantArena;
    std::array<Bytes, 7> fragmentBytesCache;
    std::array<id<MTLTexture>, 16> boundTextures{};
    std::array<id<MTLSamplerState>, 16> boundSamplers{};
    void invalidateBindings() {
        vertexConstantArena.invalidateLastBinding();
        worldStateValid = false;
        boundPipeline = nil;
        boundDepth = nil;
        boundVertex = nil;
        boundCullIndices = nil;
        for (auto &b : vertexBytesCache)
            b.valid = false;
        for (auto &b : fragmentBytesCache)
            b.valid = false;
        boundTextures.fill(nil);
        boundSamplers.fill(nil);
    }
    void bindVertexConstants(id<MTLRenderCommandEncoder> e, unsigned index, const void *data, size_t size) {
        auto &cached = vertexBytesCache.at(index);
        const bool large = index == 0 && size == MetalVertexConstantArena::bankBytes;
        if (large) {
            ++vertexConstantArena.stats.largeCalls;
            if (vertexConstantArena.stats.cacheEffective && cached.valid && cached.size == size &&
                !std::memcmp(cached.data.data(), data, size)) {
                vertexConstantArena.invalidateLastBinding();
                ++vertexConstantArena.stats.legacyCalls;
                ++vertexConstantArena.stats.legacyHits;
                ++vertexConstantArena.stats.legacyReuseHits;
                ++constantSkips;
                encodeOutcome(IntegrityOutcome::fallback);
                return;
            }
            const auto arenaBinding = vertexConstantArena.bind(e, data);
            if (arenaBinding != MetalVertexConstantArena::Binding::legacy) {
                // Actual slot0 names the known immutable arena slice. Its
                // legacy shadow cannot justify skipping a later fallback.
                cached.valid = false;
                if (arenaBinding == MetalVertexConstantArena::Binding::reused)
                    ++constantSkips;
                else {
                    ++constantUploads;
                    constantBytes += size;
                }
                return;
            }
            ++vertexConstantArena.stats.legacyCalls;
            if (vertexConstantArena.stats.requested)
                encodeOutcome(IntegrityOutcome::fallback);
        }
        if (index == 0)
            vertexConstantArena.invalidateLastBinding();
        if (cached.valid && cached.size == size && !std::memcmp(cached.data.data(), data, size)) {
            ++constantSkips;
            if (large) ++vertexConstantArena.stats.legacyHits;
            return;
        }
        [e setVertexBytes:data length:size atIndex:index];
        std::memcpy(cached.data.data(), data, size);
        cached.size = size;
        cached.valid = true;
        ++constantUploads;
        constantBytes += size;
        if (large) ++vertexConstantArena.stats.legacyUploads;
    }
    void bindFragmentConstants(id<MTLRenderCommandEncoder> e, unsigned index, const void *data, size_t size) {
        auto &cached = fragmentBytesCache.at(index);
        if (cached.valid && cached.size == size && !std::memcmp(cached.data.data(), data, size)) {
            ++constantSkips;
            return;
        }
        [e setFragmentBytes:data length:size atIndex:index];
        std::memcpy(cached.data.data(), data, size);
        cached.size = size;
        cached.valid = true;
        ++constantUploads;
        constantBytes += size;
    }
    void bindFragmentBank(id<MTLRenderCommandEncoder> e, const Shader &shader,
                          const std::array<Native::EngineVector, 64> &captured) {
        static_assert(sizeof(captured) == 1024);
        ++fragmentBankCounters.calls;
        const bool compact = shader.fragmentBankBytes == sizeof(captured);
        if (compact) ++fragmentBankCounters.compactCalls;
        else {
            ++fragmentBankCounters.fullCalls;
            if (fragmentBankCounters.requested)
                encodeOutcome(IntegrityOutcome::fallback);
        }
        const auto before = constantUploads;
        if (compact) {
            bindFragmentConstants(e, 0, captured.data(), sizeof(captured));
        } else {
            std::array<Native::EngineVector, 256> env{};
            std::copy(captured.begin(), captured.end(), env.begin());
            bindFragmentConstants(e, 0, env.data(), sizeof(env));
        }
        if (constantUploads != before) {
            if (compact) ++fragmentBankCounters.compactUploads;
            else ++fragmentBankCounters.fullUploads;
            fragmentBankCounters.uploadedBytes += compact ? 1024 : 4096;
        } else {
            if (compact) ++fragmentBankCounters.compactHits;
            else ++fragmentBankCounters.fullHits;
        }
    }
    id<MTLFunction> nativeFunction(NSString *name) {
        auto function = nativeFunctions[name];
        if (!function) {
            function = [nativeLibrary newFunctionWithName:name];
            if (!function)
                throw failure("Find native Metal function", nil);
            nativeFunctions[name] = function;
        }
        return function;
    }

    bool frameOpen = false, worldPresented = false, diagnostics = false, inspect = false,
         captureFrame = false;
    Native::PromptRenderSource promptSource = Native::PromptRenderSource::KeyboardMouse;
    uint64_t frames = 0, draws = 0, rejected = 0, shaderCompiles = 0, uploads = 0;
    uint64_t bc1Uploads = 0, bc3Uploads = 0, bcUploadBytes = 0, bcRejectedProofs = 0;
    uint64_t bcUnsupportedShapes = 0;
    uint64_t textureOptimizations = 0, optimizedSubresources = 0;
    size_t imageBytes = 0;
    size_t imageAllocatedBytes = 0, bcAllocatedBytes = 0;
    static constexpr size_t imageBudget = 512ull * 1024 * 1024;
    struct Texture {
        std::shared_ptr<const ColorImage> image;
        id<MTLTexture> texture;
        uint64_t used = 0;
        size_t allocatedBytes = 0;
        bool gpuOptimizationRequested = false;
    };
    std::unordered_map<const ColorImage *, Texture> images;
    struct AlphaTexture {
        std::shared_ptr<const AlphaImage> image;
        id<MTLTexture> texture;
    };
    std::unordered_map<const AlphaImage *, AlphaTexture> alphaImages;
    struct Geometry {
        std::shared_ptr<const Native::StoredGeometry> source;
        id<MTLBuffer> buffer, cullIndices;
        uint32_t count = 0;
        uint16_t maximumIndex = 0;
        uint64_t used = 0;
        size_t bytes = 0;
        size_t profiledResourceAllocatedBytes = 0, profiledCullBytes = 0;
        std::array<std::array<float, 2>, 8> indexBounds{};
    };
    Metal::GeometryLruCache<const Native::StoredGeometry *, Geometry> vertices{256ull * 1024 * 1024};
    Metal::GeometryLruCache<const Native::StoredGeometry *, Geometry> indices{64ull * 1024 * 1024};
    struct GeometryProfile {
        uint64_t hits = 0, misses = 0, evictions = 0, scannedCandidates = 0;
        uint64_t immediateMisses = 0, storedMisses = 0;
        uint64_t smallMisses = 0, mediumMisses = 0, largeMisses = 0;
        uint64_t quad012023Misses = 0, quad012213Misses = 0;
        uint64_t cullUploads = 0;
        uint64_t decodeNs = 0, uploadNs = 0, evictionNs = 0, worstEvictionNs = 0;
        uint64_t scanNs = 0, releaseNs = 0;
        size_t entries = 0, peakEntries = 0, requestedBytes = 0, peakRequestedBytes = 0;
        size_t resourceAllocatedBytes = 0, peakResourceAllocatedBytes = 0, cullBytes = 0;
        void updatePeaks() noexcept {
            peakEntries = std::max(peakEntries, entries);
            peakRequestedBytes = std::max(peakRequestedBytes, requestedBytes);
            peakResourceAllocatedBytes = std::max(peakResourceAllocatedBytes, resourceAllocatedBytes);
        }
    } vertexProfile, indexProfile;
    static uint64_t geometryClockNs() noexcept {
        return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count());
    }
    struct Surface {
        id<MTLTexture> texture;
        uint32_t width = 0, height = 0;
        bool depth = false;
        id<MTLTexture> logicalTexture = nil;
        bool logicalValid = false;
        BlurRect logicalBlurRegion{};
        bool logicalInitialized = false, logicalDirtyKnown = false;
        BlurRect logicalDirty{};
        id<MTLTexture> logicalSource = nil;
        MetalPresentLineage::Resource lineageResource;
        MetalPresentLineage::Stamp lineageStamp;
    };
    std::unordered_map<uint64_t, Surface> surfaces, resolved;
    struct Shader {
        uint16_t fragmentBankBytes = 4096;
        uint16_t vertexBankBytes = 4096;
        id<MTLFunction> function;
        MTLVertexDescriptor *descriptor = nil;
        uint32_t textures = 0, cubes = 0;
        uint16_t varyingMask = 0x1ff;
        bool mayDiscard = false;
        bool prefixPipelineFailed = false;
    };
    std::unordered_map<VertexKey, Shader, ByteKeyHash> vertexShaders;
    std::unordered_map<FragmentKey, Shader, FragmentHash> fragmentShaders;
    struct Pipeline {
        id<MTLRenderPipelineState> state;
        uint32_t textures = 0, cubes = 0;
        bool reflectionKnown = false;
        // Cold PSO-creation facts for sampled count-only diagnostics. These
        // describe the descriptor actually compiled, not inferred draw flags.
        MTLColorWriteMask colorWriteMask = MTLColorWriteMaskAll;
        uint32_t sampleCount = 0;
        bool fragmentPresent = false, alphaToCoverage = false;
        MetalUniformActivity::Activity uniformActivity;
    };
    std::unordered_map<PipelineKey, Pipeline, PipelineHash> pipelines;
    template<unsigned Helper>
    __attribute__((always_inline))
    void bindWorldHelperBytes(id<MTLRenderCommandEncoder> __unsafe_unretained e,
                              MetalUniformActivity::Prepared prepared, const void *data, size_t size,
                              MetalWorldCpu::Scope *cpu, uint64_t frameId) {
        static_assert(Helper < MetalWorldCpu::helperCount);
        // Requested-only. Prepared facts already describe the final actual PSO;
        // constant helper bits remove per-site identity checks/stage dispatch.
        auto &counts = inactiveHelperBindCounters.helpers[Helper];
        ++counts.reachedSites;
        constexpr auto bit = uint8_t(1u << Helper);
        if (prepared.skipMask & bit) {
            ++counts.skippedKnownInactive;
            if (frameId)
                inactiveHelperBindCounters.lastAppliedFrame = frameId;
            return; // Actual binding and its byte shadow are both unchanged.
        }
        if (prepared.active & bit)
            ++counts.boundKnownActive;
        else
            ++counts.boundUnknown;
        const auto beforeUploads = constantUploads, beforeSkips = constantSkips;
        if (cpu && cpu->selected())
            cpu->helperBegin(Helper, constantUploads, constantSkips);
        if constexpr (Helper == MetalWorldCpu::vertexClip)
            bindVertexConstants(e, 3, data, size);
        else
            bindFragmentConstants(e, Helper, data, size);
        if (cpu && cpu->selected())
            cpu->helperEnd(Helper, constantUploads, constantSkips);
        ++counts.completedBindings;
        if (constantUploads >= beforeUploads && constantSkips >= beforeSkips) {
            const auto uploads = constantUploads - beforeUploads, skips = constantSkips - beforeSkips;
            if (uploads == 1 && skips == 0) ++counts.uploads;
            else if (uploads == 0 && skips == 1) ++counts.cacheSkips;
            else ++counts.otherDelta;
        } else ++counts.otherDelta;
    }
    template<unsigned Helper, class Payload>
    __attribute__((always_inline))
    void bindWorldHelper(id<MTLRenderCommandEncoder> __unsafe_unretained e,
                         MetalUniformActivity::Prepared prepared, const Payload &payload, const void *data,
                         MetalWorldCpu::Scope &cpu) {
        static_assert(Helper < MetalWorldCpu::helperCount);
        static_assert(sizeof(Payload) == MetalWorldCpu::helperBytes[Helper]);
        if (!inactiveHelperBindCounters.requested) {
            if (cpu.selected())
                cpu.helperBegin(Helper, constantUploads, constantSkips);
            if constexpr (Helper == MetalWorldCpu::vertexClip)
                bindVertexConstants(e, 3, data, sizeof(payload));
            else
                bindFragmentConstants(e, Helper, data, sizeof(payload));
            if (cpu.selected())
                cpu.helperEnd(Helper, constantUploads, constantSkips);
            return;
        }
        // Read the complete object, not its pointer. This keeps original
        // construction/FP arithmetic before the skip decision, with no opcode.
        asm volatile("" : : "m"(payload));
        bindWorldHelperBytes<Helper>(e, prepared, data, sizeof(payload), &cpu, frames + 1);
    }
    std::unordered_map<std::string, id<MTLDepthStencilState>> depthStates;
    std::unordered_map<std::array<uint8_t, 10>, id<MTLSamplerState>, ByteKeyHash> samplers;
    MetalStateLookupInfo stateLookupCounters;
    std::array<uint8_t, 11> lastDepthLookupKey{};
    // The immutable maps retain these states for this Impl's entire lifetime.
    // These lookup caches neither own objects nor describe encoder bindings.
    id<MTLDepthStencilState> __unsafe_unretained lastDepthLookupState = nil;
    struct SamplerLookupEntry {
        std::array<uint8_t, 10> key{};
        id<MTLSamplerState> __unsafe_unretained state = nil;
    };
    std::array<SamplerLookupEntry, 2> samplerLookupEntries{};
    unsigned samplerLookupMru = 0;
    std::set<std::string> rejectionReports;
    bool traceMissingTexture = false;
    uint32_t missingTextureRejectRows = 0, missingTextureObservedRows = 0;
    static constexpr uint32_t missingTextureTraceLimit = 16;
    uint32_t missingTextureErrorRows = 0;
    struct TextureTraceResource {
        uint64_t identity, resource, width, height, depth, format, type, samples, slices, mips;
    };
    struct TextureTraceImage {
        uint64_t identity, width, height, faces, levels, firstMip, pixels, codec;
        bool authoredMips;
    };
    struct TextureResolutionTrace {
        bool mapFound, mapSelected, imageAttempted;
        uint32_t mapWidth, mapHeight;
        bool mapDepth;
        TextureTraceResource mapTexture, imageTexture;
        TextureTraceImage effectiveImage;
    };
    // Main-thread scratch only, overwritten for each observed required slot.
    // No resource owners/history; no initialization or writes when disabled.
    std::array<TextureResolutionTrace, 16> missingTextureResolution;
    struct Capture {
        std::string label;
        id<MTLBuffer> bytes;
        uint32_t width, height, row, pixelBytes;
        MTLPixelFormat format;
    };
    std::vector<Capture> captures;
    size_t capturedBytes = 0;
    std::unordered_map<std::string, unsigned> inspectedPrograms;
    struct AttachmentTrace {
        uint64_t encoder = 0, colorKey = 0, depthKey = 0, colorResource = 0, depthResource = 0;
        uint32_t state = 0, material = 0, colorWidth = 0, colorHeight = 0, depthWidth = 0, depthHeight = 0;
        bool fragment = false;
        std::array<char, 96> program{};
        bool operator==(const AttachmentTrace &) const = default;
    } lastAttachmentTrace;
    bool attachmentTraceValid = false;
    size_t attachmentTraceRows = 0;
    uint64_t attachmentTraceEncoderBase = 0;
    static constexpr size_t attachmentTraceLimit = 128;
    static constexpr size_t captureBudget = 128ull * 1024 * 1024;
    std::shared_ptr<const Native::DisplayGamma> gamma;
    struct QuerySegment {
        id<MTLBuffer> buffer;
        size_t offset = 0;
    };
    struct Query {
        std::shared_ptr<Native::WorldQuery> query;
        std::vector<QuerySegment> segments;
    };
    struct Submitted {
        id<MTLCommandBuffer> command;
        std::vector<Query> queries;
        std::vector<Capture> captures;
        MetalFrameTimings timing;
        uint32_t scale = 1;
        bool inspected = false;
        MetalGpuProfiler::FramePtr profile;
        MetalVertexConstantArena::Pages constantPages;
        Metal::CommandTimeline::Token timelineToken;
    };
    std::deque<Submitted> submitted;
    static constexpr size_t maximumFramesInFlight = 3;
    std::vector<Query> queries;
    size_t activeQuery = SIZE_MAX, querySlots = 0;
    id<MTLTexture> white, black, blackCube;

    Impl(NSView *view, uint32_t w, uint32_t h, uint32_t s,
         MetalDisplayPrecision precision = MetalDisplayPrecision::Compatibility8)
        : width(w), height(h), scale(s), displayPrecision(precision) {
        if (!view || !w || !h || s < 1 || s > 3 ||
            (precision != MetalDisplayPrecision::Compatibility8 && precision != MetalDisplayPrecision::Original10))
            throw std::invalid_argument("Invalid native Metal display");
        const auto *presentTrace = std::getenv("DARK_METAL_TRACE_PRESENT_FORMATS");
        tracePresentFormats = presentTrace && std::strcmp(presentTrace, "1") == 0;
        const auto *missingTrace = std::getenv("DARK_MAC_TRACE_MISSING_TEXTURE");
        traceMissingTexture = missingTrace && std::strcmp(missingTrace, "1") == 0;
        const auto *stateLookupPolicy = std::getenv("DARK_METAL_STATE_LOOKUP_CACHE");
        stateLookupCounters.requested = stateLookupPolicy && std::strcmp(stateLookupPolicy, "1") == 0;
        const auto *timelinePolicy = std::getenv("DARK_METAL_TRACE_COMMAND_TIMELINE");
        if (timelinePolicy && std::strcmp(timelinePolicy, "1") == 0) {
            const auto number = [](const char *name, uint64_t fallback, uint64_t maximum) {
                const char *value = std::getenv(name);
                if (!value || !*value) return fallback;
                for (const char *p = value; *p; ++p)
                    if (*p < '0' || *p > '9') return fallback;
                char *end = nullptr;
                errno = 0;
                const auto parsed = std::strtoull(value, &end, 10);
                return !errno && end && !*end && parsed && parsed <= maximum ? uint64_t(parsed) : fallback;
            };
            const auto start = number("DARK_METAL_COMMAND_TIMELINE_START_FRAME", 7000, UINT64_MAX);
            const auto count = number("DARK_METAL_COMMAND_TIMELINE_COMMANDS", 512, 512);
            commandTimeline = std::make_unique<Metal::CommandTimeline>(start, size_t(count));
            std::fprintf(stderr, "[MetalCommandTimeline] phase=request schema=1 startFrame=%llu capacity=%llu diagnosticOnly=1\n",
                         static_cast<unsigned long long>(start), static_cast<unsigned long long>(count));
        }
        const auto *presentBlit = std::getenv("DARK_METAL_PRESENT_BLIT");
        presentBlitCounters.requested = presentBlit && std::strcmp(presentBlit, "1") == 0;
        if (presentBlitCounters.requested)
            std::fprintf(stderr, "[MetalPresentBlit] requested=1 exactOriginal10StandaloneCopy=1\n");
        device = MTLCreateSystemDefaultDevice();
        if (!device)
            throw failure("Create Metal device", nil);
        const auto *preclearPolicy = std::getenv("DARK_METAL_PRECLEAR_STENCIL_DISCARD");
        preclearStencilCounters.requested = preclearPolicy && std::strcmp(preclearPolicy, "1") == 0;
        const auto *inEncoderPolicy = std::getenv("DARK_METAL_IN_ENCODER_STENCIL_CLEAR");
        inEncoderStencilCounters.requested = inEncoderPolicy && std::strcmp(inEncoderPolicy, "1") == 0;
        const auto *partialStencilPolicy = std::getenv("DARK_METAL_IN_ENCODER_PARTIAL_STENCIL_CLEAR");
        inEncoderPartialStencilCounters.requested = partialStencilPolicy && std::strcmp(partialStencilPolicy, "1") == 0;
        if (preclearStencilCounters.requested) {
            preclearStencilSupported = [device.name hasPrefix:@"Apple M4"] &&
                                      [device supportsFamily:MTLGPUFamilyApple9];
            std::fprintf(stderr, "[MetalPreclearStencil] requested=1 deviceSupported=%u stencilOnly=1 defaultStore=1\n",
                         unsigned(preclearStencilSupported));
        }
        const auto *fragmentBankPolicy = std::getenv("DARK_METAL_COMPACT_FRAGMENT_BANK");
        fragmentBankCounters.requested = fragmentBankPolicy && std::strcmp(fragmentBankPolicy, "1") == 0;
        const auto *prefixPolicy = std::getenv("DARK_METAL_VERTEX_PREFIX64");
        vertexPrefixCounters.requested = prefixPolicy && std::strcmp(prefixPolicy, "1") == 0;
        if (vertexPrefixCounters.requested)
            std::fprintf(stderr, "[MetalVertexPrefix] requested=1 unskinnedOnly=1 prefixBytes=1024 fullFallbackBytes=4096\n");
        const auto *prefix128Policy = std::getenv("DARK_METAL_VERTEX_PREFIX128");
        vertexPrefix128Counters.requested = prefix128Policy && std::strcmp(prefix128Policy, "1") == 0;
        if (vertexPrefix128Counters.requested)
            std::fprintf(stderr, "[MetalVertexPrefix128] requested=1 unskinnedOnly=1 prefixBytes=2048 fullFallbackBytes=4096\n");
        const auto *bloomDirtyPolicy = std::getenv("DARK_METAL_LOGICAL_BLOOM_DIRTY");
        logicalBloomDirtyCounters.requested = bloomDirtyPolicy && std::strcmp(bloomDirtyPolicy, "1") == 0;
        const auto *displayMrtPolicy = std::getenv("DARK_METAL_NATIVE_DISPLAY_MRT");
        nativeDisplayMrtCounters.requested = displayMrtPolicy && std::strcmp(displayMrtPolicy, "1") == 0;
        if (nativeDisplayMrtCounters.requested)
            std::fprintf(stderr, "[MetalNativeDisplayMrt] requested=1 exactNativeBackingRequired=1\n");
        const auto *original10MrtPolicy = std::getenv("DARK_METAL_ORIGINAL10_DISPLAY_MRT");
        original10DisplayMrtCounters.requested = original10MrtPolicy && std::strcmp(original10MrtPolicy, "1") == 0;
        if (original10DisplayMrtCounters.requested) {
            original10DisplayMrtCounters.deviceSupported = [device.name isEqualToString:@"Apple M4"] &&
                [device supportsFamily:MTLGPUFamilyApple9];
            std::fprintf(stderr, "[MetalOriginal10DisplayMrt] requested=1 deviceSupported=%u calibratedStore=1\n",
                         unsigned(original10DisplayMrtCounters.deviceSupported));
        }
        const auto *displayFetchPolicy = std::getenv("DARK_METAL_DISPLAY_FETCH");
        displayFetchCounters.requested = displayFetchPolicy && std::strcmp(displayFetchPolicy, "1") == 0;
        if (displayFetchCounters.requested) {
            displayFetchSupported = [device.name hasPrefix:@"Apple M4"] &&
                [device supportsFamily:MTLGPUFamilyApple9] && device.rasterOrderGroupsSupported;
            std::fprintf(stderr, "[MetalDisplayFetch] requested=1 deviceSupported=%u original10Only=1 calibratedStore=1\n",
                         unsigned(displayFetchSupported));
        }
        const auto *arenaPolicy = std::getenv("DARK_METAL_VERTEX_CONSTANT_ARENA");
        const auto *arenaCachePolicy = std::getenv("DARK_METAL_VERTEX_CONSTANT_ARENA_CACHE");
        vertexConstantArena.initialize(device, arenaPolicy && std::strcmp(arenaPolicy, "1") == 0,
                                       arenaCachePolicy && std::strcmp(arenaCachePolicy, "1") == 0);
        if (vertexConstantArena.stats.requested)
            std::fprintf(stderr, "[MetalVertexConstantArena] requested=1 bank=4096 alignment=256 page=262144 cap=67108864\n");
        profilingRequested = std::getenv("DARK_METAL_PROFILE_GPU") != nullptr;
        const auto *rsqPolicy = std::getenv("DARK_METAL_NATIVE_RSQ");
        nativeRsq = rsqPolicy && std::strcmp(rsqPolicy, "1") == 0;
        const auto *alphaPolicy = std::getenv("DARK_METAL_NATIVE_ALPHA_ALWAYS");
        nativeAlphaAlways = alphaPolicy && std::strcmp(alphaPolicy, "1") == 0;
        const auto *contractPolicy = std::getenv("DARK_METAL_CONTRACT_OFF_HELPERS");
        const bool contractRequested = contractPolicy && std::strcmp(contractPolicy, "1") == 0;
        // The documented local fp pragma belongs to the macOS15/MSL3.2
        // compiler generation. Keep original optnone helpers on macOS14,
        // including an explicit request, until that older compiler is qualified.
        if (@available(macOS 15.0, *))
            contractOffHelpers = contractRequested;
        if (contractRequested)
            std::fprintf(stderr,
                         "[MetalMath] fragmentContractOffHelpers=requested effective=%u "
                         "vertexPolicy=unchanged%s\n", unsigned(contractOffHelpers),
                         contractOffHelpers ? "" : " fallback=macOS15-required-original-optnone");
        const auto *calibrationPolicy = std::getenv("DARK_METAL_CALIBRATION_DONTCARE");
        calibrationDontCare = calibrationPolicy && std::strcmp(calibrationPolicy, "1") == 0;
        if (calibrationDontCare)
            std::fprintf(stderr, "[MetalCalibration] fullOverwriteDontCare=requested\n");
        const auto *clearPolicy = std::getenv("DARK_METAL_ADJACENT_CLEAR_FUSION");
        adjacentClearCounters.requested = clearPolicy && std::strcmp(clearPolicy, "1") == 0;
        if (adjacentClearCounters.requested)
            std::fprintf(stderr, "[MetalAdjacentClear] immediateFullClearFusion=requested\n");
        const auto *bcPolicy = std::getenv("DARK_METAL_NATIVE_BC");
        nativeBcRequested = bcPolicy && std::strcmp(bcPolicy, "1") == 0;
        nativeBcSupported = device.supportsBCTextureCompression;
        if (nativeBcRequested)
            std::fprintf(stderr, "[MetalTextures] nativeBC=requested supported=%u device=%s\n",
                         unsigned(nativeBcSupported), device.name.UTF8String);
        const auto *optimizationPolicy = std::getenv("DARK_METAL_OPTIMIZE_TEXTURES");
        optimizeTextures = optimizationPolicy && std::strcmp(optimizationPolicy, "1") == 0;
        if (optimizeTextures)
            std::fprintf(stderr,
                         "[MetalTextures] immutableRGBAOptimization=requested compression=lossless "
                         "device=%s\n", device.name.UTF8String);
        const auto *queryPolicy = std::getenv("DARK_METAL_COALESCE_QUERIES");
        coalesceQueries = queryPolicy && std::strcmp(queryPolicy, "1") == 0;
        queryCounters.coalescingRequested = coalesceQueries;
        if (coalesceQueries)
            std::fprintf(stderr, "[MetalQueries] coalescing=requested slotsPerEncoder=%zu\n",
                         coalescedQueryCapacity);
        const auto *depthPolicy = std::getenv("DARK_METAL_OMIT_UNUSED_DEPTH");
        omitUnusedDepth = depthPolicy && std::strcmp(depthPolicy, "1") == 0;
        attachmentCounters.omitUnusedDepthRequested = omitUnusedDepth;
        if (omitUnusedDepth)
            std::fprintf(stderr, "[MetalAttachments] unusedDepthOmission=requested\n");
        const auto *retentionPolicy = std::getenv("DARK_METAL_RETAIN_DEPTH_COLOR");
        retainDepthColor = retentionPolicy && std::strcmp(retentionPolicy, "1") == 0;
        attachmentCounters.retainDepthColorRequested = retainDepthColor;
        if (retainDepthColor)
            std::fprintf(stderr, "[MetalAttachments] depthColorRetention=requested\n");
        const auto *geometryPolicy = std::getenv("DARK_METAL_PROFILE_GEOMETRY");
        profileGeometry = geometryPolicy && std::strcmp(geometryPolicy, "1") == 0;
        if (profileGeometry)
            std::fprintf(stderr, "[MetalGeometry] profiling=requested cachePolicy=map-list-lru\n");
        const auto *inactiveHelperPolicy = std::getenv("DARK_METAL_SKIP_INACTIVE_HELPER_BINDS");
        inactiveHelperBindCounters.requested = inactiveHelperPolicy && std::strcmp(inactiveHelperPolicy, "1") == 0;
        gpuProfiler = std::make_unique<MetalGpuProfiler>(device);
        MTLDepthStencilDescriptor *disabled = [MTLDepthStencilDescriptor new];
        disabled.depthCompareFunction = MTLCompareFunctionAlways;
        disabled.depthWriteEnabled = NO;
        disabledDepth = [device newDepthStencilStateWithDescriptor:disabled];
        if (!disabledDepth)
            throw failure("Create disabled Metal depth state", nil);
        queue = [device newCommandQueue];
        if (!queue)
            throw failure("Create Metal command queue", nil);
        layer = [CAMetalLayer layer];
        layer.device = device;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = NO;
        layer.drawableSize = CGSizeMake(w, h);
        layer.displaySyncEnabled = YES;
        layer.maximumDrawableCount = 3;
        presentationView = view;
        presentationContainer = [CALayer layer];
        presentationContainer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
        presentationContainer.opaque = YES;
        presentationContainer.masksToBounds = YES;
        // Establish a layer-hosting view in AppKit's required order. Turning
        // on backing first lets AppKit initialize/overwrite root-layer state.
        view.layer = presentationContainer;
        view.wantsLayer = YES;
        [presentationContainer addSublayer:layer];
        layoutPresentation();
        NSError *error = nil;
        MTLCompileOptions *options = [MTLCompileOptions new];
        options.fastMathEnabled = NO;
        options.preserveInvariance = YES;
        nativeLibrary = [device newLibraryWithSource:[NSString stringWithUTF8String:nativeShaders]
                                             options:options
                                               error:&error];
        if (!nativeLibrary)
            throw failure("Compile native Metal shaders", error);
        gammaBuffer = [device newBufferWithLength:sizeof(Native::DisplayGamma::entries)
                                          options:MTLResourceStorageModeShared];
        calibrated =
            texture(w, h, displayFormat(), MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        target = texture(w, h, displayFormat(),
                         MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, false);
        if (integrityEpoch)
            presentLineageTarget = lineageAllocation(target, 0);
        white = texture(1, 1, MTLPixelFormatRGBA8Unorm, MTLTextureUsageShaderRead, false);
        black = texture(1, 1, MTLPixelFormatRGBA8Unorm, MTLTextureUsageShaderRead, false);
        blackCube = texture(1, 1, MTLPixelFormatRGBA8Unorm, MTLTextureUsageShaderRead, false, 6);
        uint32_t one = ~0u, zero = 0;
        [white replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:&one bytesPerRow:4];
        [black replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:&zero bytesPerRow:4];
        for (unsigned f = 0; f < 6; ++f)
            [blackCube replaceRegion:MTLRegionMake2D(0, 0, 1, 1)
                         mipmapLevel:0
                               slice:f
                           withBytes:&zero
                         bytesPerRow:4
                       bytesPerImage:4];
        std::fprintf(stderr, "[Metal] native arm64 device=%s resolution=%ux%u scale=%u displayPrecision=%s targetFormat=%u calibratedFormat=%u\n",
                     device.name.UTF8String, w, h, s,
                     precision == MetalDisplayPrecision::Original10 ? "original10" : "compatibility8",
                     unsigned(target.pixelFormat), unsigned(calibrated.pixelFormat));
    }
    ~Impl() {
        // Normal app shutdown may use _Exit, so waitForGpu also finalizes.
        // This is only a last-resort owner rescue after a throwing submit.
        if (preclearStencilCounters.requested) {
            finalizeDeferredStencil(false, StencilFinalization::shutdown);
            endEncoder();
        }
    }
    MTLPixelFormat displayFormat() const noexcept {
        return displayPrecision == MetalDisplayPrecision::Original10 ? MTLPixelFormatRGB10A2Unorm
                                                                    : MTLPixelFormatRGBA8Unorm;
    }
    void layoutPresentation() noexcept {
        NSView *view = presentationView;
        if (!view || view.layer != presentationContainer)
            return;
        const auto bounds = view.bounds;
        const auto backing = [view convertSizeToBacking:bounds.size];
        const auto fit = Metal::presentationLayout(
            width, height, {bounds.origin.x, bounds.origin.y, bounds.size.width, bounds.size.height},
            backing.width, backing.height, view.isFlipped);
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        // Attach/backing/layout transitions may initialize root properties.
        // Reassert the owned presentation contract after AppKit has attached
        // the layer, rather than relying on pre-attachment initial values.
        presentationContainer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
        presentationContainer.opaque = YES;
        presentationContainer.masksToBounds = YES;
        presentationContainer.bounds = NSRectToCGRect(bounds);
        presentationContainer.geometryFlipped = view.isFlipped;
        layer.hidden = !fit.visible;
        layer.frame = fit.visible ? CGRectMake(fit.frame.x, fit.frame.y, fit.frame.width, fit.frame.height)
                                  : CGRectZero;
        if (fit.visible) {
            presentationContainer.contentsScale = (std::max)(fit.scaleX, fit.scaleY);
            layer.contentsScale = presentationContainer.contentsScale;
        }
        // No window/backing transition may silently change the Metal workload.
        // CAMetalLayer remains a child rather than AppKit's view backing layer.
        const auto fixedDrawable = CGSizeMake(width, height);
        if (!CGSizeEqualToSize(layer.drawableSize, fixedDrawable))
            layer.drawableSize = fixedDrawable;
        [CATransaction commit];
    }
    id<MTLTexture> texture(uint32_t w, uint32_t h, MTLPixelFormat format, MTLTextureUsage usage,
                           bool privateStorage = true, unsigned faces = 1, unsigned levels = 1,
                           bool optimizeLosslessly = false) {
        if (!w || !h || w > 16384 || h > 16384)
            throw std::invalid_argument("Unsupported Metal texture extent");
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                     width:w
                                                                                    height:h
                                                                                 mipmapped:NO];
        d.usage = usage;
        d.storageMode = privateStorage ? MTLStorageModePrivate : MTLStorageModeShared;
        d.mipmapLevelCount = levels;
        if (optimizeLosslessly) {
            d.allowGPUOptimizedContents = YES;
            d.compressionType = MTLTextureCompressionTypeLossless;
        }
        if (faces == 6)
            d.textureType = MTLTextureTypeCube;
        id<MTLTexture> t = [device newTextureWithDescriptor:d];
        if (!t)
            throw failure("Allocate Metal texture", nil);
        return t;
    }
    void ensureCommand() {
        if (!command) {
            // A completed page may be pooled/reused during retirement below.
            // No old-command snapshot may be inspected after that point.
            vertexConstantArena.invalidateLastBinding();
            retire(false);
            while (submitted.size() >= maximumFramesInFlight)
                retire(true, true);
            // commandBuffer retains every referenced GPU resource until the
            // command finishes, including cache entries evicted by later CPU frames.
            command = [queue commandBuffer];
            if (commandTimeline && commandTimeline->capturing())
                commandCreation = commandTimeline->beginCommand(CACurrentMediaTime());
            commandFrameId = 0;
            if (!command)
                throw failure("Create Metal command buffer", nil);
        }
    }
    enum class StencilFinalization { boundary, exception, shutdown };
    bool knownOwnedStencil(id<MTLTexture> t) const noexcept {
        return t && t.device == device && t.pixelFormat == MTLPixelFormatDepth32Float_Stencil8 &&
               t.width && t.height && t.depth == 1 && t.textureType == MTLTextureType2D &&
               t.arrayLength == 1 && t.mipmapLevelCount == 1 && t.sampleCount == 1 &&
               !t.parentTexture && !t.buffer && !t.heap && !t.iosurface && !t.isSparse &&
               !t.shareable && !t.remoteStorageTexture && !t.framebufferOnly &&
               t.storageMode != MTLStorageModeMemoryless;
    }
    bool finalizeDeferredStencil(bool discard = false,
                                 StencilFinalization reason = StencilFinalization::boundary) noexcept {
        if (!deferredStencilOwner)
            return false;
        const bool sameOwner = deferredStencilOwner == encoder &&
                               deferredStencilGeneration == encoderGeneration;
        if (!sameOwner) {
            ++preclearStencilCounters.badDeferredOwner;
            encodeOutcome(IntegrityOutcome::unknown, IntegrityReason::invalidState);
            discard = false;
        }
        // The retained owner was created with Unknown; concretize before any
        // end/release. No bare pending-discard state can survive this call.
        [deferredStencilOwner setStencilStoreAction:discard ? MTLStoreActionDontCare : MTLStoreActionStore];
        deferredStencilOwner = nil;
        deferredStencilGeneration = 0;
        if (discard) {
            ++preclearStencilCounters.finalizedDontCare;
            ++preclearStencilCounters.encodedDiscards;
        } else {
            ++preclearStencilCounters.finalizedStore;
            preclearStencilCounters.exceptionStoreFinalizations += reason == StencilFinalization::exception;
            preclearStencilCounters.shutdownStoreFinalizations += reason == StencilFinalization::shutdown;
        }
        return discard;
    }
    struct StencilExceptionGuard {
        Impl *owner = nullptr;
        int exceptions = 0;
        explicit StencilExceptionGuard(Impl &value) noexcept {
            if (value.preclearStencilCounters.requested) {
                owner = &value;
                exceptions = std::uncaught_exceptions();
            }
        }
        ~StencilExceptionGuard() {
            if (owner && std::uncaught_exceptions() > exceptions)
                owner->finalizeDeferredStencil(false, StencilFinalization::exception);
        }
    };
    bool endEncoder(bool discardStencil = false) {
        const bool discarded = finalizeDeferredStencil(discardStencil);
        if (encoder) {
            [encoder endEncoding];
            encoder = nil;
            encodedColor = nil;
            encodedDepth = nil;
            encoderVisibility = nil;
            encoderQuerySlots = 0;
            encoderQueryEnabled = false;
            encoderProfile = MetalGpuProfiler::invalidPass;
            invalidateBindings();
        }
        return discarded;
    }
    void enableQuery() {
        if (activeQuery == SIZE_MAX || encoderQueryEnabled)
            return;
        if (querySlots >= 8192)
            throw std::runtime_error("Metal visibility query budget exceeded");
        const auto capacity = coalesceQueries ? coalescedQueryCapacity : 1;
        if (!encoder || !encoderVisibility || encoderQuerySlots >= capacity)
            throw std::logic_error("Missing unique Metal visibility query slot");
        const size_t offset = encoderQuerySlots * sizeof(uint64_t);
        if (encoderQuerySlots)
            ++queryCounters.reusedQueryRegions;
        ++encoderQuerySlots;
        ++querySlots;
        ++queryCounters.segments;
        queries[activeQuery].segments.push_back({encoderVisibility, offset});
        [encoder setVisibilityResultMode:MTLVisibilityResultModeCounting offset:offset];
        encoderQueryEnabled = true;
    }
    id<MTLRenderCommandEncoder> renderEncoder(MTLRenderPassDescriptor *pass, std::string_view label,
                                              size_t *token = nullptr, PendingClear *fused = nullptr) {
        if (pendingClear && pendingClear != fused)
            flushAdjacentClear();
        const auto index =
            profileFrame ? profileFrame->attachRenderPass(pass, label) : MetalGpuProfiler::invalidPass;
        if (token)
            *token = index;
        auto result = [command renderCommandEncoderWithDescriptor:pass];
        if (result) {
            ++queryCounters.renderEncoders;
            if (fused && pendingClear == fused) {
                pendingClear = nullptr;
                fused->resolved = true;
                ++adjacentClearCounters.fusedEvents;
                adjacentClearCounters.lastFrameId = frames + 1;
                adjacentClearCounters.fusedAttachments += unsigned(fused->color != nil) +
                                                           unsigned(fused->depth != nil);
                adjacentClearCounters.fusedColor += fused->color != nil;
                adjacentClearCounters.fusedDepth += fused->depth && (fused->source->flags & 16);
                adjacentClearCounters.fusedStencil += fused->depth && (fused->source->flags & 32);
            }
        } else
            encodeOutcome(IntegrityOutcome::rejected, IntegrityReason::allocation);
        if (integrityEpoch)
            lastLineageRenderEncoded = result != nil;
        return result;
    }
    id<MTLBlitCommandEncoder> blitEncoder(std::string_view label) {
        flushAdjacentClear();
        id<MTLBlitCommandEncoder> result;
        if (!profileFrame)
            result = [command blitCommandEncoder];
        else {
            auto pass = [MTLBlitPassDescriptor blitPassDescriptor];
            profileFrame->attachBlitPass(pass, label);
            result = [command blitCommandEncoderWithDescriptor:pass];
        }
        if (!result)
            encodeOutcome(IntegrityOutcome::rejected, IntegrityReason::allocation);
        return result;
    }
    void profileDraw(size_t token, std::string_view name) {
        if (profileFrame)
            profileFrame->recordDraw(token, name);
    }
    bool canReuseEncoder(id<MTLTexture> color, id<MTLTexture> depth) const noexcept {
        if (!encoder || encodedColor != color || encodedDepth != depth)
            return false;
        const auto capacity = coalesceQueries ? coalescedQueryCapacity : 1;
        return activeQuery == SIZE_MAX || encoderQueryEnabled ||
               (encoderVisibility && encoderQuerySlots < capacity);
    }
    id<MTLRenderCommandEncoder> begin(id<MTLTexture> color, id<MTLTexture> depth,
                                      std::string_view label = "world",
                                      MTLLoadAction colorLoad = MTLLoadActionLoad,
                                      bool *discardApplied = nullptr, PendingClear *matchingClear = nullptr) {
        if (discardApplied)
            *discardApplied = false;
        PendingClear *fused = nullptr;
        if (pendingClear) {
            // Compare actual allocated resources after every logical surface,
            // optional attachment policy, upload, and helper has been resolved.
            const auto *p = pendingClear;
            if (matchingClear == p && !encoder && colorLoad == MTLLoadActionLoad &&
                (!p->color || (color == p->color && color.width == p->colorWidth &&
                              color.height == p->colorHeight)) &&
                (!p->depth || (depth == p->depth && depth.width == p->depthWidth &&
                              depth.height == p->depthHeight)))
                fused = pendingClear;
            else
                flushAdjacentClear(matchingClear ? ClearFallback::attachment : ClearFallback::barrier);
        }
        ensureCommand();
        if (canReuseEncoder(color, depth)) {
            enableQuery();
            return encoder;
        }
        if (encoder && encodedColor == color && encodedDepth == depth && activeQuery != SIZE_MAX &&
            !encoderQueryEnabled && coalesceQueries && encoderVisibility)
            ++queryCounters.capacitySplits;
        endEncoder();
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        if (color) {
            pass.colorAttachments[0].texture = color;
            pass.colorAttachments[0].loadAction = colorLoad;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        }
        if (depth) {
            pass.depthAttachment.texture = depth;
            pass.depthAttachment.loadAction = MTLLoadActionLoad;
            pass.depthAttachment.storeAction = MTLStoreActionStore;
            pass.stencilAttachment.texture = depth;
            pass.stencilAttachment.loadAction = MTLLoadActionLoad;
            pass.stencilAttachment.storeAction = MTLStoreActionStore;
        }
        const bool deferStencil = preclearStencilCounters.requested && preclearStencilSupported &&
            label == "world" && !coalesceQueries && !adjacentClearCounters.requested &&
            activeQuery == SIZE_MAX && !encoderVisibility && !pendingClear && knownOwnedStencil(depth);
        if (deferStencil)
            pass.stencilAttachment.storeAction = MTLStoreActionUnknown;
        if (fused) {
            const auto &c = *fused->source;
            if (fused->color) {
                pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                pass.colorAttachments[0].clearColor =
                    MTLClearColorMake(c.color[0], c.color[1], c.color[2], c.color[3]);
            }
            if (fused->depth) {
                pass.depthAttachment.loadAction = (c.flags & 16) ? MTLLoadActionClear : MTLLoadActionLoad;
                pass.depthAttachment.clearDepth = std::clamp(c.depth, 0.0f, 1.0f);
                pass.stencilAttachment.loadAction = (c.flags & 32) ? MTLLoadActionClear : MTLLoadActionLoad;
                pass.stencilAttachment.clearStencil = c.stencil;
            }
        }
        if (activeQuery != SIZE_MAX) {
            // A later queried encoder can reset the entire attached result
            // buffer, erasing earlier histogram bins. Give each encoder its
            // own retained buffer, then sum its unique segment offsets after
            // completion. Multiple regions may share this one encoder only.
            // This avoids relying on Metal26's Accumulate API on macOS14+.
            const auto bytes = coalesceQueries ? coalescedQueryCapacity * sizeof(uint64_t) : 256;
            encoderVisibility = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
            if (!encoderVisibility)
                throw failure("Allocate visibility result", nil);
            std::memset(encoderVisibility.contents, 0, encoderVisibility.length);
            ++queryCounters.visibilityBuffers;
            pass.visibilityResultBuffer = encoderVisibility;
        }
        if (deferStencil && preclearFault == MetalPreclearStencilTestAccess::Fault::FreshEncoderNil) {
            preclearFault = MetalPreclearStencilTestAccess::Fault::None;
            encodeOutcome(IntegrityOutcome::rejected, IntegrityReason::allocation);
            throw failure("Simulated nil deferred-stencil encoder dependency", nil);
        }
        encoder = renderEncoder(pass, label, &encoderProfile, fused);
        if (!encoder)
            throw failure("Create Metal render encoder", nil);
        if (integrityEpoch && fused && fused->color) {
            const auto key = fused->source->surfaceKey(0);
            const auto found = surfaces.find(key);
            if (found != surfaces.end() && found->second.texture == color) {
                auto &s = found->second;
                lineageWrite(s.lineageResource);
                presentLineageFrame.color(s.lineageStamp, s.lineageResource, true, true);
            } else
                presentLineageFrame.fail(MetalPresentLineage::resourceUnknown);
        }
        if (preclearStencilCounters.requested || inEncoderStencilCounters.requested ||
            inEncoderPartialStencilCounters.requested)
            ++encoderGeneration;
        if (deferStencil) {
            // No fallible work is allowed between creation and owner arming.
            deferredStencilOwner = encoder;
            deferredStencilGeneration = encoderGeneration;
            ++preclearStencilCounters.deferredStencilEncoders;
        }
        if (discardApplied)
            *discardApplied = color && colorLoad == MTLLoadActionDontCare;
        encodedColor = color;
        encodedDepth = depth;
        if (deferStencil && std::exchange(preclearFailAfterBegin, false))
            throw std::runtime_error("Injected post-deferred-begin regression failure");
        enableQuery();
        return encoder;
    }
    void captureTexture(id<MTLTexture> texture, const std::string &label) {
        if (!captureFrame || !texture || texture.textureType == MTLTextureTypeCube)
            return;
        uint32_t pixelBytes = 0;
        switch (texture.pixelFormat) {
        case MTLPixelFormatRGBA16Float:
        case MTLPixelFormatRGBA16Unorm:
            pixelBytes = 8;
            break;
        case MTLPixelFormatRGBA8Unorm:
        case MTLPixelFormatBGRA8Unorm:
        case MTLPixelFormatRGB10A2Unorm:
        case MTLPixelFormatR32Float:
            pixelBytes = 4;
            break;
        default:
            return;
        }
        const uint32_t width = uint32_t(texture.width), height = uint32_t(texture.height),
                       row = (width * pixelBytes + 255) & ~255u;
        const size_t size = size_t(row) * height;
        if (capturedBytes + size > captureBudget) {
            std::fprintf(stderr, "[MetalInspectSkip] %s budget\n", label.c_str());
            return;
        }
        endEncoder();
        ensureCommand();
        id<MTLBuffer> bytes = [device newBufferWithLength:size options:MTLResourceStorageModeShared];
        if (!bytes)
            throw failure("Allocate explicit diagnostic readback", nil);
        auto blit = blitEncoder("blit");
        [blit copyFromTexture:texture
                         sourceSlice:0
                         sourceLevel:0
                        sourceOrigin:MTLOriginMake(0, 0, 0)
                          sourceSize:MTLSizeMake(width, height, 1)
                            toBuffer:bytes
                   destinationOffset:0
              destinationBytesPerRow:row
            destinationBytesPerImage:size];
        [blit endEncoding];
        captures.push_back({label, bytes, width, height, row, pixelBytes, texture.pixelFormat});
        capturedBytes += size;
    }
    void printCaptures(std::vector<Capture> &completed) {
        for (const auto &c : completed) {
            std::array<double, 4> sum{};
            std::array<float, 4> maximum{};
            uint64_t white = 0, black = 0, nonfinite = 0;
            const auto *bytes = static_cast<const uint8_t *>(c.bytes.contents);
            for (unsigned y = 0; y < c.height; ++y)
                for (unsigned x = 0; x < c.width; ++x) {
                    const auto *pixel = bytes + size_t(y) * c.row + x * c.pixelBytes;
                    std::array<float, 4> value{};
                    if (c.format == MTLPixelFormatRGBA16Float) {
                        for (unsigned lane = 0; lane < 4; ++lane) {
                            uint16_t raw;
                            std::memcpy(&raw, pixel + lane * 2, 2);
                            value[lane] = float(std::bit_cast<_Float16>(raw));
                        }
                    } else if (c.format == MTLPixelFormatRGBA16Unorm) {
                        for (unsigned lane = 0; lane < 4; ++lane) {
                            uint16_t raw;
                            std::memcpy(&raw, pixel + lane * 2, 2);
                            value[lane] = float(raw) / 65535;
                        }
                    } else if (c.format == MTLPixelFormatR32Float) {
                        std::memcpy(&value[0], pixel, 4);
                        value[3] = 1;
                    } else if (c.format == MTLPixelFormatRGB10A2Unorm) {
                        uint32_t raw;
                        std::memcpy(&raw, pixel, 4);
                        for (unsigned lane = 0; lane < 3; ++lane)
                            value[lane] = float((raw >> (lane * 10)) & 1023) / 1023;
                        value[3] = float(raw >> 30) / 3;
                    } else {
                        for (unsigned lane = 0; lane < 4; ++lane)
                            value[lane] = float(pixel[lane]) / 255;
                        if (c.format == MTLPixelFormatBGRA8Unorm)
                            std::swap(value[0], value[2]);
                    }
                    bool allWhite = true, allBlack = true;
                    for (unsigned lane = 0; lane < 4; ++lane) {
                        if (!std::isfinite(value[lane]))
                            ++nonfinite;
                        else {
                            sum[lane] += value[lane];
                            maximum[lane] = std::max(maximum[lane], value[lane]);
                        }
                        if (lane < 3) {
                            allWhite &= value[lane] >= .999f;
                            allBlack &= value[lane] <= .001f;
                        }
                    }
                    white += allWhite;
                    black += allBlack;
                }
            const double pixels = double(c.width) * c.height;
            std::fprintf(stderr,
                         "[MetalInspectPixels] %s size=%ux%u format=%lu mean=%g,%g,%g,%g max=%g,%g,%g,%g "
                         "white=%.5f black=%.5f nonfinite=%llu\n",
                         c.label.c_str(), c.width, c.height, static_cast<unsigned long>(c.format),
                         sum[0] / pixels, sum[1] / pixels, sum[2] / pixels, sum[3] / pixels, maximum[0],
                         maximum[1], maximum[2], maximum[3], white / pixels, black / pixels, nonfinite);
        }
        completed.clear();
    }
    void reportCommandTimeline(const char *finalReason = nullptr) {
        if (!commandTimeline || commandTimelineReported ||
            (!commandTimeline->readyToFlush() && !finalReason)) return;
        commandTimelineReported = true;
        const auto &trace = *commandTimeline;
        std::fprintf(stderr,
            "[MetalCommandTimeline] phase=summary schema=1 reason=%s diagnosticOnly=1 "
            "startFrame=%llu capacity=%zu selected=%zu completed=%zu outstanding=%zu failed=%zu "
            "full=%u allCompleted=%u partial=%u units=host-mach-seconds exclusiveGpuBusy=unknown\n",
            finalReason ? finalReason : "complete", static_cast<unsigned long long>(trace.startFrame()),
            trace.capacity(), trace.selectedCount(), trace.completedCount(), trace.outstandingCount(),
            trace.failedCount(), unsigned(trace.full()), unsigned(trace.allCompleted()),
            unsigned(!trace.readyToFlush()));
        size_t slot = 0;
        for (const auto &r : trace.records()) {
            std::fprintf(stderr,
                "[MetalCommandTimeline] phase=command schema=1 slot=%zu serial=%llu frame=%llu epoch=%llu "
                "pending=%zu status=%llu completed=%u failed=%u afterCommitRecorded=%u "
                "created=%.17g commitBefore=%.17g commitAfter=%.17g kernelStart=%.17g kernelEnd=%.17g "
                "gpuStart=%.17g gpuEnd=%.17g observed=%.17g createdKnown=%u commitBeforeKnown=%u "
                "commitAfterKnown=%u kernelKnown=%u gpuKnown=%u observedKnown=%u\n",
                slot++, static_cast<unsigned long long>(r.serial), static_cast<unsigned long long>(r.frameId),
                static_cast<unsigned long long>(r.integrityEpoch), r.pendingCount,
                static_cast<unsigned long long>(r.actualStatus), unsigned(r.completed), unsigned(r.failed),
                unsigned(r.afterCommitRecorded), r.created, r.commitBefore, r.commitAfter,
                r.kernelStart, r.kernelEnd, r.gpuStart, r.gpuEnd, r.observedHost,
                unsigned(r.createdKnown), unsigned(r.commitBeforeKnown), unsigned(r.commitAfterKnown),
                unsigned(r.kernelTimesKnown), unsigned(r.gpuTimesKnown), unsigned(r.observedHostKnown));
        }
    }
    void retire(bool wait, bool one = false) {
        while (!submitted.empty()) {
            auto &item = submitted.front();
            if (item.command.status < MTLCommandBufferStatusCompleted) {
                if (!wait)
                    break;
                const auto start = std::chrono::steady_clock::now();
                [item.command waitUntilCompleted];
                timing.cpuWaitMilliseconds +=
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                        .count();
            }
            if (commandTimeline && item.timelineToken) {
                const auto status = item.command.status;
                commandTimeline->complete(item.timelineToken, uint64_t(status), item.command.kernelStartTime,
                    item.command.kernelEndTime, item.command.GPUStartTime, item.command.GPUEndTime,
                    CACurrentMediaTime(), item.timing.completedIntegrity.epoch,
                    status == MTLCommandBufferStatusError);
                if (status != MTLCommandBufferStatusError)
                    reportCommandTimeline();
            }
            if (item.command.status == MTLCommandBufferStatusError) {
                reportCommandTimeline("command-error");
                throw failure("Metal command execution", item.command.error);
            }
            const uint64_t frameId = item.timing.submittedFrameId;
            if (frameId) {
                item.timing.completedFrameId = frameId;
                item.timing.gpuSucceeded = item.command.status == MTLCommandBufferStatusCompleted;
                item.timing.gpuMilliseconds =
                    item.command.GPUEndTime > item.command.GPUStartTime
                        ? (item.command.GPUEndTime - item.command.GPUStartTime) * 1000
                        : -1;
                timing.completedFrameId = frameId;
                timing.gpuMilliseconds = item.timing.gpuMilliseconds;
                timing.completedIntegrity = item.timing.completedIntegrity;
                timing.gpuSucceeded = item.timing.gpuSucceeded;
                if (completionCount == completedTimings.size()) {
                    ++timing.droppedCompletionRecords;
                    completionHead = (completionHead + 1) % completedTimings.size();
                    --completionCount;
                }
                item.timing.droppedCompletionRecords = timing.droppedCompletionRecords;
                completedTimings[(completionHead + completionCount) % completedTimings.size()] = item.timing;
                ++completionCount;
            }
            unsigned ordinal = 0;
            for (auto &query : item.queries) {
                uint64_t samples = 0;
                for (const auto &segment : query.segments)
                    samples += static_cast<const uint64_t *>(segment.buffer.contents)
                        [segment.offset / sizeof(uint64_t)];
                if (item.inspected)
                    std::fprintf(stderr, "[MetalInspectQuery] index=%u segments=%zu samples=%llu\n",
                                 ordinal++, query.segments.size(), samples);
                if (query.query && query.query->result)
                    query.query->result->samples.store(samples / (uint64_t(item.scale) * item.scale),
                                                       std::memory_order_release);
            }
            printCaptures(item.captures);
            if (item.profile && frameId)
                item.profile->reportCompleted(item.command);
            if (item.command.status == MTLCommandBufferStatusCompleted)
                vertexConstantArena.completed(item.constantPages);
            submitted.pop_front();
            if (one)
                break;
        }
    }
    void submit(bool wait = true) {
        flushAdjacentClear();
        endEncoder();
        if (command) {
            sealEncodeIntegrity();
            MetalFrameTimings record = timing;
            record.submittedFrameId = commandFrameId;
            record.completedFrameId = 0;
            record.gpuSucceeded = false;
            record.completedIntegrity = commandFrameId ? encodeIntegrity.snapshot()
                                                       : Native::FrameIntegrityProof{};
            submitted.push_back({command, std::move(queries), std::move(captures), record, scale,
                                 captureFrame, profileFrame});
            // Move only after deque insertion succeeds. Every slice remains
            // immutable until this actual command reaches successful retirement.
            submitted.back().constantPages = vertexConstantArena.takeForSubmission();
            if (commandTimeline && commandTimeline->capturing())
                submitted.back().timelineToken = commandTimeline->selectSubmission(
                    commandCreation, commandFrameId, submitted.size(), CACurrentMediaTime());
            [command commit];
            if (commandTimeline && submitted.back().timelineToken)
                commandTimeline->afterCommit(submitted.back().timelineToken, CACurrentMediaTime());
            if (commandFrameId)
                timing.submittedFrameId = commandFrameId;
            queries.clear();
            captures.clear();
            capturedBytes = 0;
            querySlots = 0;
            activeQuery = SIZE_MAX;
            command = nil;
            commandFrameId = 0;
            profileFrame.reset();
        }
        retire(wait);
    }
    Shader hlsl(std::string source, std::string_view entry, bool vertex,
                bool fragmentContractOffHelpers = false, bool compactFragmentBank = false,
                unsigned vertexPrefixBytes = 4096) {
        Metal::TranslatedShader translated;
        try {
            translated = Metal::translateHlsl(source, entry, vertex,
                                             {.fragmentContractOffHelpers = fragmentContractOffHelpers,
                                              .compactFragmentBank = compactFragmentBank,
                                              .vertexPrefix64 = vertexPrefixBytes == 1024,
                                              .vertexPrefix128 = vertexPrefixBytes == 2048});
        } catch (const std::exception &) {
            if (vertex && vertexPrefixBytes != 4096)
                return hlsl(std::move(source), entry, true);
            throw;
        }
        NSError *error = nil;
        MTLCompileOptions *options = [MTLCompileOptions new];
        options.fastMathEnabled = NO;
        options.preserveInvariance = YES;
        id<MTLLibrary> library =
            [device newLibraryWithSource:[[NSString alloc] initWithBytes:translated.source.data()
                                                                  length:translated.source.size()
                                                                encoding:NSUTF8StringEncoding]
                                 options:options
                                   error:&error];
        if (!library) {
            if (vertex && vertexPrefixBytes != 4096)
                return hlsl(std::move(source), entry, true);
            if (!vertex && translated.fragmentBankBytes == 1024)
                return hlsl(std::move(source), entry, false, fragmentContractOffHelpers, false);
            std::fprintf(stderr, "[MetalShader] generated MSL:\n%s\n", translated.source.c_str());
            throw failure("Compile translated original shader", error);
        }
        Shader shader;
        shader.fragmentBankBytes = translated.fragmentBankBytes;
        shader.vertexBankBytes = translated.vertexBankBytes;
        if (!vertex) {
            if (shader.fragmentBankBytes == 1024) ++fragmentBankCounters.qualifiedShaders;
            else ++fragmentBankCounters.fullShaders;
        }
        shader.textures = translated.textures;
        shader.cubes = translated.cubes;
        shader.varyingMask = translated.varyingMask;
        shader.mayDiscard = translated.source.find("discard_fragment()") != std::string::npos;
        shader.function =
            [library newFunctionWithName:[NSString stringWithUTF8String:translated.entry.c_str()]];
        if (!shader.function && vertex && vertexPrefixBytes != 4096)
            return hlsl(std::move(source), entry, true);
        if (!shader.function)
            throw failure("Find translated Metal entry", nil);
        if (vertex) {
            shader.descriptor = [MTLVertexDescriptor vertexDescriptor];
            using V = Native::WorldVertex;
            for (const auto &a : translated.attributes) {
                size_t offset = 0;
                const auto &n = a.name;
                if (n.find("position") != std::string::npos)
                    offset = offsetof(V, position);
                else if (n.find("normal") != std::string::npos)
                    offset = offsetof(V, normal);
                else if (n.find("tex") != std::string::npos) {
                    unsigned i = 0;
                    const auto bracket = n.find('[');
                    if (bracket != std::string::npos)
                        i = unsigned(std::stoul(n.substr(bracket + 1)));
                    offset = offsetof(V, tex) + i * 16;
                } else if (n.find("color") != std::string::npos)
                    offset = offsetof(V, color);
                else if (n.find("indices2") != std::string::npos)
                    offset = offsetof(V, indices2);
                else if (n.find("weights2") != std::string::npos)
                    offset = offsetof(V, weights2);
                else if (n.find("indices") != std::string::npos)
                    offset = offsetof(V, indices);
                else if (n.find("weights") != std::string::npos)
                    offset = offsetof(V, weights);
                else
                    throw std::runtime_error("Unknown translated vertex attribute: " + n);
                auto attribute = shader.descriptor.attributes[a.location];
                attribute.format = MTLVertexFormatFloat4;
                attribute.offset = offset;
                attribute.bufferIndex = 16;
            }
            shader.descriptor.layouts[16].stride = sizeof(V);
            shader.descriptor.layouts[16].stepFunction = MTLVertexStepFunctionPerVertex;
        }
        if (fragmentContractOffHelpers) {
            ++contractOffFragmentCompiles;
            contractOffHelperDefinitions += translated.contractOffHelperCount;
        }
        if (vertex) {
            auto countProgram = [&](MetalVertexPrefixInfo &s, unsigned bytes) {
                if (!s.requested) return;
                if (shader.vertexBankBytes == bytes) ++s.qualifiedPrograms;
                else if (shader.vertexBankBytes == 4096) ++s.fullPrograms;
                else ++s.otherPrefixPrograms;
            };
            countProgram(vertexPrefixCounters, 1024);
            countProgram(vertexPrefix128Counters, 2048);
        }
        ++shaderCompiles;
        return shader;
    }
    std::string vertexSource(const Native::WorldVertexOptions &options, unsigned clip,
                             uint16_t varyingMask = 0x1ff, bool probe = false) {
        std::string source = vertexDefines(options) + engineWorldTemplateSource;
        source += R"(
cbuffer NativeViewport:register(b2){float4 nativeDepthRange;float4 nativePromptTransform;};
cbuffer NativeUserClip:register(b3){float4 nativeClipPlanes[6];uint4 nativeClipControl;};
struct NativeRasterOutput {float4 position:SV_Position;
#if NATIVE_VARYING_MASK & 1
float4 tex0:TEXCOORD0;
#endif
#if NATIVE_VARYING_MASK & 2
float4 tex1:TEXCOORD1;
#endif
#if NATIVE_VARYING_MASK & 4
float4 tex2:TEXCOORD2;
#endif
#if NATIVE_VARYING_MASK & 8
float4 tex3:TEXCOORD3;
#endif
#if NATIVE_VARYING_MASK & 16
float4 tex4:TEXCOORD4;
#endif
#if NATIVE_VARYING_MASK & 32
float4 tex5:TEXCOORD5;
#endif
#if NATIVE_VARYING_MASK & 64
float4 tex6:TEXCOORD6;
#endif
#if NATIVE_VARYING_MASK & 128
float4 tex7:TEXCOORD7;
#endif
#if NATIVE_VARYING_MASK & 256
float4 color:COLOR0;
#endif
#if USER_CLIP == 1
float4 distances0:SV_ClipDistance0;float2 distances1:SV_ClipDistance1;
#endif
};
#if USER_CLIP == 2
// Metal has no primitive cull-distance builtin. Fetch the same immutable
// triangle three times and run the original vertex template for its corners.
// Collapse only a triangle with all three positions outside an enabled plane.
// Ordinary clipping planes still use native clip_distance in the other path.
StructuredBuffer<VertexInput> nativeCullVertices:register(t16);
StructuredBuffer<uint> nativeCullIndices:register(t17);
cbuffer NativeCullRange:register(b4){uint nativeCullFirstIndex;uint3 nativeCullPadding;};
NativeRasterOutput rasterMain(uint id:SV_VertexID){
    uint first=nativeCullFirstIndex+(id/3)*3;
    VertexOutput a=vertexMain(nativeCullVertices[nativeCullIndices[first]]);
    VertexOutput b=vertexMain(nativeCullVertices[nativeCullIndices[first+1]]);
    VertexOutput c0=vertexMain(nativeCullVertices[nativeCullIndices[first+2]]);
    VertexOutput v=vertexMain(nativeCullVertices[nativeCullIndices[nativeCullFirstIndex+id]]);
    bool culled=false;
    [unroll]for(uint p=0;p<6;++p)if(nativeClipControl.x&(1u<<p)){
        culled=culled||(dot(a.position,nativeClipPlanes[p])<0&&dot(b.position,nativeClipPlanes[p])<0&&dot(c0.position,nativeClipPlanes[p])<0);
    }
#else
NativeRasterOutput rasterMain(VertexInput input){
    VertexOutput v=vertexMain(input);
#endif
    NativeRasterOutput o;
#if USER_CLIP == 1
    float distances[6];
    [unroll]for(uint p=0;p<6;++p)distances[p]=(nativeClipControl.x&(1u<<p))?dot(v.position,nativeClipPlanes[p]):1.0;
    o.distances0=float4(distances[0],distances[1],distances[2],distances[3]);
    o.distances1=float2(distances[4],distances[5]);
#endif
    v.position.z=nativeDepthRange.x*v.position.w+(nativeDepthRange.y-nativeDepthRange.x)*v.position.z;
#if USER_CLIP == 2
    if(culled)v.position=float4(0,0,0,1);
#endif
    o.position=v.position;
#if NATIVE_VARYING_MASK & 1
o.tex0=v.tex[0];
#endif
#if NATIVE_VARYING_MASK & 2
o.tex1=v.tex[1];
#endif
#if NATIVE_VARYING_MASK & 4
o.tex2=v.tex[2];
#endif
#if NATIVE_VARYING_MASK & 8
o.tex3=v.tex[3];
#endif
#if NATIVE_VARYING_MASK & 16
o.tex4=v.tex[4];
#endif
#if NATIVE_VARYING_MASK & 32
o.tex5=v.tex[5];
#endif
#if NATIVE_VARYING_MASK & 64
o.tex6=v.tex[6];
#endif
#if NATIVE_VARYING_MASK & 128
o.tex7=v.tex[7];
#endif
#if NATIVE_VARYING_MASK & 256
o.color=v.color;
#endif
    return o;
})";
        // Retain the original template and precise position/skin arithmetic.
        // Only outputs with no live fragment consumer are absent from the ABI,
        // allowing the same precise-safe optimizer to eliminate their work.
        source = "#define USER_CLIP " + std::to_string(clip) + "\n#define NATIVE_VARYING_MASK " +
                 std::to_string(varyingMask) + "\n" + source;
        if (probe) {
            const auto declaration = source.find("cbuffer NativeViewport:");
            if (declaration == std::string::npos || varyingMask != 0x1ff)
                throw std::logic_error("Invalid production vertex probe source");
            source.insert(declaration, "RWStructuredBuffer<uint4> nativeVertexProbe:register(u30);\n");
            if (clip != 2) {
                constexpr std::string_view entry = "rasterMain(VertexInput input){";
                const auto at = source.find(entry);
                if (at == std::string::npos) throw std::logic_error("Missing production vertex entry");
                source.replace(at, entry.size(), "rasterMain(VertexInput input,uint nativeProbeId:SV_VertexID){");
            }
            const std::string id = clip == 2 ? "id" : "nativeProbeId";
            std::string writes = "    nativeVertexProbe[" + id + "*10]=asuint(o.position);\n";
            for (unsigned slot = 0; slot != 8; ++slot)
                writes += "    nativeVertexProbe[" + id + "*10+" + std::to_string(slot + 1) +
                          "]=asuint(o.tex" + std::to_string(slot) + ");\n";
            writes += "    nativeVertexProbe[" + id + "*10+9]=asuint(o.color);\n";
            const auto at = source.rfind("    return o;");
            if (at == std::string::npos) throw std::logic_error("Missing production vertex return");
            source.insert(at, writes);
        }
        return source;
    }
    Shader &vertexShader(const Native::WorldVertexOptions &options, unsigned clip,
                         uint16_t varyingMask = 0x1ff, unsigned bankBytes = 4096) {
        const auto key = vertexKey(options, clip, varyingMask, bankBytes);
        auto found = vertexShaders.find(key);
        if (found != vertexShaders.end()) {
            if (bankBytes != 4096 && found->second.prefixPipelineFailed)
                return vertexShader(options, clip, varyingMask);
            return found->second;
        }
        return vertexShaders.emplace(key, hlsl(vertexSource(options, clip, varyingMask), "rasterMain",
                                               true, false, false, bankBytes)).first->second;
    }
    unsigned selectVertexPrefix(const Native::WorldDraw &draw, bool count = true) {
        auto qualify = [&](MetalVertexPrefixInfo &s, bool qualified) {
            if (count && s.requested) {
                if (qualified) ++s.eligibleDraws;
                else if (draw.options.weights) ++s.skinningFallbacks;
                else ++s.rangeFallbacks;
            }
            return qualified;
        };
        const bool prefix64 = vertexPrefixCounters.requested &&
            qualify(vertexPrefixCounters, Native::worldVertexPrefix64(draw.options, draw.constants.references));
        const bool prefix128 = vertexPrefix128Counters.requested &&
            qualify(vertexPrefix128Counters, Native::worldVertexPrefix128(draw.options, draw.constants.references));
        return prefix64 ? 1024u : prefix128 ? 2048u : 4096u;
    }
    void countVertexPrefixProgramFallback(unsigned bytes) noexcept {
        if (bytes == 1024) ++vertexPrefixCounters.programFallbacks;
        else if (bytes == 2048) ++vertexPrefix128Counters.programFallbacks;
    }
    void bindWorldVertexBank(id<MTLRenderCommandEncoder> encoder, const Shader &shader,
                             const Native::WorldVertexConstants &constants) {
        if (!vertexPrefixCounters.requested && !vertexPrefix128Counters.requested) {
            bindVertexConstants(encoder, 0, constants.vectors.data(), sizeof(constants.vectors));
            return;
        }
        const auto uploads = constantUploads;
        const unsigned boundBytes = shader.vertexBankBytes;
        bindVertexConstants(encoder, 0, constants.vectors.data(), boundBytes);
        const bool uploaded = uploads != constantUploads;
        auto countTransport = [&](MetalVertexPrefixInfo &s, unsigned bytes) {
            if (!s.requested) return;
            ++s.calls;
            const bool compact = boundBytes == bytes, full = boundBytes == 4096;
            if (compact) ++s.appliedDraws;
            else if (full) ++s.fullCalls;
            else ++s.otherPrefixCalls;
            if (uploaded) {
                s.uploadedBytes += boundBytes;
                if (compact) { ++s.compactUploads; s.compactUploadedBytes += boundBytes; }
                else if (full) { ++s.fullUploads; s.fullUploadedBytes += boundBytes; }
                else { ++s.otherPrefixUploads; s.otherPrefixUploadedBytes += boundBytes; }
            } else if (compact) ++s.compactHits;
            else if (full) ++s.fullHits;
            else ++s.otherPrefixHits;
        };
        countTransport(vertexPrefixCounters, 1024);
        countTransport(vertexPrefix128Counters, 2048);
    }
    Shader *fragmentShader(const Native::WorldDraw &draw, unsigned flags) {
        std::string_view name = draw.fragmentName;
        if (name.empty())
            name = draw.material == Native::WorldMaterial::motion ? "XRShader_MotionMap"
                   : draw.material == Native::WorldMaterial::ndsp ? "XRShader_FP20_NDSP"
                                                                  : "";
        if (name.empty())
            return nullptr;
        // Alpha-to-coverage forces the original wrapper comparison to Always.
        // Specialize that known draw state only; original shader KIL remains.
        const bool alphaAlways =
            nativeAlphaAlways && ((word(draw.attributes.data() + 92) & 1) || draw.attributes[97] == 8);
        const FragmentKey key{name, flags, alphaAlways, contractOffHelpers, fragmentBankCounters.requested};
        auto found = fragmentShaders.find(key);
        if (found != fragmentShaders.end())
            return &found->second;
        const WorldFragmentSource *selected = nullptr;
        for (const auto &source : worldFragmentSources)
            if (name == source.name && flags == source.flags) {
                selected = &source;
                break;
            }
        if (!selected)
            throw std::runtime_error("Unsupported original fragment permutation " + std::string(name) + ":" +
                                     std::to_string(flags));
        std::string source = "#define pixelMain originalPixelMain\n#define DARK_NATIVE_ALPHA_ALWAYS " +
                             std::to_string(alphaAlways) + "\n";
        source += "cbuffer NativeSamplerBias:register(b6){float4 nativeLodBias[4];};\n";
        if (nativeRsq && (name == "XRShader_FP20_LF" || name == "XRShader_FP20_LFM")) {
            if (std::string_view(selected->source).find("DARK_ARB_RSQ_SCALAR(") == std::string_view::npos)
                throw std::runtime_error(
                    "Native RSQ requested without Metal operation tags; rebuild NativeShaders");
            source += "#define DARK_ARB_RSQ_SCALAR(x) rsqrt(abs(x))\n";
            std::fprintf(stderr, "[MetalMath] nativeRSQ program=%.*s flags=%u\n", int(name.size()),
                         name.data(), flags);
        }
        source += selected->source;
        // Metal sampler objects do not carry D3D11's signed LOD bias. Move
        // that draw-time value into the equivalent explicit shader operation.
        for (unsigned slot = 0; slot < 16; ++slot) {
            const auto textureName = "texture" + std::to_string(slot);
            const auto call = textureName + ".Sample(";
            size_t next = 0;
            while ((next = source.find(call, next)) != std::string::npos) {
                const size_t opening = next + call.size() - 1;
                size_t close = opening + 1;
                unsigned depth = 1;
                for (; close < source.size() && depth; ++close) {
                    if (source[close] == '(')
                        ++depth;
                    else if (source[close] == ')')
                        --depth;
                }
                if (depth)
                    throw std::runtime_error("Unbalanced generated texture sample");
                const auto bias =
                    ",nativeLodBias[" + std::to_string(slot / 4) + "]." + std::string(1, "xyzw"[slot % 4]);
                source.insert(close - 1, bias);
                source.replace(next + textureName.size(), 7, ".SampleBias");
                next = close + bias.size() + 4;
            }
        }
        if (name == "MRenderXenon_Attrib_TexEnvMode01")
            source += R"(
cbuffer NativeBlurCopy:register(b3){float blurCopyInverseScale;uint blurCopyMask;uint2 blurCopySize;};
float4 blurCopyPixelMain(Fragment input){
    if(blurCopyMask&1u){float2 p=input.tex[0].xy*float2(blurCopySize)-0.5;
        input.tex[0].xy=(floor(p)+1.0+(frac(p)-0.5)*blurCopyInverseScale)/float2(blurCopySize);}
    return originalPixelMain(input);
}
#define originalPixelMain blurCopyPixelMain
)";
        if (name == "XRUtil_ShrinkTexture8" || name == "XREngine_GaussClamped")
            source += R"(
cbuffer NativeBloom:register(b4){float bloomRenderScale;uint bloomSnap;uint2 bloomPadding;};
float4 bloomPixelMain(Fragment input){
    float4 dx=ddx(input.tex[0]),dy=ddy(input.tex[0]);
    if(bloomSnap){float2 offset=(floor(input.position.xy/bloomRenderScale)+0.5)*bloomRenderScale-input.position.xy;
        input.tex[0]+=dx*offset.x+dy*offset.y;}
    return originalPixelMain(input);
}
#define originalPixelMain bloomPixelMain
)";
        source += R"(
#undef pixelMain
cbuffer NativeAlphaTest:register(b2){uint alphaFunction;float alphaReference;uint2 alphaPadding;};
float4 pixelMain(Fragment input):SV_Target {
float4 color=originalPixelMain(input);
#if !DARK_NATIVE_ALPHA_ALWAYS
bool passes=alphaFunction==8 ||(alphaFunction==2&&color.a<alphaReference)||(alphaFunction==3&&color.a==alphaReference)||
(alphaFunction==4&&color.a<=alphaReference)||(alphaFunction==5&&color.a>alphaReference)||
(alphaFunction==6&&color.a!=alphaReference)||(alphaFunction==7&&color.a>=alphaReference);
if(!passes)discard;
#endif
return color;
})";
        auto compiled = hlsl(std::move(source), "pixelMain", false, contractOffHelpers,
                             fragmentBankCounters.requested);
        if (alphaAlways) {
            const std::string_view original = selected->source;
            if (original.find("clip(") == std::string_view::npos &&
                original.find("discard") == std::string_view::npos && compiled.mayDiscard)
                throw std::runtime_error("Always alpha wrapper unexpectedly retained a discard in " +
                                         std::string(name));
            std::fprintf(stderr, "[MetalAlpha] specialized Always program=%.*s flags=%u shaderDiscard=%u\n",
                         int(name.size()), name.data(), flags, unsigned(compiled.mayDiscard));
        }
        return &fragmentShaders
                    .emplace(FragmentKey{selected->name, selected->flags, alphaAlways, contractOffHelpers,
                                         fragmentBankCounters.requested},
                             std::move(compiled))
                    .first->second;
    }
    id<MTLRenderPipelineState> pipeline(std::string_view label, id<MTLFunction> vs, id<MTLFunction> fs,
                                        MTLVertexDescriptor *layout, MTLPixelFormat color,
                                        MTLPixelFormat depth, uint32_t flags = 0,
                                        const uint8_t *attributes = nullptr, bool simpleBlend = false,
                                        uint32_t *requiredTextures = nullptr,
                                        uint32_t *requiredCubes = nullptr,
                                        bool unusedColorAttachment = false,
                                        const Pipeline **diagnosticPipeline = nullptr) {
        const PipelineKey key{reinterpret_cast<uintptr_t>((__bridge void *)vs),
                              reinterpret_cast<uintptr_t>((__bridge void *)fs),
                              uint32_t(color),
                              uint32_t(depth),
                              flags & 0x01100009u,
                              attributes ? attributes[144] : uint8_t(0),
                              attributes ? attributes[145] : uint8_t(0),
                              simpleBlend,
                              attributes != nullptr,
                              unusedColorAttachment};
        if (auto it = pipelines.find(key); it != pipelines.end()) {
            if (fs && !it->second.reflectionKnown)
                encodeOutcome(IntegrityOutcome::unknown, IntegrityReason::missingInput);
            if (requiredTextures)
                *requiredTextures = it->second.textures;
            if (requiredCubes)
                *requiredCubes = it->second.cubes;
            if (diagnosticPipeline)
                *diagnosticPipeline = &it->second;
            return it->second.state;
        }
        MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = vs;
        desc.fragmentFunction = fs;
        desc.vertexDescriptor = layout;
        desc.colorAttachments[0].pixelFormat = color;
        desc.depthAttachmentPixelFormat = depth;
        desc.stencilAttachmentPixelFormat = depth;
        desc.alphaToCoverageEnabled = (flags & 1) != 0;
        if (color != MTLPixelFormatInvalid) {
            auto c = desc.colorAttachments[0];
            c.writeMask =
                attributes
                    ? MTLColorWriteMask(((flags & 0x100000) ? MTLColorWriteMaskRed | MTLColorWriteMaskGreen |
                                                                  MTLColorWriteMaskBlue
                                                            : 0) |
                                        ((flags & 0x1000000) ? MTLColorWriteMaskAlpha : 0))
                    : MTLColorWriteMaskAll;
            c.blendingEnabled = simpleBlend || (flags & 8);
            if (!unusedColorAttachment && simpleBlend) {
                c.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
                c.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
                c.sourceAlphaBlendFactor = MTLBlendFactorOne;
                c.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            } else if (!unusedColorAttachment && (flags & 8)) {
                c.sourceRGBBlendFactor = blendFactor(attributes[144]);
                c.destinationRGBBlendFactor = blendFactor(attributes[145]);
                c.sourceAlphaBlendFactor = blendFactor(attributes[144], true);
                c.destinationAlphaBlendFactor = blendFactor(attributes[145], true);
            }
            // A no-fragment depth pass may carry an existing color resource
            // solely to retain compatible tile attachments. It never produces
            // logical color output, even if captured color-write bits are stale.
            if (unusedColorAttachment) {
                c.writeMask = MTLColorWriteMaskNone;
                c.blendingEnabled = NO;
            }
        }
        NSError *error = nil;
        MTLRenderPipelineReflection *reflection = nil;
        id<MTLRenderPipelineState> result =
            [device newRenderPipelineStateWithDescriptor:desc
                                                 options:MTLPipelineOptionArgumentInfo
                                              reflection:&reflection
                                                   error:&error];
        if (!result)
            throw failure(("Create Metal pipeline " + std::string(label)).c_str(), error);
        Pipeline compiled{result};
        compiled.colorWriteMask = desc.colorAttachments[0].writeMask;
        compiled.sampleCount = uint32_t(desc.rasterSampleCount);
        compiled.fragmentPresent = desc.fragmentFunction != nil;
        compiled.alphaToCoverage = desc.alphaToCoverageEnabled;
        // A real reflection object with no active arguments is known-empty.
        // Nil reflection must not make an unknown fragment interface appear to
        // require no resources, including on later cache reuse.
        compiled.reflectionKnown = !fs || reflection != nil;
        if (!compiled.reflectionKnown)
            encodeOutcome(IntegrityOutcome::unknown, IntegrityReason::missingInput);
        // Reflect the executable Metal program, as the D3D11 path reflects
        // optimized bytecode. Pre-optimization SPIR-V retains samples whose
        // temporaries never reach an output (NDSEATP slots3/4/8 in flags0).
        // Treating those declarations as required drops valid lighting draws.
        for (MTLArgument *argument in reflection.fragmentArguments) {
            if (!argument.active || argument.type != MTLArgumentTypeTexture)
                continue;
            if (argument.index >= 16)
                throw std::runtime_error("Compiled Metal texture slot exceeds engine budget");
            compiled.textures |= 1u << argument.index;
            if (argument.textureType == MTLTextureTypeCube)
                compiled.cubes |= 1u << argument.index;
        }
        if (inactiveHelperBindCounters.requested || MetalWorldCpu::canObserveUniformActivity())
            compiled.uniformActivity = MetalUniformActivity::fromReflection(reflection);
        if (requiredTextures)
            *requiredTextures = compiled.textures;
        if (requiredCubes)
            *requiredCubes = compiled.cubes;
        const auto inserted = pipelines.emplace(std::move(key), compiled).first;
        if (diagnosticPipeline)
            *diagnosticPipeline = &inserted->second;
        return result;
    }
    id<MTLDepthStencilState> depthState(uint32_t flags, const uint8_t *a) {
        const uint32_t stateFlags = flags & 0x4086u;
        if (stateLookupCounters.requested) {
            ++stateLookupCounters.depthRequests;
            std::array<uint8_t, 11> key;
            std::memcpy(key.data(), &stateFlags, sizeof(stateFlags));
            key[4] = a[96];
            std::memcpy(key.data() + 5, a + 120, 4);
            std::memcpy(key.data() + 9, a + 125, 2);
            if (lastDepthLookupState && key == lastDepthLookupKey) {
                ++stateLookupCounters.depthHits;
                stateLookupCounters.depthLastAppliedFrame = frames + 1;
                stateLookupCounters.lastAppliedFrame = frames + 1;
                return lastDepthLookupState;
            }
            ++stateLookupCounters.depthSlowRequests;
        }
        std::string key(reinterpret_cast<const char *>(&stateFlags), sizeof(stateFlags));
        key.append(reinterpret_cast<const char *>(a + 96), 1);
        key.append(reinterpret_cast<const char *>(a + 120), 4);
        key.append(reinterpret_cast<const char *>(a + 125), 2);
        if (auto it = depthStates.find(key); it != depthStates.end()) {
            if (stateLookupCounters.requested && it->second) {
                std::memcpy(lastDepthLookupKey.data(), key.data(), lastDepthLookupKey.size());
                lastDepthLookupState = it->second;
                ++stateLookupCounters.depthConfirmedUpdates;
            }
            return it->second;
        }
        MTLDepthStencilDescriptor *desc = [MTLDepthStencilDescriptor new];
        desc.depthCompareFunction = (flags & 2) ? depthCompare(a[96]) : MTLCompareFunctionAlways;
        desc.depthWriteEnabled = (flags & 4) != 0;
        if (flags & 0x4000) {
            auto face = [&](const uint8_t *p) {
                MTLStencilDescriptor *s = [MTLStencilDescriptor new];
                s.stencilCompareFunction = stencilCompare(p[0] >> 4);
                s.stencilFailureOperation = stencilOperation(p[0]);
                s.depthStencilPassOperation = stencilOperation(p[1]);
                s.depthFailureOperation = stencilOperation(p[1] >> 4);
                s.readMask = a[125];
                s.writeMask = a[126];
                return s;
            };
            desc.frontFaceStencil = face(a + 120);
            desc.backFaceStencil = face(a + ((flags & 0x80) ? 122 : 120));
        }
        auto state = [device newDepthStencilStateWithDescriptor:desc];
        if (!state)
            throw failure("Create Metal depth/stencil state", nil);
        const auto inserted = depthStates.emplace(key, state);
        if (stateLookupCounters.requested && inserted.second && inserted.first->second) {
            std::memcpy(lastDepthLookupKey.data(), key.data(), lastDepthLookupKey.size());
            lastDepthLookupState = inserted.first->second;
            ++stateLookupCounters.depthConfirmedUpdates;
        }
        // Preserve the original return even on an unexpected duplicate. A
        // transient state not inserted into the map must never be borrowed.
        return state;
    }
    id<MTLSamplerState> sampler(Native::WorldSampler source, bool clamp = false, bool forcePoint = false) {
        if (!source.valid) {
            source.minLinear = source.magLinear = source.mipLinear = true;
            source.maxLevel = 15;
            source.anisotropy = 1;
            source.address.fill(clamp ? 2 : 0);
        }
        // Projector tfetch reads point depths before comparison. Normalize
        // invalid/default samplers first so addressing, border and LOD remain
        // the effective captured/fallback values.
        if (forcePoint) {
            source.minLinear = source.magLinear = source.mipLinear = false;
            source.anisotropy = 1;
        }
        const std::array<uint8_t, 10> key{uint8_t(source.minLinear),
                                          uint8_t(source.magLinear),
                                          uint8_t(source.mipLinear),
                                          source.address[0],
                                          source.address[1],
                                          source.address[2],
                                          source.anisotropy,
                                          source.minLevel,
                                          uint8_t(source.baseOnly ? source.minLevel : source.maxLevel),
                                          source.border};
        if (stateLookupCounters.requested) {
            ++stateLookupCounters.samplerRequests;
            const auto &primary = samplerLookupEntries[samplerLookupMru];
            if (primary.state && primary.key == key) {
                ++stateLookupCounters.samplerPrimaryHits;
                const auto frame = encodeFrameActive ? encodeIntegrity.snapshot().frameId : commandFrameId;
                stateLookupCounters.samplerLastAppliedFrame = frame;
                stateLookupCounters.lastAppliedFrame = frame;
                return primary.state;
            }
            const unsigned other = samplerLookupMru ^ 1u;
            const auto &secondary = samplerLookupEntries[other];
            if (secondary.state && secondary.key == key) {
                samplerLookupMru = other;
                ++stateLookupCounters.samplerSecondaryHits;
                const auto frame = encodeFrameActive ? encodeIntegrity.snapshot().frameId : commandFrameId;
                stateLookupCounters.samplerLastAppliedFrame = frame;
                stateLookupCounters.lastAppliedFrame = frame;
                return secondary.state;
            }
            ++stateLookupCounters.samplerSlowRequests;
        }
        if (auto it = samplers.find(key); it != samplers.end()) {
            if (stateLookupCounters.requested && it->second) {
                const unsigned replace = samplerLookupMru ^ 1u;
                samplerLookupEntries[replace].key = key;
                samplerLookupEntries[replace].state = it->second;
                samplerLookupMru = replace;
                ++stateLookupCounters.samplerConfirmedUpdates;
            }
            return it->second;
        }
        MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
        d.minFilter = source.minLinear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        d.magFilter = source.magLinear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        d.mipFilter = source.mipLinear ? MTLSamplerMipFilterLinear : MTLSamplerMipFilterNearest;
        d.sAddressMode = addressMode(source.address[0]);
        d.tAddressMode = addressMode(source.address[1]);
        d.rAddressMode = addressMode(source.address[2]);
        d.maxAnisotropy = std::clamp(unsigned(source.anisotropy), 1u, 16u);
        d.lodMinClamp = source.minLevel;
        d.lodMaxClamp = source.baseOnly ? source.minLevel : source.maxLevel;
        d.borderColor =
            source.border ? MTLSamplerBorderColorOpaqueWhite : MTLSamplerBorderColorTransparentBlack;
        auto state = [device newSamplerStateWithDescriptor:d];
        if (!state)
            throw failure("Create Metal sampler", nil);
        const auto inserted = samplers.emplace(key, state);
        if (stateLookupCounters.requested && inserted.second && inserted.first->second) {
            const unsigned replace = samplerLookupMru ^ 1u;
            samplerLookupEntries[replace].key = key;
            samplerLookupEntries[replace].state = inserted.first->second;
            samplerLookupMru = replace;
            ++stateLookupCounters.samplerConfirmedUpdates;
        }
        return state;
    }
    id<MTLTexture> image(const std::shared_ptr<const ColorImage> &source) {
        if (!source || !source->valid())
            throw std::invalid_argument("Invalid immutable color image");
        if (auto it = images.find(source.get()); it != images.end()) {
            it->second.used = draws;
            return it->second.texture;
        }
        // Keep the experiment out of new image uploads, optimization/mipmap
        // commands and cache replacement, even when those resources cannot alias.
        flushAdjacentClear();
        while (!images.empty() && imageBytes + source->bytes() > imageBudget) {
            auto oldest = std::min_element(images.begin(), images.end(), [](const auto &a, const auto &b) {
                return a.second.used < b.second.used;
            });
            imageBytes -= oldest->second.image->bytes();
            imageAllocatedBytes -= oldest->second.allocatedBytes;
            const auto format = oldest->second.texture.pixelFormat;
            if (format == MTLPixelFormatBC1_RGBA || format == MTLPixelFormatBC3_RGBA)
                bcAllocatedBytes -= oldest->second.allocatedBytes;
            images.erase(oldest);
        }
        const auto levels = source->authoredMips
                                ? unsigned(source->mips.size() + 1)
                                : unsigned(std::bit_width(std::max(source->width, source->height)));
        const auto &original = source->originalBC.value;
        // The engine attaches this proof only to unchanged, identity-selected
        // original BC1/BC3 blocks. Provenance tags or matching RGBA dimensions
        // alone never enable a compressed upload. Keep incomplete/non-authored
        // resources on the established RGBA path, including generated mips.
        const bool validOriginal = source->authoredMips && original &&
            original->matches(source->width, source->height, source->faces, source->firstMip, levels);
        // Keep unusual base extents on RGBA until their native upload shape is
        // validated. Authored 2x2/1x1 mip tails retain their original dimensions.
        const bool blockAligned = source->width % 4 == 0 && source->height % 4 == 0;
        const bool nativeBc = nativeBcRequested && nativeBcSupported && validOriginal && blockAligned;
        if (nativeBcRequested && !nativeBc)
            encodeOutcome(IntegrityOutcome::fallback);
        if (nativeBcRequested && original && !validOriginal) {
            ++bcRejectedProofs;
            if (bcRejectedProofs <= 8)
                std::fprintf(stderr, "[MetalBCFallback] reason=invalid-original-block-proof\n");
        } else if (nativeBcRequested && nativeBcSupported && validOriginal && !blockAligned) {
            ++bcUnsupportedShapes;
            if (bcUnsupportedShapes <= 8)
                std::fprintf(stderr, "[MetalBCFallback] reason=unaligned-base-extent width=%u height=%u\n",
                             source->width, source->height);
        }
        const auto format = nativeBc ? (original->format == OriginalBCFormat::bc1
                                           ? MTLPixelFormatBC1_RGBA : MTLPixelFormatBC3_RGBA)
                                     : MTLPixelFormatRGBA8Unorm;
        const bool optimize = optimizeTextures && !nativeBc;
        auto t = texture(source->width, source->height, format, MTLTextureUsageShaderRead,
                         false, source->faces, levels, optimize);
        for (unsigned level = source->firstMip; level < (source->authoredMips ? levels : 1); ++level) {
            const auto &bytes = nativeBc ? original->levels[level]
                                       : (level ? source->mips[level - 1] : source->pixels);
            auto w = std::max(1u, source->width >> level), h = std::max(1u, source->height >> level);
            const size_t rowBytes = nativeBc ? size_t((w + 3) / 4) * original->blockBytes()
                                            : size_t(w) * 4;
            const size_t faceBytes = nativeBc ? original->levelFaceBytes(level) : rowBytes * h;
            for (unsigned f = 0; f < source->faces; ++f)
                [t replaceRegion:MTLRegionMake2D(0, 0, w, h)
                      mipmapLevel:level
                            slice:f
                        withBytes:bytes.data() + f * faceBytes
                      bytesPerRow:rowBytes
                    bytesPerImage:faceBytes];
        }
        const bool generateMips = !source->authoredMips && levels > 1;
        if (generateMips || optimize) {
            // CPU-owned image generations never change after publication.
            // Optimize once, after every authored upload/generated mip and
            // before the first GPU read. Splitting an active world encoder
            // retains query segments and invalidates its cached bindings.
            endEncoder();
            ensureCommand();
            auto blit = blitEncoder(optimize ? "optimize immutable RGBA" : "blit");
            if (generateMips)
                [blit generateMipmapsForTexture:t];
            if (optimize) {
                for (unsigned level = source->firstMip; level < levels; ++level)
                    for (unsigned face = 0; face < source->faces; ++face) {
                        [blit optimizeContentsForGPUAccess:t slice:face level:level];
                        ++optimizedSubresources;
                    }
                ++textureOptimizations;
            }
            [blit endEncoding];
        }
        const auto allocated = size_t(t.allocatedSize);
        images.emplace(source.get(), Texture{source, t, draws, allocated, optimize});
        imageBytes += source->bytes();
        imageAllocatedBytes += allocated;
        if (nativeBc) {
            bcAllocatedBytes += allocated;
            bcUploadBytes += original->bytes();
            (format == MTLPixelFormatBC1_RGBA ? bc1Uploads : bc3Uploads)++;
            if (bc1Uploads + bc3Uploads <= 64)
                std::fprintf(stderr,
                             "[MetalBC] format=%s actualPixelFormat=%lu width=%u height=%u faces=%u "
                             "mips=%u firstMip=%u originalBytes=%zu allocatedBytes=%zu\n",
                             format == MTLPixelFormatBC1_RGBA ? "BC1_RGBA" : "BC3_RGBA",
                             static_cast<unsigned long>(t.pixelFormat), source->width, source->height,
                             source->faces, levels, source->firstMip, original->bytes(), allocated);
        }
        ++uploads;
        return t;
    }
    Geometry &geometry(const std::shared_ptr<const Native::StoredGeometry> &source, bool vertex) {
        auto &cache = vertex ? vertices : indices;
        auto &profile = vertex ? vertexProfile : indexProfile;
        if (auto found = cache.find(source.get())) {
            if (profileGeometry)
                ++profile.hits;
            found->used = draws;
            return *found;
        }
        flushAdjacentClear();
        uint64_t decodeStart = 0;
        if (profileGeometry) {
            ++profile.misses;
            if (!source->address && !source->id)
                ++profile.immediateMisses;
            else
                ++profile.storedMisses;
            if (!vertex) {
                const auto size = source->indices.size() * sizeof(uint16_t);
                ++(size <= 64 ? profile.smallMisses
                              : size <= 16384 ? profile.mediumMisses : profile.largeMisses);
                if (source->indices.size() == 6) {
                    constexpr std::array<uint16_t, 6> quadA{0, 1, 2, 0, 2, 3};
                    constexpr std::array<uint16_t, 6> quadB{0, 1, 2, 2, 1, 3};
                    profile.quad012023Misses += !std::memcmp(source->indices.data(), quadA.data(), 12);
                    profile.quad012213Misses += !std::memcmp(source->indices.data(), quadB.data(), 12);
                }
            }
            decodeStart = geometryClockNs();
        }
        Geometry g;
        g.source = source;
        g.used = draws;
        uint64_t uploadStart = 0;
        if (vertex) {
            std::vector<Native::WorldVertex> converted;
            if (!Native::decodeWorldVertices(*source, converted))
                throw std::runtime_error("Original vertex decode failed");
            g.count = uint32_t(converted.size());
            if (converted.empty())
                throw std::runtime_error("Empty world vertex snapshot");
            for (unsigned lane = 0; lane < 8; ++lane) {
                const float first = lane < 4 ? converted[0].indices[lane] : converted[0].indices2[lane - 4];
                g.indexBounds[lane].fill(first);
            }
            for (const auto &v : converted)
                for (unsigned lane = 0; lane < 8; ++lane) {
                    const float value = lane < 4 ? v.indices[lane] : v.indices2[lane - 4];
                    g.indexBounds[lane][0] = std::min(g.indexBounds[lane][0], value);
                    g.indexBounds[lane][1] = std::max(g.indexBounds[lane][1], value);
                }
            g.bytes = converted.size() * sizeof(converted[0]);
            if (profileGeometry) {
                uploadStart = geometryClockNs();
                profile.decodeNs += uploadStart - decodeStart;
            }
            g.buffer = [device newBufferWithBytes:converted.data()
                                           length:g.bytes
                                          options:MTLResourceStorageModeShared];
        } else {
            g.count = uint32_t(source->indices.size());
            if (!source->indices.empty())
                g.maximumIndex = *std::max_element(source->indices.begin(), source->indices.end());
            g.bytes = source->indices.size() * 2;
            if (profileGeometry) {
                uploadStart = geometryClockNs();
                profile.decodeNs += uploadStart - decodeStart;
            }
            g.buffer = [device newBufferWithBytes:source->indices.data()
                                           length:g.bytes
                                          options:MTLResourceStorageModeShared];
        }
        if (profileGeometry)
            profile.uploadNs += geometryClockNs() - uploadStart;
        if (!g.buffer)
            throw failure("Upload original geometry", nil);
        if (profileGeometry)
            g.profiledResourceAllocatedBytes = size_t(g.buffer.allocatedSize);
        while (cache.needsEviction(g.bytes)) {
            const uint64_t evictionStart = profileGeometry ? geometryClockNs() : 0;
            if (profileGeometry)
                ++profile.scannedCandidates;
            const auto *oldest = cache.oldest();
            if (profileGeometry)
                profile.scanNs += geometryClockNs() - evictionStart;
            if (profileGeometry) {
                --profile.entries;
                profile.requestedBytes -= oldest->bytes + oldest->profiledCullBytes;
                profile.resourceAllocatedBytes -= oldest->profiledResourceAllocatedBytes;
                profile.cullBytes -= oldest->profiledCullBytes;
                ++profile.evictions;
            }
            const uint64_t releaseStart = profileGeometry ? geometryClockNs() : 0;
            cache.evictOldest();
            if (profileGeometry) {
                const auto end = geometryClockNs();
                const auto elapsed = end - evictionStart;
                profile.releaseNs += end - releaseStart;
                profile.evictionNs += elapsed;
                profile.worstEvictionNs = std::max(profile.worstEvictionNs, elapsed);
            }
        }
        ++uploads;
        const auto primaryBytes = g.bytes;
        auto &result = cache.insert(source.get(), std::move(g), primaryBytes);
        if (profileGeometry) {
            ++profile.entries;
            profile.requestedBytes += result.bytes;
            profile.resourceAllocatedBytes += result.profiledResourceAllocatedBytes;
            profile.updatePeaks();
        }
        return result;
    }
    Surface &surface(uint64_t key, uint32_t w, uint32_t h, bool depth) {
        if (pendingClear) {
            auto found = surfaces.find(key);
            if (found == surfaces.end() || !found->second.texture || found->second.width < w ||
                found->second.height < h)
                flushAdjacentClear(ClearFallback::growth);
        }
        auto &result = surfaces[key];
        if (result.texture && result.width >= w && result.height >= h)
            return result;
        w = std::max(w, result.width);
        h = std::max(h, result.height);
        endEncoder();
        auto old = result.texture;
        bool lineageClearEncoded = false, lineageGrowthEncoded = false, lineageParentDefined = false;
        if (integrityEpoch && !depth && old)
            lineageParentDefined = presentLineageFrame.defined(result.lineageStamp.definition, result.lineageResource);
        auto next = texture(w * scale, h * scale,
                            depth ? MTLPixelFormatDepth32Float_Stencil8 : MTLPixelFormatRGBA16Float,
                            MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        ensureCommand();
        MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
        if (depth) {
            p.depthAttachment.texture = next;
            p.depthAttachment.loadAction = MTLLoadActionClear;
            p.depthAttachment.storeAction = MTLStoreActionStore;
            p.depthAttachment.clearDepth = 0;
            p.stencilAttachment.texture = next;
            p.stencilAttachment.loadAction = MTLLoadActionClear;
            p.stencilAttachment.storeAction = MTLStoreActionStore;
        } else {
            p.colorAttachments[0].texture = next;
            p.colorAttachments[0].loadAction = MTLLoadActionClear;
            p.colorAttachments[0].storeAction = MTLStoreActionStore;
        }
        [renderEncoder(p, "surface-initialize") endEncoding];
        if (integrityEpoch && !depth)
            lineageClearEncoded = lastLineageRenderEncoded;
        if (old) {
            auto blit = blitEncoder("blit");
            [blit copyFromTexture:old
                      sourceSlice:0
                      sourceLevel:0
                     sourceOrigin:MTLOriginMake(0, 0, 0)
                       sourceSize:MTLSizeMake(old.width, old.height, 1)
                        toTexture:next
                 destinationSlice:0
                 destinationLevel:0
                destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit endEncoding];
            if (integrityEpoch && !depth)
                lineageGrowthEncoded = blit != nil;
        }
        result = {next, w, h, depth};
        if (integrityEpoch && !depth) {
            result.lineageResource = lineageAllocation(next, key);
            if (lineageClearEncoded) lineageWrite(result.lineageResource);
            if (old && lineageGrowthEncoded) lineageWrite(result.lineageResource);
            presentLineageFrame.initialize(result.lineageStamp, result.lineageResource,
                old ? MetalPresentLineage::definedGrowthCopy : MetalPresentLineage::nativeClear,
                lineageClearEncoded && (!old || lineageGrowthEncoded), !old || lineageParentDefined);
        }
        return result;
    }
    using PresentBlitEligibility = MetalPresentBlitTestAccess::Eligibility;
    PresentBlitEligibility presentBlitEligibility(id<MTLTexture> source, id<MTLTexture> destination,
                                                  float gain = 1) const noexcept {
        if (displayPrecision != MetalDisplayPrecision::Original10)
            return PresentBlitEligibility::precision;
        if (!source || !destination || source.pixelFormat != MTLPixelFormatRGB10A2Unorm ||
            destination.pixelFormat != MTLPixelFormatRGB10A2Unorm)
            return PresentBlitEligibility::format;
        if (source == destination)
            return PresentBlitEligibility::alias;
        if (!source.width || !source.height || source.width != destination.width ||
            source.height != destination.height || destination.width != width || destination.height != height)
            return PresentBlitEligibility::extent;
        const auto standalone = [&](id<MTLTexture> texture) {
            return texture.device == device && texture.textureType == MTLTextureType2D &&
                   texture.arrayLength == 1 && texture.mipmapLevelCount == 1 && texture.sampleCount == 1 &&
                   texture.depth == 1 && !texture.parentTexture && !texture.buffer && !texture.heap &&
                   !texture.iosurface && !texture.isSparse && !texture.framebufferOnly &&
                   !texture.shareable && !texture.remoteStorageTexture &&
                   texture.storageMode != MTLStorageModeMemoryless;
        };
        if (!standalone(source) || !standalone(destination))
            return PresentBlitEligibility::resource;
        if (activeQuery != SIZE_MAX)
            return PresentBlitEligibility::query;
        if (gain != 1.0f)
            return PresentBlitEligibility::gain;
        return PresentBlitEligibility::eligible;
    }
    enum class PresentBlitResult { fallback, encoded, failed };
    PresentBlitResult encodePresentBlit(id<MTLTexture> source, id<MTLTexture> destination) {
        auto &counts = presentBlitCounters;
        ++counts.attempted;
        const auto eligibility = presentBlitEligibility(source, destination);
        if (eligibility != PresentBlitEligibility::eligible) {
            ++counts.fallbacks;
            switch (eligibility) {
            case PresentBlitEligibility::precision: ++counts.precisionFallbacks; break;
            case PresentBlitEligibility::format: ++counts.formatFallbacks; break;
            case PresentBlitEligibility::extent: ++counts.extentFallbacks; break;
            case PresentBlitEligibility::resource: ++counts.resourceFallbacks; break;
            case PresentBlitEligibility::alias: ++counts.aliasFallbacks; break;
            case PresentBlitEligibility::query: ++counts.queryFallbacks; break;
            case PresentBlitEligibility::gain: ++counts.gainFallbacks; break;
            case PresentBlitEligibility::eligible: break;
            }
            return PresentBlitResult::fallback;
        }
        ++counts.eligible;
        // Preserve the original transfer boundary and pending-clear handling.
        // blitEncoder flushes a pending clear before creating this encoder.
        endEncoder();
        ensureCommand();
        auto blit = blitEncoder("present-copy");
        if (!blit) {
            ++counts.failed;
            // blitEncoder already made allocation failure sticky in the
            // active captured WorldPresent work. Never repair it by raster.
            return PresentBlitResult::failed;
        }
        [blit copyFromTexture:source sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                  sourceSize:MTLSizeMake(width, height, 1) toTexture:destination
            destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
        ++counts.applied;
        counts.lastAppliedFrameId = frames + 1;
        return PresentBlitResult::encoded;
    }
    bool copyWorldPresent(id<MTLTexture> source, bool *encoded = nullptr) {
        if (encoded) *encoded = false;
        // Default OFF pays one predictable policy check and retains the
        // original transfer function/body and all of its binding behavior.
        if (presentBlitCounters.requested) {
            const auto result = encodePresentBlit(source, target);
            if (result != PresentBlitResult::fallback) {
                if (encoded) *encoded = result == PresentBlitResult::encoded;
                return result == PresentBlitResult::encoded;
            }
        }
        return transfer(source, target,
                        {0, 0, uint32_t(std::min(source.width, target.width)),
                         uint32_t(std::min(source.height, target.height))}, {0, 0}, 1, 0, encoded);
    }
    bool transfer(id<MTLTexture> source, id<MTLTexture> destination, const std::array<uint32_t, 4> &region,
                  const std::array<uint32_t, 2> &offset, float gain = 1, unsigned face = 0,
                  bool *encoded = nullptr) {
        if (encoded) *encoded = false;
        if (region[0] >= region[2] || region[1] >= region[3])
            return false;
        endEncoder();
        ensureCommand();
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = destination;
        pass.colorAttachments[0].slice = face;
        pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        size_t passProfile = MetalGpuProfiler::invalidPass;
        auto e = renderEncoder(pass, "helper", &passProfile);
        const bool depth = source.pixelFormat == MTLPixelFormatDepth32Float_Stencil8;
        auto state = pipeline(depth ? "transferDepth" : "transferColor", nativeFunction(@"screenVertex"),
                              nativeFunction(depth ? @"transferDepth" : @"transferColor"), nil,
                              destination.pixelFormat, MTLPixelFormatInvalid);
        [e setRenderPipelineState:state];
        [e setViewport:MTLViewport{0, 0, double(destination.width), double(destination.height), 0, 1}];
        [e setScissorRect:MTLScissorRect{offset[0], offset[1], region[2] - region[0], region[3] - region[1]}];
        const std::array<float, 8> constants{float(region[0]),
                                             float(region[1]),
                                             float(region[2]),
                                             float(region[3]),
                                             float(offset[0]),
                                             float(offset[1]),
                                             gain,
                                             0};
        [e setFragmentBytes:constants.data() length:sizeof(constants) atIndex:0];
        [e setFragmentTexture:source atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        profileDraw(passProfile, "transfer");
        [e endEncoding];
        if (encoded) *encoded = e != nil;
        return true;
    }
    bool logicalBloomGeometryKnown(const Surface &source) const noexcept {
        const auto t = source.texture;
        return t && t.device == device && source.width && source.height && scale >= 1 && scale <= 3 &&
               t.textureType == MTLTextureType2D && t.arrayLength == 1 && t.mipmapLevelCount == 1 &&
               t.sampleCount == 1 && t.depth == 1 && !t.parentTexture && !t.buffer && !t.heap &&
               !t.iosurface && !t.isSparse && !t.framebufferOnly && !t.shareable && !t.remoteStorageTexture &&
               t.storageMode != MTLStorageModeMemoryless &&
               uint64_t(source.width) * scale == t.width && uint64_t(source.height) * scale == t.height;
    }
    bool logicalBloomTextureKnown(const Surface &source) const noexcept {
        const auto t = source.logicalTexture;
        return t && t.device == device && t.textureType == MTLTextureType2D && t.pixelFormat == MTLPixelFormatRGBA32Float &&
               t.width == source.width && t.height == source.height && t.arrayLength == 1 &&
               t.mipmapLevelCount == 1 && t.sampleCount == 1 && !t.parentTexture && !t.buffer &&
               t != source.texture;
    }
    void invalidateLogicalBloomUnknown(Surface &source) noexcept {
        source.logicalValid = false;
        if (logicalBloomDirtyCounters.requested) {
            source.logicalDirtyKnown = false;
            source.logicalDirty = {};
        }
    }
    void invalidateLogicalBloomWrite(Surface &source, uint64_t x, uint64_t y,
                                     uint64_t w, uint64_t h, bool success, bool known = true) noexcept {
        // OFF preserves the original unconditional whole-view invalidation.
        source.logicalValid = false;
        if (!logicalBloomDirtyCounters.requested) return;
        if (!success || !known || !logicalBloomGeometryKnown(source) || !w || !h ||
            x >= source.texture.width || y >= source.texture.height ||
            w > source.texture.width - x || h > source.texture.height - y) {
            invalidateLogicalBloomUnknown(source);
            return;
        }
        if (!source.logicalInitialized || source.logicalSource != source.texture ||
            !logicalBloomTextureKnown(source)) {
            source.logicalInitialized = false;
            source.logicalDirtyKnown = false;
            source.logicalDirty = {};
            return;
        }
        // Unknown earlier writes remain unknown until a full conversion.
        if (!source.logicalDirtyKnown) return;
        const BlurRect written{uint32_t(x / scale), uint32_t(y / scale),
                               uint32_t((x + w + scale - 1) / scale),
                               uint32_t((y + h + scale - 1) / scale)};
        if (blurRectEmpty(source.logicalDirty)) source.logicalDirty = written;
        else {
            source.logicalDirty[0] = std::min(source.logicalDirty[0], written[0]);
            source.logicalDirty[1] = std::min(source.logicalDirty[1], written[1]);
            source.logicalDirty[2] = std::max(source.logicalDirty[2], written[2]);
            source.logicalDirty[3] = std::max(source.logicalDirty[3], written[3]);
        }
    }
    id<MTLTexture> logicalBloomView(Surface &source) {
        const bool dirtyPolicy = logicalBloomDirtyCounters.requested;
        const bool known = dirtyPolicy && logicalBloomGeometryKnown(source);
        bool reusable = false;
        if (dirtyPolicy) {
            ++logicalBloomDirtyCounters.calls;
            reusable = known && source.logicalInitialized && source.logicalDirtyKnown &&
                       source.logicalSource == source.texture && logicalBloomTextureKnown(source);
            if (source.logicalValid && reusable) {
                ++logicalBloomDirtyCounters.reuses;
                return source.logicalTexture;
            }
        } else if (source.logicalValid) return source.logicalTexture;
        if (!device.supports32BitFloatFiltering)
            throw std::runtime_error(
                "This Metal device cannot filter the original 32-bit logical bloom data");
        if (!source.logicalTexture || (dirtyPolicy && !logicalBloomTextureKnown(source))) {
            source.logicalTexture = texture(source.width, source.height, MTLPixelFormatRGBA32Float,
                                            MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
            reusable = false;
        }
        const BlurRect full{0, 0, source.width, source.height};
        const auto dirty = source.logicalDirty;
        const bool bounded = !blurRectEmpty(dirty) && dirty[2] <= source.width && dirty[3] <= source.height;
        const bool partial = dirtyPolicy && reusable && bounded && dirty != full;
        if (dirtyPolicy) source.logicalValid = false;
        endEncoder();
        ensureCommand();
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = source.logicalTexture;
        pass.colorAttachments[0].loadAction = partial ? MTLLoadActionLoad : MTLLoadActionDontCare;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        size_t passProfile = MetalGpuProfiler::invalidPass;
        auto e = renderEncoder(pass, "logical-bloom", &passProfile);
        if (dirtyPolicy && !e) {
            invalidateLogicalBloomUnknown(source);
            throw failure("Create logical bloom conversion encoder", nil);
        }
        [e setRenderPipelineState:pipeline("logical-bloom", nativeFunction(@"screenVertex"),
                                           nativeFunction(@"logicalBloomFragment"), nil,
                                           source.logicalTexture.pixelFormat, MTLPixelFormatInvalid)];
        [e setViewport:MTLViewport{0, 0, double(source.width), double(source.height), 0, 1}];
        const auto converted = partial ? dirty : full;
        [e setScissorRect:MTLScissorRect{converted[0], converted[1], converted[2] - converted[0],
                                       converted[3] - converted[1]}];
        const std::array<uint32_t, 4> control{scale, 0, 0, 0};
        [e setFragmentBytes:control.data() length:sizeof(control) atIndex:0];
        [e setFragmentTexture:source.texture atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        profileDraw(passProfile, "logical-bloom");
        [e endEncoding];
        source.logicalValid = true;
        if (dirtyPolicy) {
            source.logicalInitialized = known;
            source.logicalDirtyKnown = known;
            source.logicalDirty = {};
            source.logicalSource = source.texture;
            auto &s = logicalBloomDirtyCounters;
            if (partial) ++s.partialConversions;
            else ++s.fullConversions;
            if (!reusable || !bounded) ++s.fallbacks;
            s.conversionPixels += uint64_t(converted[2] - converted[0]) * (converted[3] - converted[1]);
            s.fullEquivalentPixels += uint64_t(source.width) * source.height;
        }
        return source.logicalTexture;
    }
    bool reject(const std::string &cause, IntegrityReason reason = IntegrityReason::invalidState) {
        encodeOutcome(IntegrityOutcome::rejected, reason);
        ++rejected;
        if (rejectionReports.size() < 80 && rejectionReports.insert(cause).second)
            std::fprintf(stderr, "[MetalReject] %s\n", cause.c_str());
        return false;
    }
    void reportMissingRequiredTexture(const Native::WorldDraw &draw,
                                      const Native::PreviewFramePart &part, size_t meshIndex,
                                      uint32_t state, uint32_t effectiveFlags,
                                      uint32_t requiredTextures, uint32_t requiredCubes,
                                      const Pipeline *validationPipeline,
                                      id<MTLRenderPipelineState> __unsafe_unretained validationPso,
                                      const Shader *fragment, unsigned slot,
                                      const Native::WorldSampler &effectiveSampler) noexcept {
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
        MetalUniformActivity::Detail::ObservationGuard preserve;
#endif
        // Error-path evidence only. No healthy draw acquires extra state,
        // resource owners, history, or a new lookup for this report.
        if (slot != 1 || draw.fragmentName != "XREngine_ShadowProj" ||
            missingTextureErrorRows >= missingTextureTraceLimit)
            return;
        const auto row = ++missingTextureErrorRows;
        const bool pipelineKnown = validationPipeline && validationPipeline->state == validationPso;
        const auto &texture = draw.textureObjects[slot];
        const auto &sampler = draw.samplers[slot];
        const auto *image = draw.textures[slot].get();
        const auto *capture = draw.textureCaptureTrace ? &draw.textureCaptureTrace->slots[slot] : nullptr;
        if (!capture && draw.droppedShadowTexture)
            capture = &*draw.droppedShadowTexture;
        // One exact-key lookup at rejection, never an alternative-key search
        // or a claim about an unrecorded earlier resolution/cache event.
        const auto found = resolved.find(texture.key());
        const auto *entry = found != resolved.end() ? &found->second : nullptr;
        const auto &owner = part.renderWitness.owner;
        using U64 = unsigned long long;
        char record[4096];
        const int size = std::snprintf(
            record, sizeof(record),
            "[MetalMissingTextureError] schema=1 row=%u stage=required-slot-validation "
            "localFrame=%llu sourceKnown=%u sourceEpoch=%llu sourceFrame=%llu "
            "sourceSealed=%u sourceComplete=%u sourceReasons=%llu part=%u/%u first=%u last=%u "
            "meshIndex=%zu producerOrdinalKnown=0 witnessSchema=%u interval=%llu "
            "ownerAssociationKnown=%u ownerTid=%llu ownerContext=%016llx ownerBase=%016llx "
            "ownerDevice=%08x ownerIssues=%llu program=XREngine_ShadowProj material=%u "
            "state=%08x capturedFlags=%08x effectiveFlags=%08x textureMask=%04x "
            "unsupportedSamplerMask=%04x requiredTextures=%04x requiredCubes=%04x "
            "validationPso=%016llx validationMetadataKnown=%u fragmentObjectPresent=%u "
            "fragmentFunctionPresent=%u fragmentPresent=%u reflectionKnown=%u "
            "cachedTextures=%04x cachedCubes=%04x slot=%u id=%u object=%08x storage=%08x "
            "key=%016llx extent=%ux%u format=%u faces=%u mips=%u firstMip=%u exponent=%d "
            "samplerValid=%u samplerLodValid=%u samplerLevels=%u,%u samplerBiasBits=%08x "
            "effectiveSamplerValid=%u effectiveSamplerLevels=%u,%u effectiveSamplerBiasBits=%08x "
            "cpuAttached=%u cpuIdentity=%016llx cpuExtent=%ux%u cpuFaces=%u cpuFirstMip=%u "
            "cpuMipCount=%zu cpuPixelBytes=%zu cpuValidation=unobserved imageRoute=unobserved "
            "captureContextPresent=%u captureStatus=%s candidateKnown=%u completedBoundObject=%08x "
            "candidateObject=%08x candidateStorage=%08x candidateExtent=%ux%u candidateFormat=%u "
            "candidateFaces=%u candidateMips=%u candidateFirstMip=%u "
            "mapObservation=current-exact-key mapFound=%u mapSelectable=%u mapTextureNil=%u "
            "mapTextureIdentity=%016llx mapExtent=%ux%u mapDepth=%u nativeAllocationKnown=%u "
            "nativeAllocation=%llu nativeVersion=%llu nativeExtent=%ux%u nativeFormat=%u\n",
            row, U64(frames + 1), unsigned(part.integrity.proof.known),
            U64(part.integrity.proof.epoch), U64(part.integrity.proof.frameId),
            unsigned(part.integrity.proof.sealed), unsigned(part.integrity.proof.complete()),
            U64(part.integrity.proof.reasons), part.integrity.partIndex, part.integrity.partCount,
            unsigned(part.first), unsigned(part.last), meshIndex, part.renderWitness.version,
            U64(part.renderWitness.intervalOccurrence), unsigned(part.renderWitness.associationKnown()),
            U64(owner.producerTid), U64(owner.context), U64(owner.base), owner.device,
            U64(part.renderWitness.issues), unsigned(draw.material), state, draw.fragmentFlags,
            effectiveFlags, unsigned(draw.textureMask), unsigned(draw.capturedUnsupportedSamplerMask),
            requiredTextures, requiredCubes,
            U64(reinterpret_cast<uintptr_t>((__bridge void *)validationPso)), unsigned(pipelineKnown),
            unsigned(fragment != nullptr), unsigned(fragment && fragment->function != nil),
            unsigned(pipelineKnown && validationPipeline->fragmentPresent),
            unsigned(pipelineKnown && validationPipeline->reflectionKnown),
            pipelineKnown ? validationPipeline->textures : 0u,
            pipelineKnown ? validationPipeline->cubes : 0u, slot, unsigned(draw.textureIds[slot]),
            texture.object, texture.storage, U64(texture.key()), texture.width, texture.height,
            texture.format, texture.faces, texture.mipLevels, texture.firstMip, texture.exponent,
            unsigned(sampler.valid), unsigned(sampler.lodValid), unsigned(sampler.minLevel),
            unsigned(sampler.maxLevel), std::bit_cast<uint32_t>(sampler.bias),
            unsigned(effectiveSampler.valid), unsigned(effectiveSampler.minLevel),
            unsigned(effectiveSampler.maxLevel), std::bit_cast<uint32_t>(effectiveSampler.bias),
            unsigned(image != nullptr), U64(reinterpret_cast<uintptr_t>(image)),
            image ? image->width : 0u, image ? image->height : 0u, image ? image->faces : 0u,
            image ? image->firstMip : 0u, image ? image->mips.size() + 1 : size_t(0),
            image ? image->pixels.size() : size_t(0), unsigned(capture != nullptr),
            capture ? Native::worldTextureCaptureStatusName(capture->status) : "notRecorded",
            unsigned(capture && capture->descriptorKnown), capture ? capture->completedBoundObject : 0u,
            capture ? capture->object : 0u, capture ? capture->storage : 0u,
            capture ? capture->width : 0u, capture ? capture->height : 0u,
            capture ? capture->format : 0u, capture ? capture->faces : 0u,
            capture ? capture->mipLevels : 0u, capture ? capture->firstMip : 0u,
            unsigned(entry != nullptr), unsigned(texture.object && entry),
            unsigned(entry && entry->texture == nil),
            entry ? U64(reinterpret_cast<uintptr_t>((__bridge void *)entry->texture)) : U64(0),
            entry ? entry->width : 0u, entry ? entry->height : 0u, unsigned(entry && entry->depth),
            unsigned(entry && entry->lineageResource.allocation),
            entry ? U64(entry->lineageResource.allocation) : U64(0),
            entry ? U64(entry->lineageResource.version) : U64(0),
            entry ? entry->lineageResource.width : 0u, entry ? entry->lineageResource.height : 0u,
            entry ? entry->lineageResource.format : 0u);
        if (size > 0 && size_t(size) < sizeof(record))
            std::fwrite(record, 1, size_t(size), stderr);
        // Formatting/write failure cannot change the rejection below.
    }
    static TextureTraceResource textureTraceResource(id<MTLTexture> __unsafe_unretained t) noexcept {
        if (!t) return {};
        return {uint64_t(reinterpret_cast<uintptr_t>((__bridge void *)t)), t.gpuResourceID._impl,
                t.width, t.height, t.depth, uint64_t(t.pixelFormat), uint64_t(t.textureType),
                t.sampleCount, t.arrayLength, t.mipmapLevelCount};
    }
    static TextureTraceImage textureTraceImage(const ColorImage *image) noexcept {
        if (!image) return {};
        return {uint64_t(reinterpret_cast<uintptr_t>(image)), image->width, image->height,
                image->faces, image->mips.size() + 1, image->firstMip, image->pixels.size(),
                image->sourceCodec, image->authoredMips};
    }
    void traceRequiredTexture(const Native::WorldDraw &draw, const Native::PreviewFramePart &part,
                              size_t meshIndex, uint32_t state, uint32_t effectiveFlags,
                              uint32_t requiredTextures, uint32_t requiredCubes,
                              const Pipeline *validationPipeline,
                              id<MTLRenderPipelineState> __unsafe_unretained validationPso,
                              unsigned slot, const Native::WorldSampler &effectiveSampler,
                              id<MTLTexture> __unsafe_unretained selected, bool rejectedSlot) noexcept {
        // Called only behind the opt-in/budget gate, at the existing validation
        // site. Getter/stdio effects must not escape into the original draw.
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
        MetalUniformActivity::Detail::ObservationGuard preserve;
#endif
        auto &rows = rejectedSlot ? missingTextureRejectRows : missingTextureObservedRows;
        if (rows >= missingTextureTraceLimit) return;
        ++rows;
        const auto &t = draw.textureObjects[slot];
        const auto &s = draw.samplers[slot];
        const auto &e = effectiveSampler;
        const auto &r = missingTextureResolution[slot];
        const auto input = textureTraceImage(draw.textures[slot].get());
        const auto actual = textureTraceResource(selected);
        const Native::WorldTextureCaptureTrace::Slot empty{};
        const auto &producer = draw.textureCaptureTrace ? draw.textureCaptureTrace->slots[slot] : empty;
        std::fprintf(stderr,
            "[MetalMissingTexture] schema=1 kind=%s row=%u scope=required-slot-validation "
            "producerScope=ShadowProj cpuImageValidation=unobserved localFrame=%llu "
            "sourceKnown=%u sourceFrame=%llu sourceEpoch=%llu partIndex=%u partCount=%u "
            "first=%u last=%u meshIndex=%zu program=%s material=%u state=%08x "
            "capturedFlags=%08x effectiveFlags=%08x textureMask=%04x unsupportedSamplerMask=%04x "
            "requiredTextures=%04x requiredCubes=%04x validationPso=%016llx reflectionKnown=%u "
            "slot=%u id=%u object=%08x storage=%08x key=%016llx descriptor=%ux%u "
            "format=%u faces=%u mipLevels=%u firstMip=%u exponent=%d "
            "sampler=%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%08x "
            "effectiveSampler=%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%08x "
            "cpuImage=%016llx,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%u "
            "producerSidecar=%u producerStatus=%s producerDescriptorKnown=%u boundObject=%08x "
            "candidateObject=%08x candidateStorage=%08x candidateKey=%016llx "
            "candidateDescriptor=%ux%u candidateFormat=%u candidateFaces=%u "
            "candidateMipLevels=%u candidateFirstMip=%u candidateExponent=%d "
            "mapFound=%u mapSelected=%u mapLogical=%ux%u mapDepth=%u "
            "mapTexture=%016llx,%016llx,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu "
            "imageAttempted=%u effectiveImage=%016llx,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%u "
            "imageTexture=%016llx,%016llx,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu "
            "selectedTexture=%016llx,%016llx,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
            rejectedSlot ? "rejected" : "observed", rows, frames + 1,
            unsigned(part.integrity.proof.known), part.integrity.proof.frameId, part.integrity.proof.epoch,
            part.integrity.partIndex, part.integrity.partCount, unsigned(part.first), unsigned(part.last),
            meshIndex, draw.fragmentName.c_str(), unsigned(draw.material), state,
            draw.fragmentFlags, effectiveFlags, unsigned(draw.textureMask),
            unsigned(draw.capturedUnsupportedSamplerMask), requiredTextures, requiredCubes,
            uint64_t(reinterpret_cast<uintptr_t>((__bridge void *)validationPso)),
            unsigned(validationPipeline && validationPipeline->state == validationPso &&
                     validationPipeline->reflectionKnown),
            slot, unsigned(draw.textureIds[slot]), t.object, t.storage, t.key(), t.width, t.height,
            t.format, t.faces, t.mipLevels, t.firstMip, t.exponent,
            unsigned(s.valid), unsigned(s.minLinear), unsigned(s.magLinear), unsigned(s.mipLinear),
            unsigned(s.baseOnly), unsigned(s.lodValid), unsigned(s.address[0]), unsigned(s.address[1]),
            unsigned(s.address[2]), unsigned(s.anisotropy), unsigned(s.minLevel), unsigned(s.maxLevel),
            unsigned(s.border), std::bit_cast<uint32_t>(s.bias),
            unsigned(e.valid), unsigned(e.minLinear), unsigned(e.magLinear), unsigned(e.mipLinear),
            unsigned(e.baseOnly), unsigned(e.lodValid), unsigned(e.address[0]), unsigned(e.address[1]),
            unsigned(e.address[2]), unsigned(e.anisotropy), unsigned(e.minLevel), unsigned(e.maxLevel),
            unsigned(e.border), std::bit_cast<uint32_t>(e.bias),
            input.identity, input.width, input.height, input.faces, input.levels, input.firstMip,
            input.pixels, input.codec, unsigned(input.authoredMips),
            unsigned(bool(draw.textureCaptureTrace)), Native::worldTextureCaptureStatusName(producer.status),
            unsigned(producer.descriptorKnown), producer.completedBoundObject, producer.object,
            producer.storage, producer.key(), producer.width, producer.height, producer.format,
            producer.faces, producer.mipLevels, producer.firstMip, producer.exponent,
            unsigned(r.mapFound), unsigned(r.mapSelected), r.mapWidth, r.mapHeight, unsigned(r.mapDepth),
            r.mapTexture.identity, r.mapTexture.resource, r.mapTexture.width, r.mapTexture.height,
            r.mapTexture.depth, r.mapTexture.format, r.mapTexture.type, r.mapTexture.samples,
            r.mapTexture.slices, r.mapTexture.mips,
            unsigned(r.imageAttempted), r.effectiveImage.identity, r.effectiveImage.width,
            r.effectiveImage.height, r.effectiveImage.faces, r.effectiveImage.levels,
            r.effectiveImage.firstMip, r.effectiveImage.pixels, r.effectiveImage.codec,
            unsigned(r.effectiveImage.authoredMips),
            r.imageTexture.identity, r.imageTexture.resource, r.imageTexture.width, r.imageTexture.height,
            r.imageTexture.depth, r.imageTexture.format, r.imageTexture.type, r.imageTexture.samples,
            r.imageTexture.slices, r.imageTexture.mips,
            actual.identity, actual.resource, actual.width, actual.height, actual.depth, actual.format,
            actual.type, actual.samples, actual.slices, actual.mips);
    }
    void traceAttachments(const Native::WorldDraw &draw, uint32_t flags, bool fragment) {
        if (!captureFrame || attachmentTraceRows >= attachmentTraceLimit)
            return;
        AttachmentTrace next;
        next.encoder = queryCounters.renderEncoders - attachmentTraceEncoderBase;
        next.colorKey = draw.surfaceKey(0);
        next.depthKey = draw.surfaceKey(4);
        next.colorResource = encodedColor ? encodedColor.gpuResourceID._impl : 0;
        next.depthResource = encodedDepth ? encodedDepth.gpuResourceID._impl : 0;
        next.state = flags;
        next.material = uint32_t(draw.material);
        next.fragment = fragment;
        next.colorWidth = uint32_t(encodedColor.width);
        next.colorHeight = uint32_t(encodedColor.height);
        next.depthWidth = uint32_t(encodedDepth.width);
        next.depthHeight = uint32_t(encodedDepth.height);
        std::snprintf(next.program.data(), next.program.size(), "%s", draw.fragmentName.c_str());
        if (attachmentTraceValid && next == lastAttachmentTrace)
            return;
        lastAttachmentTrace = next;
        attachmentTraceValid = true;
        ++attachmentTraceRows;
        constexpr const char *materials[]{"depth", "motion", "ndsp", "fixed", "post"};
        const auto material = next.material < std::size(materials) ? materials[next.material] : "unknown";
        std::fprintf(stderr,
                     "[MetalInspectAttachments] frame=%llu draw=%llu encoder=%llu program=%s "
                     "material=%s state=%08x noFS=%u colorKey=%016llx depthKey=%016llx "
                     "colorResource=%016llx depthResource=%016llx colorExtent=%ux%u depthExtent=%ux%u\n",
                     frames, draws, next.encoder, draw.fragmentName.empty() ? "<none>" : next.program.data(),
                     material, flags, unsigned(!fragment), next.colorKey, next.depthKey,
                     next.colorResource, next.depthResource, next.colorWidth, next.colorHeight,
                     next.depthWidth, next.depthHeight);
    }
    bool drawWorld(const Native::WorldDraw &draw, const Native::PreviewFramePart &part, size_t meshIndex) {
        MetalWorldCpu::Scope cpu;
        if (cpu.selected()) {
            MetalWorldCpu::Context context;
            context.localFrameId = frames + 1;
            context.sourceFrameId = part.integrity.proof.frameId;
            context.sourceEpoch = part.integrity.proof.epoch;
            context.partIndex = part.integrity.partIndex;
            context.partCount = part.integrity.partCount;
            context.flags = (part.integrity.proof.known ? MetalWorldCpu::sourceKnown : 0u) |
                            (part.first ? MetalWorldCpu::partFirst : 0u) |
                            (part.last ? MetalWorldCpu::partLast : 0u);
            if (meshIndex > UINT32_MAX)
                context.flags |= MetalWorldCpu::meshIndexOverflow;
            else
                context.meshIndex = uint32_t(meshIndex);
            cpu.context(context);
        }
        if (!draw.geometry || !draw.viewport[2] || !draw.viewport[3])
            return cpu.returning(reject("invalid world geometry or viewport"));
        const auto &g = draw.geometry;
        if (g.firstIndex > g.indices->indices.size() ||
            g.indexCount > g.indices->indices.size() - g.firstIndex)
            return cpu.returning(reject("world index subset outside snapshot"));
        if (!g.indexCount) {
            const bool hasColor = draw.targets[0] && draw.material != Native::WorldMaterial::depth;
            if (!hasColor && !draw.targets[4])
                return cpu.returning(reject("world draw has no color/depth attachment"));
            // A zero primitive request fetches no vertices/resources and must
            // not issue Metal's invalid zero-count indexed draw (nor allocate
            // a zero-length index buffer). Its preceding clear is real work.
            flushAdjacentClear(ClearFallback::drawEnd);
            encodeOutcome(IntegrityOutcome::safeEmpty);
            return cpu.returning(true);
        }
        const auto *a = draw.attributes.data();
        const auto flags = word(a + 92);
        const auto fflags = Native::graphicsFragmentFlags(draw.fragmentName, draw.fragmentFlags,
                                                          frameSettings.bloom, frameSettings.motionBlur);
        const bool shadowProjector = draw.fragmentName == "XREngine_ShadowProj" && fflags == 8;
        if (shadowProjector)
            for (unsigned axis = 0; axis < 2; ++axis)
                if (!std::isfinite(draw.fragmentConstants[9][axis]) || draw.fragmentConstants[9][axis] <= 0)
                    return cpu.returning(reject("projector shadow pitch must be finite and positive"));
        const unsigned clipMode = draw.clipPlanes.enabledMask() ? (draw.clipPlanes.cullOnly() ? 2u : 1u) : 0u;
        auto *fs = fragmentShader(draw, fflags);
        const auto varyingMask = fs ? fs->varyingMask : uint16_t(0);
        const unsigned prefixCandidate = selectVertexPrefix(draw);
        auto *vs = &vertexShader(draw.options, clipMode, varyingMask, prefixCandidate);
        if (prefixCandidate != 4096 && vs->vertexBankBytes != prefixCandidate)
            countVertexPrefixProgramFallback(prefixCandidate);
        const bool hasColor = draw.targets[0] && draw.material != Native::WorldMaterial::depth;
        if (!hasColor && !draw.targets[4])
            return cpu.returning(reject("world draw has no color/depth attachment"));
        auto w = draw.viewport[0] + draw.viewport[2], h = draw.viewport[1] + draw.viewport[3];
        for (unsigned slot : {0u, 4u})
            if ((slot == 0 ? hasColor : bool(draw.targets[4])))
                if (auto it = surfaces.find(draw.surfaceKey(slot)); it != surfaces.end()) {
                    w = std::max(w, it->second.width);
                    h = std::max(h, it->second.height);
                }
        id<MTLTexture> color = hasColor ? surface(draw.surfaceKey(0), w, h, false).texture : nil;
        id<MTLTexture> depth = draw.targets[4] ? surface(draw.surfaceKey(4), w, h, true).texture : nil;
        const bool unusedDepth = color && depth && !(flags & 0x4006u);
        uint32_t requiredTextures = 0, requiredCubes = 0;
        const Pipeline *sampledWorldPipeline = nullptr;
        auto worldPipeline = [&](MTLPixelFormat colorFormat, MTLPixelFormat depthFormat,
                                 uint32_t *textures = nullptr, uint32_t *cubes = nullptr,
                                 bool retained = false) {
            try {
                return pipeline(draw.fragmentName, vs->function, fs ? fs->function : nil, vs->descriptor,
                                colorFormat, depthFormat, flags, a, false, textures, cubes, retained,
                                (profileFrame || cpu.selected() || inactiveHelperBindCounters.requested || traceMissingTexture || integrityEpoch) ? &sampledWorldPipeline : nullptr);
            } catch (const std::exception &) {
                if (vs->vertexBankBytes == 4096) throw;
                countVertexPrefixProgramFallback(vs->vertexBankBytes);
                vs->prefixPipelineFailed = true;
                vs = &vertexShader(draw.options, clipMode, varyingMask);
                return pipeline(draw.fragmentName, vs->function, fs ? fs->function : nil, vs->descriptor,
                                colorFormat, depthFormat, flags, a, false, textures, cubes, retained,
                                (profileFrame || cpu.selected() || inactiveHelperBindCounters.requested || traceMissingTexture || integrityEpoch) ? &sampledWorldPipeline : nullptr);
            }
        };
        auto p = worldPipeline(color ? color.pixelFormat : MTLPixelFormatInvalid,
                               depth ? depth.pixelFormat : MTLPixelFormatInvalid,
                               &requiredTextures, &requiredCubes);
        // Both masks are logical Xenos slots0..15: translateHlsl preserves
        // explicit HLSL tN as MSL texture(N) via enable_decoration_binding and
        // performs no resource-binding remap. A future remap must convert the
        // executable reflection back to logical slots before this check.
        if (draw.capturedUnsupportedSamplerMask & requiredTextures)
            encodeOutcome(IntegrityOutcome::unknown, IntegrityReason::nonEquivalentFallback);
        struct ColorLookup {
            float inverseScale;
            uint32_t mask;
            uint32_t size[2];
        };
        ColorLookup colorLookup{1.0f / scale, 0, {0, 0}};
        struct BloomControl {
            float renderScale;
            uint32_t snap;
            uint32_t padding[2];
        };
        BloomControl bloomControl{float(scale), 0, {0, 0}};
        std::array<uint32_t, 4> shadowControl{1, 0, 0, 0};
        const std::string_view fragmentName = draw.fragmentName;
        const bool bloomFilter =
            fragmentName == "XRUtil_ShrinkTexture8" || fragmentName == "XREngine_GaussClamped";
        const bool spatialColorCubeCopy =
            fragmentName == "XREngine_CCFuser" && (fflags == 0 || fflags == 1 || fflags == 2);
        const unsigned colorLookupSlots = scale == 1                                          ? 0u
                                          : fragmentName == "XREngine_CCFuser" && fflags == 2 ? 1u << 1
                                          : fragmentName == "XREngine_Final5" && (fflags & 4) ? 1u << 2
                                                                                              : 0u;
        std::optional<FlatPostQuad> postQuad;
        bool postQuadChecked = false;
        const auto checkedPostQuad = [&]() -> const FlatPostQuad * {
            if (!postQuadChecked) {
                postQuad = flatPostQuad(draw, scale);
                postQuadChecked = true;
            }
            return postQuad ? &*postQuad : nullptr;
        };
        auto effectiveSamplers = draw.samplers;
        std::array<id<MTLTexture>, 16> textures{};
        std::array<Native::EngineVector, 16> scales{};
        for (auto &s : scales)
            s.fill(1);
        const bool observeTextureResolution = traceMissingTexture &&
            (missingTextureRejectRows < missingTextureTraceLimit ||
             (shadowProjector && missingTextureObservedRows < missingTextureTraceLimit));
        for (unsigned slot = 0; slot < 16; ++slot) {
            if (!(requiredTextures & (1u << slot)))
                continue;
            const auto &t = draw.textureObjects[slot];
            auto foundResolved = resolved.find(t.key());
            if (observeTextureResolution) {
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
                MetalUniformActivity::Detail::ObservationGuard preserve;
#endif
                auto &trace = missingTextureResolution[slot];
                trace = {};
                trace.mapFound = foundResolved != resolved.end();
                trace.mapSelected = t.object && trace.mapFound;
                if (trace.mapFound) {
                    trace.mapWidth = foundResolved->second.width;
                    trace.mapHeight = foundResolved->second.height;
                    trace.mapDepth = foundResolved->second.depth;
                    trace.mapTexture = textureTraceResource(foundResolved->second.texture);
                }
            }
            if (t.object && foundResolved != resolved.end())
                textures[slot] = foundResolved->second.texture;
            else if (draw.textures[slot]) {
                auto effective = draw.textures[slot];
                if (slot == 0 && draw.subtitle && draw.material == Native::WorldMaterial::fixed &&
                    effective->faces == 1) {
                    const auto factor =
                        Native::subtitleFontRasterScale(height, frameSettings.subtitleScalePercent);
                    if (auto replacement =
                            Native::subtitleFontReplacementFor(draw.textureIds[slot], effective, factor))
                        effective = replacement;
                }
                if (effective->promptOrigin)
                    if (auto replacement = Native::promptReplacementFor(draw.textureIds[slot], effective,
                                                                        promptSource, draw.promptContext))
                        effective = replacement;
                textures[slot] = image(effective);
                if (observeTextureResolution) {
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
                    MetalUniformActivity::Detail::ObservationGuard preserve;
#endif
                    auto &trace = missingTextureResolution[slot];
                    trace.imageAttempted = true;
                    trace.effectiveImage = textureTraceImage(effective.get());
                    trace.imageTexture = textureTraceResource(textures[slot]);
                }
            }
            auto &captured = effectiveSamplers[slot];
            if (shadowProjector && slot == 0 && scale > 1 && t.object && foundResolved != resolved.end() &&
                textures[slot] == foundResolved->second.texture &&
                textures[slot].width == uint64_t(t.width) * scale &&
                textures[slot].height == uint64_t(t.height) * scale &&
                textures[slot].textureType == MTLTextureType2D && textures[slot].arrayLength == 1 &&
                textures[slot].mipmapLevelCount == 1)
                shadowControl[0] = scale;
            const bool resolvedColor = t.object && foundResolved != resolved.end() && t.faces == 1 &&
                                       t.mipLevels == 1 && t.firstMip == 0 && captured.valid &&
                                       captured.minLinear && captured.magLinear && captured.anisotropy == 1 &&
                                       captured.bias == 0 && captured.minLevel == 0 &&
                                       (captured.maxLevel == 0 || captured.baseOnly);
            const bool clampedColor = resolvedColor && captured.address[0] == 2 && captured.address[1] == 2 &&
                                      (t.format == 6 || t.format == 26 || t.format == 54);
            const bool bloomInput = (bloomFilter && slot == 0) ||
                                    (fragmentName == "XREngine_Final5" && (fflags & 8) && slot == 1);
            if (scale > 1 && bloomInput && clampedColor) {
                textures[slot] = logicalBloomView(foundResolved->second);
                if (bloomFilter)
                    bloomControl.snap = 1;
            }
            if (scale > 1 && slot == 0 && fragmentName == "MRenderXenon_Attrib_TexEnvMode01" && fflags == 0 &&
                draw.material == Native::WorldMaterial::fixed && clampedColor &&
                !blurRectEmpty(foundResolved->second.logicalBlurRegion)) {
                if (const auto *quad = checkedPostQuad();
                    quad && blurCopyFootprint(*quad, foundResolved->second.logicalBlurRegion, t.width,
                                              t.height, scale)) {
                    colorLookup.mask |= 1;
                    colorLookup.size[0] = t.width;
                    colorLookup.size[1] = t.height;
                }
            }
            if (scale > 1 && spatialColorCubeCopy && slot == (fflags == 2 ? 0u : 1u) && draw.textures[slot] &&
                draw.textures[slot]->width == 324 && draw.textures[slot]->height == 18) {
                captured.minLinear = captured.magLinear = captured.mipLinear = false;
                captured.anisotropy = 1;
                captured.baseOnly = true;
            }
            if ((colorLookupSlots & (1u << slot)) && resolvedColor && t.width == 324 && t.height == 18 &&
                foundResolved->second.texture.width == 324 * scale &&
                foundResolved->second.texture.height == 18 * scale &&
                foundResolved->second.texture.mipmapLevelCount == 1 &&
                foundResolved->second.texture.textureType == MTLTextureType2D)
                colorLookup.mask |= 1u << slot;
            scales[slot].fill(std::exp2(float(t.exponent)));
        }
        if (fs)
            for (unsigned slot = 0; slot < 16; ++slot)
                if (requiredTextures & (1u << slot)) {
                    if (!textures[slot]) {
                        const auto &t = draw.textureObjects[slot];
                        const bool unbound =
                            !draw.textureIds[slot] && !t.object && !t.storage && !draw.textures[slot];
                        if (draw.fragmentName != "XREngine_RadialBlurInvert" || slot < 1 || slot > 3 ||
                            !unbound) {
                            reportMissingRequiredTexture(draw, part, meshIndex, flags, fflags,
                                                         requiredTextures, requiredCubes, sampledWorldPipeline,
                                                         p, fs, slot, effectiveSamplers[slot]);
                            if (traceMissingTexture && missingTextureRejectRows < missingTextureTraceLimit)
                                traceRequiredTexture(draw, part, meshIndex, flags, fflags,
                                                     requiredTextures, requiredCubes, sampledWorldPipeline,
                                                     p, slot, effectiveSamplers[slot], textures[slot], true);
                            return cpu.returning(reject("missing required texture " + draw.fragmentName + ":" +
                                          std::to_string(slot), IntegrityReason::missingInput));
                        }
                        encodeOutcome(IntegrityOutcome::fallback);
                    } else if (bool(requiredCubes & (1u << slot)) !=
                               (textures[slot].textureType == MTLTextureTypeCube))
                        return cpu.returning(reject("texture dimensionality mismatch " + draw.fragmentName + ":" +
                                      std::to_string(slot)));
                    else if (traceMissingTexture && shadowProjector && slot == 1 &&
                             missingTextureObservedRows < missingTextureTraceLimit)
                        traceRequiredTexture(draw, part, meshIndex, flags, fflags,
                                             requiredTextures, requiredCubes, sampledWorldPipeline,
                                             p, slot, effectiveSamplers[slot], textures[slot], false);
                }
        if (pendingClear)
            for (unsigned slot = 0; slot < 16; ++slot)
                if ((requiredTextures & (1u << slot)) && textures[slot] &&
                    (textures[slot] == pendingClear->color || textures[slot] == pendingClear->depth)) {
                    flushAdjacentClear();
                    break;
                }
        // Texture upload can close an encoder; bind only after all uploads.
        cpu.beforeGeometry();
        auto &vb = geometry(g.vertices, true);
        auto &ib = geometry(g.indices, false);
        for (unsigned lane = 0; lane < draw.options.weights; ++lane)
            for (float index : vb.indexBounds[lane]) {
                const float address = std::floor(index * draw.constants.vectors[8][3]);
                if (!std::isfinite(address) || address < 0 || address > 153 ||
                    uint64_t(draw.constants.references[0][0]) + unsigned(address) + 2 >= 256)
                    return cpu.returning(reject("world skinning palette address outside constants"));
            }
        if (ib.maximumIndex >= vb.count)
            for (size_t i = g.firstIndex; i < g.firstIndex + g.indexCount; ++i)
                if (g.indices->indices[i] >= vb.count)
                    return cpu.returning(reject("world index outside immutable vertex snapshot"));
        // Uploads and logical post helpers may close the previous encoder.
        // Keep logical allocation/growth above unchanged, then choose the
        // actual attachment immediately before beginning this draw's pass.
        // A matching open pass retains its depth to avoid introducing a split.
        if (omitUnusedDepth && unusedDepth && !canReuseEncoder(color, depth)) {
            depth = nil;
            p = worldPipeline(color.pixelFormat, MTLPixelFormatInvalid);
        }
        id<MTLTexture> actualColor = color;
        bool retainedColor = false;
        if (retainDepthColor && draw.material == Native::WorldMaterial::depth && !fs && depth &&
            activeQuery == SIZE_MAX && !(flags & 1) && draw.targets[0]) {
            const auto captured = surfaces.find(draw.surfaceKey(0));
            if (captured != surfaces.end()) {
                const auto candidate = captured->second.texture;
                if (!captured->second.depth && candidate && candidate.textureType == MTLTextureType2D &&
                    candidate.arrayLength == 1 && candidate.mipmapLevelCount == 1 &&
                    candidate.sampleCount == 1 && depth.sampleCount == 1 &&
                    candidate.width == depth.width && candidate.height == depth.height) {
                    actualColor = candidate;
                    retainedColor = true;
                    p = worldPipeline(candidate.pixelFormat, depth.pixelFormat, nullptr, nullptr, true);
                }
            }
        }
        const bool reuseEncoder = retainedColor && canReuseEncoder(actualColor, depth);
        if (pendingClear && (flags & 0x20)) {
            const auto lt = word(a + 112), rb = word(a + 116);
            const auto left = std::min((lt & 65535) * scale, w * scale);
            const auto top = std::min((lt >> 16) * scale, h * scale);
            const auto right = std::min((rb & 65535) * scale, w * scale);
            const auto bottom = std::min((rb >> 16) * scale, h * scale);
            if (right <= left || bottom <= top)
                flushAdjacentClear(ClearFallback::drawEnd);
        }
        const auto preparedHelpers = inactiveHelperBindCounters.requested
            ? MetalUniformActivity::prepare((__bridge void *)p,
                  sampledWorldPipeline ? (__bridge void *)sampledWorldPipeline->state : nullptr,
                  sampledWorldPipeline ? sampledWorldPipeline->uniformActivity : MetalUniformActivity::Activity{})
            : MetalUniformActivity::Prepared{};
        if (cpu.selected()) {
            const auto activity = sampledWorldPipeline && sampledWorldPipeline->state == p
                                      ? sampledWorldPipeline->uniformActivity : MetalUniformActivity::Activity{};
            cpu.uniformActivity(activity.known, activity.active);
        }
        cpu.beforeEncoder();
        auto e = begin(actualColor, depth, "world", MTLLoadActionLoad, nullptr, pendingClear);
        if (retainedColor && !reuseEncoder)
            ++attachmentCounters.retainedColorEncoders;
        if (captureFrame)
            traceAttachments(draw, flags, fs != nullptr);
        if (unusedDepth) {
            ++attachmentCounters.eligibleDraws;
            if (encodedDepth)
                ++attachmentCounters.retainedDepthDraws;
            else
                ++attachmentCounters.omittedDepthDraws;
        } else if (draw.targets[4] && (flags & 0x4006u))
            ++attachmentCounters.requiredDepthDraws;
        auto ds = depthState(flags, a);
        if (boundPipeline != p) {
            [e setRenderPipelineState:p];
            boundPipeline = p;
            ++stateBindings;
        }
        if (boundDepth != ds) {
            [e setDepthStencilState:ds];
            boundDepth = ds;
            ++stateBindings;
        }
        if (!worldStateValid || boundStencil != a[124]) {
            [e setStencilReferenceValue:a[124]];
            boundStencil = a[124];
            ++stateBindings;
        }
        const auto cull = (flags & 0x800) ? MTLCullModeBack : MTLCullModeNone;
        const auto winding =
            (!(flags & 0x800) || (flags & 0x1000)) ? MTLWindingCounterClockwise : MTLWindingClockwise;
        if (!worldStateValid || boundCull != cull) {
            [e setCullMode:cull];
            boundCull = cull;
            ++stateBindings;
        }
        if (!worldStateValid || boundWinding != winding) {
            [e setFrontFacingWinding:winding];
            boundWinding = winding;
            ++stateBindings;
        }
        const std::array<float, 2> bias{
            (flags & 0x40000) ? std::bit_cast<float>(word(a + 104)) * -0x1p-19f : 0.0f,
            (flags & 0x40000) ? -std::bit_cast<float>(word(a + 100)) * scale : 0.0f};
        if (!worldStateValid || std::memcmp(boundBias.data(), bias.data(), sizeof(bias))) {
            [e setDepthBias:bias[0] slopeScale:bias[1] clamp:0];
            boundBias = bias;
            ++stateBindings;
        }
        const MTLViewport viewportState{double(draw.viewport[0] * scale),
                                        double(draw.viewport[1] * scale),
                                        double(draw.viewport[2] * scale),
                                        double(draw.viewport[3] * scale),
                                        0,
                                        1};
        if (!worldStateValid || std::memcmp(&boundViewport, &viewportState, sizeof(viewportState))) {
            [e setViewport:viewportState];
            boundViewport = viewportState;
            ++stateBindings;
        }
        MTLScissorRect scissor{0, 0, w * scale, h * scale};
        if (flags & 0x20) {
            const auto lt = word(a + 112), rb = word(a + 116);
            auto left = std::min((lt & 65535) * scale, w * scale),
                 top = std::min((lt >> 16) * scale, h * scale),
                 right = std::min((rb & 65535) * scale, w * scale),
                 bottom = std::min((rb >> 16) * scale, h * scale);
            if (right <= left || bottom <= top) {
                encodeOutcome(IntegrityOutcome::safeEmpty);
                return cpu.returning(true);
            }
            scissor = {left, top, right - left, bottom - top};
        }
        if (!worldStateValid || std::memcmp(&boundScissor, &scissor, sizeof(scissor))) {
            [e setScissorRect:scissor];
            boundScissor = scissor;
            ++stateBindings;
        }
        if (boundVertex != vb.buffer) {
            [e setVertexBuffer:vb.buffer offset:0 atIndex:16];
            boundVertex = vb.buffer;
            ++stateBindings;
        }
        worldStateValid = true;
        bindWorldVertexBank(e, *vs, draw.constants);
        bindVertexConstants(e, 1, draw.constants.references.data(), sizeof(draw.constants.references));
        const std::array<Native::EngineVector, 2> viewport{draw.depthRange, Native::EngineVector{1, 0, 0, 0}};
        bindVertexConstants(e, 2, viewport.data(), sizeof(viewport));
        struct Clip {
            std::array<Native::EngineVector, 6> planes;
            std::array<uint32_t, 4> control;
        };
        const Clip clip{draw.clipPlanes.planes, {draw.clipPlanes.enabledMask(), 0, 0, 0}};
        static_assert(sizeof(clip) == MetalWorldCpu::helperBytes[MetalWorldCpu::vertexClip]);
        bindWorldHelper<MetalWorldCpu::vertexClip>(e, preparedHelpers, clip, &clip, cpu);
        if (fs) {
            bindFragmentBank(e, *fs, draw.fragmentConstants);
            static_assert(sizeof(scales) == MetalWorldCpu::helperBytes[MetalWorldCpu::fragmentScales]);
            bindWorldHelper<MetalWorldCpu::fragmentScales>(e, preparedHelpers, scales, scales.data(), cpu);
            struct Alpha {
                uint32_t function;
                float reference;
                uint32_t padding[2];
            };
            const Alpha alpha{
                (flags & 1) ? 8u : unsigned(a[97]), float((unsigned(a[98]) << 8) | a[99]) / 255.0f, {0, 0}};
            static_assert(sizeof(alpha) == MetalWorldCpu::helperBytes[MetalWorldCpu::fragmentAlpha]);
            bindWorldHelper<MetalWorldCpu::fragmentAlpha>(e, preparedHelpers, alpha, &alpha, cpu);
            static_assert(sizeof(colorLookup) == MetalWorldCpu::helperBytes[MetalWorldCpu::fragmentColorLookup]);
            bindWorldHelper<MetalWorldCpu::fragmentColorLookup>(e, preparedHelpers, colorLookup, &colorLookup, cpu);
            static_assert(sizeof(bloomControl) == MetalWorldCpu::helperBytes[MetalWorldCpu::fragmentBloom]);
            bindWorldHelper<MetalWorldCpu::fragmentBloom>(e, preparedHelpers, bloomControl, &bloomControl, cpu);
            std::array<float, 16> lodBias{};
            for (unsigned slot = 0; slot < 16; ++slot)
                lodBias[slot] = draw.samplers[slot].bias;
            static_assert(sizeof(lodBias) == MetalWorldCpu::helperBytes[MetalWorldCpu::fragmentLodBias]);
            bindWorldHelper<MetalWorldCpu::fragmentLodBias>(e, preparedHelpers, lodBias, lodBias.data(), cpu);
            static_assert(sizeof(shadowControl) == MetalWorldCpu::helperBytes[MetalWorldCpu::fragmentShadow]);
            bindWorldHelper<MetalWorldCpu::fragmentShadow>(e, preparedHelpers, shadowControl, shadowControl.data(), cpu);
            for (unsigned slot = 0; slot < 16; ++slot) {
                if (!(requiredTextures & (1u << slot)))
                    continue;
                auto selected = textures[slot] ?: ((requiredCubes & (1u << slot)) ? blackCube : black);
                if (boundTextures[slot] != selected) {
                    [e setFragmentTexture:selected atIndex:slot];
                    boundTextures[slot] = selected;
                    ++textureBinds;
                }
                auto sampled = effectiveSamplers[slot];
                const bool surfaceFiltering = draw.fragmentName.starts_with("XRShader_FP20_") ||
                                              draw.fragmentName.starts_with("XRShader_Decal") ||
                                              draw.fragmentName.starts_with("VBOp_FP20_") ||
                                              draw.fragmentName == "XRUtil_RenderSurface" ||
                                              draw.fragmentName == "TexEnvProj1";
                if (surfaceFiltering && sampled.valid && sampled.minLinear && sampled.magLinear &&
                    !sampled.baseOnly && draw.textures[slot] && !(requiredCubes & (1u << slot)) &&
                    frameSettings.anisotropyLevels > 1)
                    sampled.anisotropy = uint8_t(frameSettings.anisotropyLevels);
                if (draw.textures[slot])
                    sampled.minLevel = std::max(sampled.minLevel, uint8_t(draw.textures[slot]->firstMip));
                auto selectedSampler = sampler(sampled,
                                               draw.material == Native::WorldMaterial::post ||
                                                   draw.material == Native::WorldMaterial::fixed,
                                               shadowProjector && slot == 0);
                if (boundSamplers[slot] != selectedSampler) {
                    [e setFragmentSamplerState:selectedSampler atIndex:slot];
                    boundSamplers[slot] = selectedSampler;
                }
            }
        }
        const bool inspectNamed = captureFrame && (draw.fragmentName.starts_with("XREngine_") ||
                                                   draw.fragmentName == "XRUtil_ShrinkTexture8" ||
                                                   draw.fragmentName == "GUIFadeToWhite");
        const unsigned inspectionLimit = draw.fragmentName == "XREngine_Histogram" ? 8u
                                         : draw.fragmentName == "XREngine_Final5"  ? 4u
                                                                                   : 1u;
        const bool inspectPass = inspectNamed && inspectedPrograms[draw.fragmentName]++ < inspectionLimit;
        if (inspectPass) {
            std::fprintf(stderr,
                         "[MetalInspectDraw] frame=%llu draw=%llu program=%s permutation=%u state=%08x "
                         "alpha=%u ref=%u viewport=%u,%u,%u,%u textures=%04x activeQuery=%zu\n",
                         frames, draws, draw.fragmentName.c_str(), fflags, flags, unsigned(a[97]),
                         unsigned((unsigned(a[98]) << 8) | a[99]), draw.viewport[0], draw.viewport[1],
                         draw.viewport[2], draw.viewport[3], requiredTextures, activeQuery);
            for (unsigned index = 0; index < 8; ++index) {
                const auto &env = draw.fragmentConstants[index];
                std::fprintf(stderr, "[MetalInspectEnv] draw=%llu index=%u value=%g,%g,%g,%g\n", draws, index,
                             env[0], env[1], env[2], env[3]);
            }
        }
        if (clipMode == 2) {
            if (!ib.cullIndices) {
                const uint64_t decodeStart = profileGeometry ? geometryClockNs() : 0;
                std::vector<uint32_t> expanded(g.indices->indices.begin(), g.indices->indices.end());
                const uint64_t uploadStart = profileGeometry ? geometryClockNs() : 0;
                if (profileGeometry)
                    indexProfile.decodeNs += uploadStart - decodeStart;
                ib.cullIndices = [device newBufferWithBytes:expanded.data()
                                                     length:expanded.size() * sizeof(uint32_t)
                                                    options:MTLResourceStorageModeShared];
                if (profileGeometry)
                    indexProfile.uploadNs += geometryClockNs() - uploadStart;
                if (!ib.cullIndices)
                    throw failure("Upload cull-distance indices", nil);
                if (profileGeometry) {
                    ++indexProfile.cullUploads;
                    ib.profiledCullBytes = expanded.size() * sizeof(uint32_t);
                    const auto allocated = size_t(ib.cullIndices.allocatedSize);
                    ib.profiledResourceAllocatedBytes += allocated;
                    indexProfile.requestedBytes += ib.profiledCullBytes;
                    indexProfile.resourceAllocatedBytes += allocated;
                    indexProfile.cullBytes += ib.profiledCullBytes;
                    indexProfile.updatePeaks();
                }
            }
            const std::array<uint32_t, 4> range{g.firstIndex, 0, 0, 0};
            bindVertexConstants(e, 4, range.data(), sizeof(range));
            if (boundCullIndices != ib.cullIndices) {
                [e setVertexBuffer:ib.cullIndices offset:0 atIndex:17];
                boundCullIndices = ib.cullIndices;
                ++stateBindings;
            }
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:g.indexCount];
        } else {
            [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                          indexCount:g.indexCount
                           indexType:MTLIndexTypeUInt16
                         indexBuffer:ib.buffer
                   indexBufferOffset:size_t(g.firstIndex) * 2];
        }
        if (retainedColor)
            ++attachmentCounters.retainedColorDraws;
        if (profileFrame) {
            // The pointer follows every final PSO selection, including helper
            // splits and optional attachment/prefix retries. unordered_map
            // rehashing preserves references to its cached Pipeline entries.
            // This intersection deliberately makes NO side-effect/purity or
            // safe-elision claim; mayDiscard is only a compiled-MSL observation.
            MetalGpuProfiler::FragmentDrawDiagnostic diagnostic;
            diagnostic.pipelineKnown = sampledWorldPipeline && sampledWorldPipeline->state == p;
            diagnostic.fragmentPresent = diagnostic.pipelineKnown
                                             ? sampledWorldPipeline->fragmentPresent : fs != nullptr;
            if (diagnostic.pipelineKnown) {
                diagnostic.colorWriteMaskNone =
                    sampledWorldPipeline->colorWriteMask == MTLColorWriteMaskNone;
                diagnostic.alphaToCoverage = sampledWorldPipeline->alphaToCoverage;
                diagnostic.sampleCount = sampledWorldPipeline->sampleCount;
            }
            diagnostic.mayDiscard = fs && fs->mayDiscard;
            diagnostic.colorAttached = encodedColor != nil;
            diagnostic.depthAttached = encodedDepth != nil;
            diagnostic.activeQuery = activeQuery != SIZE_MAX;
            profileFrame->recordDraw(encoderProfile, draw.fragmentName, &diagnostic);
        }
        if (hasColor) {
            auto &output = surfaces.at(draw.surfaceKey(0));
            if (integrityEpoch) {
                if (!sampledWorldPipeline || sampledWorldPipeline->state != p || actualColor != output.texture) {
                    output.lineageStamp = {};
                    presentLineageFrame.fail(MetalPresentLineage::resourceUnknown);
                } else if (sampledWorldPipeline->fragmentPresent &&
                           sampledWorldPipeline->colorWriteMask != MTLColorWriteMaskNone) {
                    lineageWrite(output.lineageResource);
                    presentLineageFrame.color(output.lineageStamp, output.lineageResource, false, false,
                                             uint32_t(sampledWorldPipeline->colorWriteMask));
                }
            }
            if ((flags & 0x1100000) && (!blurRectEmpty(output.logicalBlurRegion) ||
                                        (fragmentName == "XREngine_GaussClamped" && bloomControl.snap))) {
                const auto *quad = checkedPostQuad();
                BlurRect written =
                    quad ? quad->rectangle
                         : BlurRect{draw.viewport[0], draw.viewport[1], draw.viewport[0] + draw.viewport[2],
                                    draw.viewport[1] + draw.viewport[3]};
                if (flags & 0x20) {
                    const auto lt = word(a + 112), rb = word(a + 116);
                    written = blurRectIntersection(written, {lt & 65535, lt >> 16, rb & 65535, rb >> 16});
                }
                invalidateBlurRect(output.logicalBlurRegion, written);
                if (quad && fragmentName == "XREngine_GaussClamped" && bloomControl.snap &&
                    !(flags & (1u | 6u | 8u | 0x800u | 0x4000u | 0x40000u)) && a[97] == 8 &&
                    (flags & 0x1100000) == 0x1100000 && !blurRectEmpty(written))
                    output.logicalBlurRegion = written;
            }
        }
        if (inspectPass) {
            const auto label = std::to_string(draws) + ":" + draw.fragmentName + ":" + std::to_string(fflags);
            if (draw.fragmentName != "XREngine_Histogram")
                captureTexture(color, label + ":output");
            if ((draw.fragmentName == "XREngine_Histogram" && inspectedPrograms[draw.fragmentName] == 1) ||
                draw.fragmentName == "XREngine_Final5" || draw.fragmentName == "GUIFadeToWhite")
                for (unsigned slot = 0; slot < 16; ++slot)
                    if (requiredTextures & (1u << slot))
                        captureTexture(textures[slot],
                                       label + ":input" + std::to_string(slot) + ":exp" +
                                           std::to_string(draw.textureObjects[slot].exponent));
        }
        ++draws;
        Native::recordWorldSubmission(draw.material);
        return cpu.returning(true);
    }
    bool prepareAdjacentClear(PendingClear &pending, const Native::WorldClear &c) {
        if ((c.flags & ~49u) || !(c.flags & 49u))
            return false;
        // The backend has one actual color attachment. Other captured MRT
        // clears keep their original independent pass ordering.
        if (c.flags & 1)
            for (unsigned slot = 1; slot < 4; ++slot)
                if (c.targets[slot])
                    return false;
        for (unsigned slot : {0u, 4u}) {
            const bool depth = slot == 4;
            if (!c.targets[slot] || !(depth ? c.flags & 48 : c.flags & 1))
                continue;
            const auto found = surfaces.find(c.surfaceKey(slot));
            // Do not reorder first allocation/growth relative to the clear.
            // Stable existing surfaces are the useful steady-state case.
            if (found == surfaces.end())
                return false;
            const auto &s = found->second;
            const auto t = s.texture;
            if (!t || s.depth != depth || s.width < c.viewport[0] + c.viewport[2] ||
                s.height < c.viewport[1] + c.viewport[3] || t.textureType != MTLTextureType2D ||
                t.arrayLength != 1 || t.mipmapLevelCount != 1 || t.sampleCount != 1 ||
                t.width != uint64_t(s.width) * scale || t.height != uint64_t(s.height) * scale ||
                t.pixelFormat != (depth ? MTLPixelFormatDepth32Float_Stencil8 : MTLPixelFormatRGBA16Float))
                return false;
            auto rectangle = c.rectangle.value_or(
                std::array<int32_t, 4>{0, 0, int32_t(s.width), int32_t(s.height)});
            for (unsigned i = 0; i < 4; ++i)
                rectangle[i] = std::clamp(rectangle[i], 0, int32_t(i % 2 ? s.height : s.width));
            if (rectangle != std::array<int32_t, 4>{0, 0, int32_t(s.width), int32_t(s.height)})
                return false;
            if (depth) {
                pending.depth = t;
                pending.depthWidth = uint32_t(t.width);
                pending.depthHeight = uint32_t(t.height);
            } else {
                pending.color = t;
                pending.colorWidth = uint32_t(t.width);
                pending.colorHeight = uint32_t(t.height);
            }
        }
        if ((!pending.color && !pending.depth) || (pending.color && pending.color == pending.depth))
            return false;
        pending.source = &c;
        if (pending.color) {
            auto &s = surfaces.at(c.surfaceKey(0));
            invalidateBlurRect(s.logicalBlurRegion, {0, 0, s.width, s.height});
        }
        // Preserve the existing clear boundary. A deferred clear never crosses
        // an already-open encoder or mutates its load actions retroactively.
        endEncoder();
        return true;
    }
    void worldCommand(const Native::WorldDraw &draw, const Native::PreviewFramePart &part, size_t meshIndex) {
        try {
            drawWorld(draw, part, meshIndex);
        } catch (const std::exception &e) {
            std::fprintf(stderr, "[MetalWorldFailure] %s flags=%u: %s\n",
                         draw.fragmentName.c_str(), draw.fragmentFlags, e.what());
            throw;
        }
    }
    struct PreparedStencilClear {
        MTLRenderPassDescriptor *pass = nil;
        id<MTLRenderCommandEncoder> owner = nil;
        id<MTLTexture> depth = nil;
        uint64_t generation = 0;
    };
    PreparedStencilClear preparePreclearStencil(const Native::WorldClear &c) {
        auto &info = preclearStencilCounters;
        ++info.clearCalls;
        info.exactFlag32Calls += c.flags == 32;
        const auto fallback = [&](uint64_t &counter) { ++counter; return PreparedStencilClear{}; };
        if (c.flags != 32)
            return fallback(info.fallbackFlags);
        if (!preclearStencilSupported || coalesceQueries || adjacentClearCounters.requested || pendingClear)
            return fallback(info.fallbackPolicy);
        if (activeQuery != SIZE_MAX || encoderVisibility)
            return fallback(info.fallbackQuery);
        if (!encoder)
            return fallback(info.fallbackNoEncoder);
        if (!deferredStencilOwner)
            return fallback(info.fallbackNotDeferred);
        if (deferredStencilOwner != encoder || deferredStencilGeneration != encoderGeneration) {
            finalizeDeferredStencil(false);
            return fallback(info.fallbackNotDeferred);
        }
        const auto found = surfaces.find(c.surfaceKey(4));
        if (!c.targets[4] || found == surfaces.end() || !found->second.texture)
            return fallback(info.fallbackMissing);
        const auto &s = found->second;
        const uint64_t requiredWidth = uint64_t(c.viewport[0]) + c.viewport[2];
        const uint64_t requiredHeight = uint64_t(c.viewport[1]) + c.viewport[3];
        if (requiredWidth > UINT32_MAX || requiredHeight > UINT32_MAX ||
            s.width > INT32_MAX || s.height > INT32_MAX ||
            s.width < requiredWidth || s.height < requiredHeight)
            return fallback(info.fallbackGrowthOrOverflow);
        if (!s.depth || !knownOwnedStencil(s.texture) ||
            s.texture.width != uint64_t(s.width) * scale ||
            s.texture.height != uint64_t(s.height) * scale || c.stencil > 255 || !std::isfinite(c.depth))
            return fallback(info.fallbackShape);
        auto rectangle = c.rectangle.value_or(
            std::array<int32_t, 4>{0, 0, int32_t(s.width), int32_t(s.height)});
        for (unsigned i = 0; i != 4; ++i)
            rectangle[i] = std::clamp(rectangle[i], 0, int32_t(i % 2 ? s.height : s.width));
        if (rectangle != std::array<int32_t, 4>{0, 0, int32_t(s.width), int32_t(s.height)})
            return fallback(info.fallbackPartial);
        if (encodedDepth != s.texture)
            return fallback(info.fallbackIdentity);
        // The full clear is single-target/flags32. All fallible CPU inputs
        // exist before the old encoder's stencil store can be discarded.
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        if (!pass)
            return fallback(info.fallbackPassAllocation);
        pass.depthAttachment.texture = s.texture;
        pass.depthAttachment.loadAction = MTLLoadActionLoad;
        pass.depthAttachment.storeAction = MTLStoreActionStore;
        pass.depthAttachment.clearDepth = std::clamp(c.depth, 0.0f, 1.0f);
        pass.stencilAttachment.texture = s.texture;
        pass.stencilAttachment.loadAction = MTLLoadActionClear;
        pass.stencilAttachment.storeAction = MTLStoreActionStore;
        pass.stencilAttachment.clearStencil = c.stencil;
        ++info.eligibleFullMatches;
        return {pass, encoder, s.texture, encoderGeneration};
    }
    void profilePreClearStores(const Native::WorldClear &c) noexcept {
        using G = MetalGpuProfiler;
        G::PreClearStoreDiagnostic d;
        d.openPass = encoderProfile;
        d.encoderOpen = encoder != nil;
        d.activeQuery = activeQuery != SIZE_MAX;
        d.visibilityBuffer = encoderVisibility != nil;
        d.adjacentPolicy = adjacentClearCounters.requested;
        d.encodedColor = encodedColor ? encodedColor.gpuResourceID._impl : 0;
        d.encodedDepth = encodedDepth ? encodedDepth.gpuResourceID._impl : 0;
        d.flags = c.flags;
        if (c.targets[0] && (c.flags & 1u)) d.requestedMask |= 1u;
        if (c.targets[4]) d.requestedMask |= c.flags & 48u;
        if (!d.encoderOpen) d.commonRejected |= G::PreClearNoEncoder;
        if (d.adjacentPolicy) d.commonRejected |= G::PreClearAdjacentPolicy;
        if ((c.flags & ~49u) || !d.requestedMask) d.commonRejected |= G::PreClearFlags;
        if (c.flags & 1u)
            for (unsigned slot = 1; slot != 4; ++slot)
                if (c.targets[slot]) d.commonRejected |= G::PreClearMrt;
        const uint64_t requiredWidth = uint64_t(c.viewport[0]) + c.viewport[2];
        const uint64_t requiredHeight = uint64_t(c.viewport[1]) + c.viewport[3];
        id<MTLTexture> colorTexture = nil, depthTexture = nil;
        const auto inspect = [&](unsigned slot, G::PreClearStoreAspect &a,
                                 id<MTLTexture> actual, id<MTLTexture> __strong &observed) {
            a.key = c.surfaceKey(slot);
            const auto found = surfaces.find(a.key);
            if (found == surfaces.end() || !found->second.texture) {
                a.rejected |= G::PreClearMissing;
                return;
            }
            const auto &s = found->second;
            auto t = s.texture;
            observed = t;
            a.resource = t.gpuResourceID._impl;
            a.logicalWidth = s.width;
            a.logicalHeight = s.height;
            a.width = t.width;
            a.height = t.height;
            a.format = uint32_t(t.pixelFormat);
            if (requiredWidth > UINT32_MAX || requiredHeight > UINT32_MAX)
                a.rejected |= G::PreClearOverflow;
            else if (s.width < requiredWidth || s.height < requiredHeight)
                a.rejected |= G::PreClearGrowth;
            if (s.width > INT32_MAX || s.height > INT32_MAX)
                a.rejected |= G::PreClearOverflow;
            else {
                a.rectangle = c.rectangle.value_or(
                    std::array<int32_t, 4>{0, 0, int32_t(s.width), int32_t(s.height)});
                for (unsigned i = 0; i != 4; ++i)
                    a.rectangle[i] = std::clamp(a.rectangle[i], 0, int32_t(i % 2 ? s.height : s.width));
                if (a.rectangle != std::array<int32_t, 4>{0, 0, int32_t(s.width), int32_t(s.height)})
                    a.rejected |= G::PreClearPartial;
            }
            const bool depth = slot == 4;
            if (!s.width || !s.height || s.depth != depth || t.device != device ||
                t.pixelFormat != (depth ? MTLPixelFormatDepth32Float_Stencil8 : MTLPixelFormatRGBA16Float) ||
                t.width != uint64_t(s.width) * scale || t.height != uint64_t(s.height) * scale ||
                t.textureType != MTLTextureType2D || t.depth != 1 || t.arrayLength != 1 ||
                t.mipmapLevelCount != 1 || t.sampleCount != 1 ||
                t.parentTexture || t.buffer || t.heap || t.iosurface || t.isSparse ||
                t.shareable || t.remoteStorageTexture || t.framebufferOnly ||
                t.storageMode == MTLStorageModeMemoryless)
                a.rejected |= G::PreClearShapeAlias;
            // Bound both the pixel count and its largest nominal content
            // multiplier; this is not a physical D32S8 allocation estimate.
            if (!a.width || !a.height || a.width > UINT64_MAX / 8 / a.height)
                a.rejected |= G::PreClearOverflow;
            else
                a.pixels = a.width * a.height;
            if (d.encoderOpen && actual != t)
                a.rejected |= G::PreClearIdentity;
        };
        if (d.requestedMask & 1u) inspect(0, d.color, encodedColor, colorTexture);
        if (d.requestedMask & 48u) inspect(4, d.depthStencil, encodedDepth, depthTexture);
        if (colorTexture && colorTexture == depthTexture)
            d.commonRejected |= G::PreClearShapeAlias;
        // Any unknown/growing/aliased selected target can close the old
        // encoder and observe its contents before another aspect is cleared.
        // Reject the entire local proof rather than predict through it.
        constexpr uint32_t unstable = G::PreClearMissing | G::PreClearGrowth |
            G::PreClearOverflow | G::PreClearShapeAlias;
        if ((d.requestedMask & 1u) && (d.requestedMask & 48u) &&
            ((d.color.rejected | d.depthStencil.rejected) & unstable))
            d.commonRejected |= G::PreClearOtherTargetUnproven;
        if (!d.commonRejected) {
            if ((d.requestedMask & 1u) && !d.color.rejected) d.candidateMask |= 1u;
            if ((d.requestedMask & 48u) && !d.depthStencil.rejected)
                d.candidateMask |= d.requestedMask & 48u;
        }
        profileFrame->recordPreClearStores(d);
    }
    bool inEncoderStencilClear(const Native::WorldClear &c) {
        auto &info = inEncoderStencilCounters;
        ++info.calls;
        info.exactFlag32Calls += c.flags == 32;
        const auto fallback = [&](uint64_t &reason) { ++reason; ++info.fallbacks; return false; };
        if (c.flags != 32 || c.stencil > 255)
            return fallback(info.fallbackFlags);
        // A load-action clear does not contribute visibility samples. Do not
        // introduce a helper draw into either active or retained query state.
        if (activeQuery != SIZE_MAX || encoderVisibility || encoderQueryEnabled)
            return fallback(info.fallbackQuery);
        if (coalesceQueries || adjacentClearCounters.requested || pendingClear ||
            preclearStencilCounters.requested || deferredStencilOwner)
            return fallback(info.fallbackPolicy);
        if (!command || !encoder || !encodedColor || !encodedDepth)
            return fallback(info.fallbackNoEncoder);
        // Stable lookup only, before surface() could grow/copy/end a pass.
        const auto foundDepth = surfaces.find(c.surfaceKey(4));
        const auto foundColor = surfaces.find(c.surfaceKey(0));
        if (!c.targets[4] || !c.targets[0] || foundDepth == surfaces.end() ||
            foundColor == surfaces.end() || !foundDepth->second.texture || !foundColor->second.texture)
            return fallback(info.fallbackMissing);
        const auto &depth = foundDepth->second;
        const auto &color = foundColor->second;
        const uint64_t requiredWidth = uint64_t(c.viewport[0]) + c.viewport[2];
        const uint64_t requiredHeight = uint64_t(c.viewport[1]) + c.viewport[3];
        if (requiredWidth > UINT32_MAX || requiredHeight > UINT32_MAX || !depth.width || !depth.height ||
            depth.width > INT32_MAX || depth.height > INT32_MAX ||
            depth.width < requiredWidth || depth.height < requiredHeight)
            return fallback(info.fallbackGrowthOrOverflow);
        auto rectangle = c.rectangle.value_or(
            std::array<int32_t, 4>{0, 0, int32_t(depth.width), int32_t(depth.height)});
        for (unsigned i = 0; i < 4; ++i)
            rectangle[i] = std::clamp(rectangle[i], 0, int32_t(i % 2 ? depth.height : depth.width));
        if (rectangle != std::array<int32_t, 4>{0, 0, int32_t(depth.width), int32_t(depth.height)})
            return fallback(info.fallbackPartial);
        if (!depth.depth || color.depth || depth.texture != encodedDepth || color.texture != encodedColor ||
            encodedColor == encodedDepth)
            return fallback(info.fallbackIdentity);
        const auto ownedColor = [&](id<MTLTexture> __unsafe_unretained t) {
            return t.device == device && t.pixelFormat == MTLPixelFormatRGBA16Float &&
                t.depth == 1 && t.textureType == MTLTextureType2D && t.arrayLength == 1 &&
                t.mipmapLevelCount == 1 && t.sampleCount == 1 && !t.parentTexture && !t.buffer &&
                !t.heap && !t.iosurface && !t.isSparse && !t.shareable && !t.remoteStorageTexture &&
                !t.framebufferOnly && t.storageMode == MTLStorageModePrivate &&
                (t.usage & MTLTextureUsageRenderTarget);
        };
        const uint64_t nativeWidth = uint64_t(depth.width) * scale;
        const uint64_t nativeHeight = uint64_t(depth.height) * scale;
        if (!nativeWidth || !nativeHeight || nativeWidth > UINT32_MAX || nativeHeight > UINT32_MAX ||
            !knownOwnedStencil(encodedDepth) || encodedDepth.storageMode != MTLStorageModePrivate ||
            !(encodedDepth.usage & MTLTextureUsageRenderTarget) || !ownedColor(encodedColor) ||
            encodedDepth.width != nativeWidth || encodedDepth.height != nativeHeight ||
            encodedColor.width != nativeWidth || encodedColor.height != nativeHeight ||
            uint64_t(color.width) * scale != nativeWidth || uint64_t(color.height) * scale != nativeHeight)
            return fallback(info.fallbackShape);
        ++info.eligible;
        if (inEncoderStencilPreflightMiss)
            return fallback(info.fallbackPreflight);
        id<MTLRenderPipelineState> p = nil;
        try {
            // Resolve every fallible input before changing the current encoder.
            // The descriptor has no FS, no color writes, no A2C and sample1.
            p = pipeline("in-encoder-stencil-clear", nativeFunction(@"clearVertex"), nil, nil,
                         encodedColor.pixelFormat, encodedDepth.pixelFormat, 0, nullptr, false,
                         nullptr, nullptr, true);
            if (!inEncoderStencilState) {
                MTLDepthStencilDescriptor *ds = [MTLDepthStencilDescriptor new];
                MTLStencilDescriptor *st = [MTLStencilDescriptor new];
                if (!ds || !st)
                    return fallback(info.fallbackPreflight);
                ds.depthCompareFunction = MTLCompareFunctionAlways;
                ds.depthWriteEnabled = NO;
                st.stencilCompareFunction = MTLCompareFunctionAlways;
                st.stencilFailureOperation = MTLStencilOperationKeep;
                st.depthFailureOperation = MTLStencilOperationKeep;
                st.depthStencilPassOperation = MTLStencilOperationReplace;
                st.readMask = st.writeMask = 255;
                ds.frontFaceStencil = st;
                ds.backFaceStencil = st;
                inEncoderStencilState = [device newDepthStencilStateWithDescriptor:ds];
            }
            if (!p || !inEncoderStencilState)
                return fallback(info.fallbackPreflight);
        } catch (const std::exception &) {
            return fallback(info.fallbackPreflight);
        }
        id<MTLRenderCommandEncoder> __unsafe_unretained previousEncoder = encoder;
        id<MTLCommandBuffer> __unsafe_unretained previousCommand = command;
        const auto previousGeneration = encoderGeneration;
        const auto previousEncoders = queryCounters.renderEncoders;
        const auto previousSubmitted = submitted.size();
        struct Invalidate {
            Impl &owner;
            ~Invalidate() { owner.invalidateBindings(); }
        } invalidate{*this};
        // No fallback/catch/replay exists after the first encoder mutation.
        // clearVertex receives a known finite Z=0; flags32 ignores c.depth.
        const std::array<Native::EngineVector, 2> constants{};
        [encoder setRenderPipelineState:p];
        [encoder setDepthStencilState:inEncoderStencilState];
        [encoder setStencilReferenceValue:c.stencil];
        [encoder setVertexBytes:constants.data() length:sizeof(constants) atIndex:0];
        [encoder setViewport:MTLViewport{0, 0, double(nativeWidth), double(nativeHeight), 0, 1}];
        [encoder setScissorRect:MTLScissorRect{0, 0, size_t(nativeWidth), size_t(nativeHeight)}];
        [encoder setCullMode:MTLCullModeNone];
        [encoder setDepthBias:0 slopeScale:0 clamp:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        ++info.applied;
        ++info.helperDraws;
        info.sameEncoderApplications += encoder == previousEncoder && encoderGeneration == previousGeneration;
        info.sameCommandApplications += command == previousCommand;
        info.newEncoderDelta += queryCounters.renderEncoders - previousEncoders;
        info.newSubmittedDelta += submitted.size() - previousSubmitted;
        info.lastAppliedFrame = frames + 1;
        info.lastEncoderGeneration = encoderGeneration;
        info.lastEncoderBefore = uint64_t(reinterpret_cast<uintptr_t>((__bridge void *)previousEncoder));
        info.lastEncoderAfter = uint64_t(reinterpret_cast<uintptr_t>((__bridge void *)encoder));
        info.lastCommandBefore = uint64_t(reinterpret_cast<uintptr_t>((__bridge void *)previousCommand));
        info.lastCommandAfter = uint64_t(reinterpret_cast<uintptr_t>((__bridge void *)command));
        info.lastColorResource = encodedColor.gpuResourceID._impl;
        info.lastDepthResource = encodedDepth.gpuResourceID._impl;
        info.width = uint32_t(nativeWidth);
        info.height = uint32_t(nativeHeight);
        profileDraw(encoderProfile, "in-encoder-stencil-clear");
        return true;
    }
    bool inEncoderPartialStencilClear(const Native::WorldClear &c) {
        auto &info = inEncoderPartialStencilCounters;
        ++info.calls;
        info.exactFlag32Calls += c.flags == 32;
        const auto fallback = [&](uint64_t &reason) { ++reason; ++info.fallbacks; return false; };
        if (c.flags != 32 || c.stencil > 255)
            return fallback(info.fallbackFlags);
        // A load-action clear does not contribute visibility samples. Do not
        // introduce a helper draw into either active or retained query state.
        if (activeQuery != SIZE_MAX || encoderVisibility || encoderQueryEnabled)
            return fallback(info.fallbackQuery);
        if (coalesceQueries || adjacentClearCounters.requested || pendingClear ||
            preclearStencilCounters.requested || deferredStencilOwner)
            return fallback(info.fallbackPolicy);
        if (!command || !encoder || !encodedColor || !encodedDepth)
            return fallback(info.fallbackNoEncoder);
        // Stable lookup only, before surface() could grow/copy/end a pass.
        const auto foundDepth = surfaces.find(c.surfaceKey(4));
        const auto foundColor = surfaces.find(c.surfaceKey(0));
        if (!c.targets[4] || !c.targets[0] || foundDepth == surfaces.end() ||
            foundColor == surfaces.end() || !foundDepth->second.texture || !foundColor->second.texture)
            return fallback(info.fallbackMissing);
        const auto &depth = foundDepth->second;
        const auto &color = foundColor->second;
        const uint64_t requiredWidth = uint64_t(c.viewport[0]) + c.viewport[2];
        const uint64_t requiredHeight = uint64_t(c.viewport[1]) + c.viewport[3];
        if (requiredWidth > UINT32_MAX || requiredHeight > UINT32_MAX || !depth.width || !depth.height ||
            depth.width > INT32_MAX || depth.height > INT32_MAX ||
            depth.width < requiredWidth || depth.height < requiredHeight)
            return fallback(info.fallbackGrowthOrOverflow);
        auto rectangle = c.rectangle.value_or(
            std::array<int32_t, 4>{0, 0, int32_t(depth.width), int32_t(depth.height)});
        for (unsigned i = 0; i < 4; ++i)
            rectangle[i] = std::clamp(rectangle[i], 0, int32_t(i % 2 ? depth.height : depth.width));
        if (rectangle[2] <= rectangle[0] || rectangle[3] <= rectangle[1])
            return fallback(info.fallbackEmpty);
        if (rectangle == std::array<int32_t, 4>{0, 0, int32_t(depth.width), int32_t(depth.height)})
            return fallback(info.fallbackFull);
        // The original PARTIAL path feeds clamped c.depth to clearVertex,
        // even for stencil-only work. Preserve that payload/clip behavior;
        // nonfinite input remains on the original path, never repaired to Z0.
        if ((std::bit_cast<uint32_t>(c.depth) & 0x7f800000u) == 0x7f800000u)
            return fallback(info.fallbackNonfiniteDepth);
        if (!depth.depth || color.depth || depth.texture != encodedDepth || color.texture != encodedColor ||
            encodedColor == encodedDepth)
            return fallback(info.fallbackIdentity);
        const auto ownedColor = [&](id<MTLTexture> __unsafe_unretained t) {
            return t.device == device && t.pixelFormat == MTLPixelFormatRGBA16Float &&
                t.depth == 1 && t.textureType == MTLTextureType2D && t.arrayLength == 1 &&
                t.mipmapLevelCount == 1 && t.sampleCount == 1 && !t.parentTexture && !t.buffer &&
                !t.heap && !t.iosurface && !t.isSparse && !t.shareable && !t.remoteStorageTexture &&
                !t.framebufferOnly && t.storageMode == MTLStorageModePrivate &&
                (t.usage & MTLTextureUsageRenderTarget);
        };
        const uint64_t nativeWidth = uint64_t(depth.width) * scale;
        const uint64_t nativeHeight = uint64_t(depth.height) * scale;
        if (!nativeWidth || !nativeHeight || nativeWidth > UINT32_MAX || nativeHeight > UINT32_MAX ||
            !knownOwnedStencil(encodedDepth) || encodedDepth.storageMode != MTLStorageModePrivate ||
            !(encodedDepth.usage & MTLTextureUsageRenderTarget) || !ownedColor(encodedColor) ||
            encodedDepth.width != nativeWidth || encodedDepth.height != nativeHeight ||
            encodedColor.width != nativeWidth || encodedColor.height != nativeHeight ||
            uint64_t(color.width) * scale != nativeWidth || uint64_t(color.height) * scale != nativeHeight)
            return fallback(info.fallbackShape);
        ++info.eligible;
        if (inEncoderPartialStencilPreflightMiss)
            return fallback(info.fallbackPreflight);
        id<MTLRenderPipelineState> p = nil;
        try {
            // Resolve every fallible input before changing the current encoder.
            // The descriptor has no FS, no color writes, no A2C and sample1.
            p = pipeline("in-encoder-partial-stencil-clear", nativeFunction(@"clearVertex"), nil, nil,
                         encodedColor.pixelFormat, encodedDepth.pixelFormat, 0, nullptr, false,
                         nullptr, nullptr, true);
            if (!inEncoderStencilState) {
                MTLDepthStencilDescriptor *ds = [MTLDepthStencilDescriptor new];
                MTLStencilDescriptor *st = [MTLStencilDescriptor new];
                if (!ds || !st)
                    return fallback(info.fallbackPreflight);
                ds.depthCompareFunction = MTLCompareFunctionAlways;
                ds.depthWriteEnabled = NO;
                st.stencilCompareFunction = MTLCompareFunctionAlways;
                st.stencilFailureOperation = MTLStencilOperationKeep;
                st.depthFailureOperation = MTLStencilOperationKeep;
                st.depthStencilPassOperation = MTLStencilOperationReplace;
                st.readMask = st.writeMask = 255;
                ds.frontFaceStencil = st;
                ds.backFaceStencil = st;
                inEncoderStencilState = [device newDepthStencilStateWithDescriptor:ds];
            }
            if (!p || !inEncoderStencilState)
                return fallback(info.fallbackPreflight);
        } catch (const std::exception &) {
            return fallback(info.fallbackPreflight);
        }
        id<MTLRenderCommandEncoder> __unsafe_unretained previousEncoder = encoder;
        id<MTLCommandBuffer> __unsafe_unretained previousCommand = command;
        const auto previousGeneration = encoderGeneration;
        const auto previousEncoders = queryCounters.renderEncoders;
        const auto previousSubmitted = submitted.size();
        struct Invalidate {
            Impl &owner;
            ~Invalidate() { owner.invalidateBindings(); }
        } invalidate{*this};
        // No fallback/catch/replay exists after the first encoder mutation.
        // Same original partial-clear payload and float clamp, including
        // the ignored color lanes. No manual quantization or Z substitution.
        const std::array<Native::EngineVector, 2> constants{
            c.color, Native::EngineVector{std::clamp(c.depth, 0.0f, 1.0f), 0, 0, 0}};
        const MTLScissorRect scissor{size_t(rectangle[0]) * scale, size_t(rectangle[1]) * scale,
            size_t(rectangle[2] - rectangle[0]) * scale, size_t(rectangle[3] - rectangle[1]) * scale};
        [encoder setRenderPipelineState:p];
        [encoder setDepthStencilState:inEncoderStencilState];
        [encoder setStencilReferenceValue:c.stencil];
        [encoder setVertexBytes:constants.data() length:sizeof(constants) atIndex:0];
        [encoder setFragmentBytes:constants.data() length:sizeof(constants) atIndex:0];
        [encoder setViewport:MTLViewport{0, 0, double(nativeWidth), double(nativeHeight), 0, 1}];
        [encoder setScissorRect:scissor];
        [encoder setCullMode:MTLCullModeNone];
        [encoder setDepthBias:0 slopeScale:0 clamp:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        ++info.applied;
        ++info.helperDraws;
        info.sameEncoderApplications += encoder == previousEncoder && encoderGeneration == previousGeneration;
        info.sameCommandApplications += command == previousCommand;
        info.newEncoderDelta += queryCounters.renderEncoders - previousEncoders;
        info.newSubmittedDelta += submitted.size() - previousSubmitted;
        info.lastAppliedFrame = frames + 1;
        info.lastEncoderGeneration = encoderGeneration;
        info.lastEncoderBefore = uint64_t(reinterpret_cast<uintptr_t>((__bridge void *)previousEncoder));
        info.lastEncoderAfter = uint64_t(reinterpret_cast<uintptr_t>((__bridge void *)encoder));
        info.lastCommandBefore = uint64_t(reinterpret_cast<uintptr_t>((__bridge void *)previousCommand));
        info.lastCommandAfter = uint64_t(reinterpret_cast<uintptr_t>((__bridge void *)command));
        info.lastColorResource = encodedColor.gpuResourceID._impl;
        info.lastDepthResource = encodedDepth.gpuResourceID._impl;
        info.width = uint32_t(nativeWidth);
        info.height = uint32_t(nativeHeight);
        info.lastScissorX = uint32_t(scissor.x);
        info.lastScissorY = uint32_t(scissor.y);
        info.lastScissorWidth = uint32_t(scissor.width);
        info.lastScissorHeight = uint32_t(scissor.height);
        info.lastDepthBits = std::bit_cast<uint32_t>(constants[1][0]);
        profileDraw(encoderProfile, "in-encoder-partial-stencil-clear");
        return true;
    }
    bool clear(const Native::WorldClear &c, const PreparedStencilClear *prepared = nullptr) {
        bool encoded = false;
        for (unsigned slot = 0; slot < 5; ++slot) {
            const bool depth = slot == 4;
            if (!c.targets[slot] || !(depth ? c.flags & 48 : c.flags & 1))
                continue;
            auto &s = surface(c.surfaceKey(slot), c.viewport[0] + c.viewport[2],
                              c.viewport[1] + c.viewport[3], depth);
            const bool samePrepared = prepared && depth && c.flags == 32 &&
                prepared->owner == encoder && prepared->generation == encoderGeneration &&
                prepared->depth == s.texture && deferredStencilOwner == encoder;
            if (prepared && !samePrepared) {
                ++preclearStencilCounters.badDeferredOwner;
                encodeOutcome(IntegrityOutcome::unknown, IntegrityReason::invalidState);
            }
            const bool discardedStencil = endEncoder(samePrepared && !preclearAllStore);
            ensureCommand();
            auto rectangle =
                c.rectangle.value_or(std::array<int32_t, 4>{0, 0, int32_t(s.width), int32_t(s.height)});
            for (unsigned i = 0; i < 4; ++i)
                rectangle[i] = std::clamp(rectangle[i], 0, int32_t(i % 2 ? s.height : s.width));
            if (rectangle[2] <= rectangle[0] || rectangle[3] <= rectangle[1])
                continue;
            encoded = true;
            if (!depth)
                invalidateBlurRect(s.logicalBlurRegion, {uint32_t(rectangle[0]), uint32_t(rectangle[1]),
                                                         uint32_t(rectangle[2]), uint32_t(rectangle[3])});
            const bool full = rectangle == std::array<int32_t, 4>{0, 0, int32_t(s.width), int32_t(s.height)};
            if (full) {
                MTLRenderPassDescriptor *pass = samePrepared ? prepared->pass
                    : [MTLRenderPassDescriptor renderPassDescriptor];
                if (depth && !samePrepared) {
                    pass.depthAttachment.texture = s.texture;
                    pass.depthAttachment.loadAction = (c.flags & 16) ? MTLLoadActionClear : MTLLoadActionLoad;
                    pass.depthAttachment.storeAction = MTLStoreActionStore;
                    pass.depthAttachment.clearDepth = std::clamp(c.depth, 0.0f, 1.0f);
                    pass.stencilAttachment.texture = s.texture;
                    pass.stencilAttachment.loadAction =
                        (c.flags & 32) ? MTLLoadActionClear : MTLLoadActionLoad;
                    pass.stencilAttachment.storeAction = MTLStoreActionStore;
                    pass.stencilAttachment.clearStencil = c.stencil;
                } else if (!depth) {
                    pass.colorAttachments[0].texture = s.texture;
                    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                    pass.colorAttachments[0].clearColor =
                        MTLClearColorMake(c.color[0], c.color[1], c.color[2], c.color[3]);
                }
                id<MTLRenderCommandEncoder> e = nil;
                const bool simulatedNil = discardedStencil &&
                    preclearFault == MetalPreclearStencilTestAccess::Fault::ReplacementEncoderNil;
                if (simulatedNil) {
                    preclearFault = MetalPreclearStencilTestAccess::Fault::None;
                    encodeOutcome(IntegrityOutcome::rejected, IntegrityReason::allocation);
                } else
                    e = renderEncoder(pass, "clear");
                if (!e && discardedStencil) {
                    ++preclearStencilCounters.replacementEncoderFailures;
                    // The old pass already ended. Never replay or repair its
                    // failed replacement as a successful original transfer.
                    throw failure(simulatedNil ? "Simulated nil discarded-stencil replacement dependency"
                                               : "Create discarded-stencil replacement clear", nil);
                }
                [e endEncoding];
                if (integrityEpoch && !depth && e) {
                    lineageWrite(s.lineageResource);
                    presentLineageFrame.color(s.lineageStamp, s.lineageResource, true, true);
                } else if (integrityEpoch && !depth)
                    presentLineageFrame.invalidate(s.lineageStamp, MetalPresentLineage::initializationFailed);
                if (e && discardedStencil) {
                    ++preclearStencilCounters.replacementClearsEncoded;
                    preclearStencilCounters.lastAppliedFrame = frames + 1;
                }
                continue;
            }
            const auto retainedQuery = activeQuery;
            activeQuery = SIZE_MAX;
            auto e = begin(depth ? nil : s.texture, depth ? s.texture : nil, "partial-clear");
            activeQuery = retainedQuery;
            auto p = pipeline(depth ? "clearDepth" : "clearColor", nativeFunction(@"clearVertex"),
                              depth ? nil : nativeFunction(@"clearFragment"), nil,
                              depth ? MTLPixelFormatInvalid : s.texture.pixelFormat,
                              depth ? s.texture.pixelFormat : MTLPixelFormatInvalid);
            [e setRenderPipelineState:p];
            MTLDepthStencilDescriptor *ds = [MTLDepthStencilDescriptor new];
            ds.depthCompareFunction = MTLCompareFunctionAlways;
            ds.depthWriteEnabled = depth && (c.flags & 16);
            if (depth && (c.flags & 32)) {
                MTLStencilDescriptor *st = [MTLStencilDescriptor new];
                st.stencilCompareFunction = MTLCompareFunctionAlways;
                st.depthStencilPassOperation = MTLStencilOperationReplace;
                ds.frontFaceStencil = st;
                ds.backFaceStencil = st;
            }
            auto clearDepthState = [device newDepthStencilStateWithDescriptor:ds];
            if (!clearDepthState)
                encodeOutcome(IntegrityOutcome::rejected, IntegrityReason::allocation);
            [e setDepthStencilState:clearDepthState];
            [e setStencilReferenceValue:c.stencil];
            const std::array<Native::EngineVector, 2> constants{
                c.color, Native::EngineVector{std::clamp(c.depth, 0.0f, 1.0f), 0, 0, 0}};
            vertexConstantArena.invalidateLastBinding();
            [e setVertexBytes:constants.data() length:sizeof(constants) atIndex:0];
            [e setFragmentBytes:constants.data() length:sizeof(constants) atIndex:0];
            [e setViewport:MTLViewport{0, 0, double(s.width * scale), double(s.height * scale), 0, 1}];
            [e setScissorRect:MTLScissorRect{size_t(rectangle[0]) * scale, size_t(rectangle[1]) * scale,
                                             size_t(rectangle[2] - rectangle[0]) * scale,
                                             size_t(rectangle[3] - rectangle[1]) * scale}];
            [e setCullMode:MTLCullModeNone];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            profileDraw(encoderProfile, "partial-clear");
            if (integrityEpoch && !depth && e && clearDepthState) {
                lineageWrite(s.lineageResource);
                presentLineageFrame.color(s.lineageStamp, s.lineageResource, false, true);
            } else if (integrityEpoch && !depth)
                presentLineageFrame.invalidate(s.lineageStamp, MetalPresentLineage::initializationFailed);
            endEncoder();
        }
        return encoded;
    }
    bool resolve(const Native::WorldResolve &r) {
        const unsigned slot = r.flags & 7;
        const bool depth = slot == 4;
        if (slot > 4 || !r.destination.object || r.mip || r.face >= r.destination.faces)
            return reject("unsupported resolve descriptor", IntegrityReason::unsupported);
        auto found = surfaces.find(r.surfaceKey(slot));
        if (found == surfaces.end())
            return reject("resolve source surface missing", IntegrityReason::missingInput);
        auto &source = found->second;
        MTLPixelFormat format = MTLPixelFormatInvalid;
        switch (r.destination.format) {
        case 6:
            format = MTLPixelFormatRGBA8Unorm;
            break;
        case 54:
            format = MTLPixelFormatRGB10A2Unorm;
            break;
        case 26:
            format = MTLPixelFormatRGBA16Unorm;
            break;
        case 23:
            if (depth)
                format = MTLPixelFormatR32Float;
            break;
        }
        if (format == MTLPixelFormatInvalid)
            return reject("unsupported resolve pixel format " + std::to_string(r.destination.format),
                          IntegrityReason::unsupported);
        if (r.rectangle[0] >= r.rectangle[2] || r.rectangle[1] >= r.rectangle[3])
            return reject("empty resolve rectangle");
        auto &destination = resolved[r.destination.key()];
        if (!destination.texture || destination.width != r.destination.width ||
            destination.height != r.destination.height || destination.texture.pixelFormat != format) {
            destination = {texture(r.destination.width * scale, r.destination.height * scale, format,
                                   MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, true,
                                   r.destination.faces),
                           r.destination.width, r.destination.height, false};
            if (integrityEpoch)
                destination.lineageResource = lineageAllocation(destination.texture, r.destination.key());
            endEncoder();
            ensureCommand();
            for (unsigned f = 0; f < r.destination.faces; ++f) {
                auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture = destination.texture;
                pass.colorAttachments[0].slice = f;
                pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                [renderEncoder(pass, "clear") endEncoding];
            }
        }
        auto region = r.rectangle;
        region[2] =
            std::min({(region[2] + 7u) & ~7u, source.width, region[0] + destination.width - r.offset[0]});
        region[3] =
            std::min({(region[3] + 7u) & ~7u, source.height, region[1] + destination.height - r.offset[1]});
        const BlurRect copied = region;
        for (auto &c : region)
            c *= scale;
        bool transferred = false, transferEncoded = false;
        try {
            transferred = transfer(source.texture, destination.texture, region,
                                   {r.offset[0] * scale, r.offset[1] * scale},
                                   std::exp2(float(r.exponent)), r.face,
                                   (logicalBloomDirtyCounters.requested || integrityEpoch) ? &transferEncoded : nullptr);
        } catch (...) {
            if (logicalBloomDirtyCounters.requested) invalidateLogicalBloomUnknown(destination);
            throw;
        }
        if (!transferred)
            encodeOutcome(IntegrityOutcome::rejected, IntegrityReason::invalidState);
        if (integrityEpoch) {
            lineageWrite(destination.lineageResource);
            const auto &sr = source.lineageResource;
            const auto &dr = destination.lineageResource;
            const bool fullCopy = !depth && r.face == 0 &&
                r.destination.faces == 1 && source.texture != destination.texture &&
                r.offset == std::array<uint32_t, 2>{0, 0} &&
                region == std::array<uint32_t, 4>{0, 0, sr.width, sr.height} &&
                sr.width == dr.width && sr.height == dr.height;
            MetalPresentLineage::Resolve copy;
            copy.encoded = transferred && transferEncoded; copy.fullCopy = fullCopy;
            copy.region = region; copy.offset = {r.offset[0] * scale, r.offset[1] * scale};
            copy.face = r.face; copy.mip = r.mip;
            presentLineageFrame.resolve(destination.lineageStamp, source.lineageStamp, sr, dr, copy);
        }
        if (logicalBloomDirtyCounters.requested) {
            bool known = r.face == 0 && r.destination.faces == 1 &&
                         r.rectangle[2] <= UINT32_MAX - 7 && r.rectangle[3] <= UINT32_MAX - 7 &&
                         region[0] < region[2] && region[1] < region[3] &&
                         region[2] <= source.texture.width && region[3] <= source.texture.height;
            for (unsigned c = 0; c != 4; ++c)
                known &= uint64_t(copied[c]) * scale == region[c];
            const uint64_t x = uint64_t(r.offset[0]) * scale, y = uint64_t(r.offset[1]) * scale;
            known &= x <= UINT32_MAX && y <= UINT32_MAX;
            invalidateLogicalBloomWrite(destination, x, y,
                region[2] >= region[0] ? uint64_t(region[2]) - region[0] : 0,
                region[3] >= region[1] ? uint64_t(region[3]) - region[1] : 0,
                transferred && transferEncoded, known);
        } else destination.logicalValid = false;
        const BlurRect written{r.offset[0], r.offset[1], r.offset[0] + copied[2] - copied[0],
                               r.offset[1] + copied[3] - copied[1]};
        invalidateBlurRect(destination.logicalBlurRegion, written);
        if (!depth && r.destination.faces == 1) {
            auto known = blurRectIntersection(source.logicalBlurRegion, copied);
            if (!blurRectEmpty(known)) {
                for (unsigned c = 0; c < 2; ++c) {
                    known[c] = known[c] - copied[c] + r.offset[c];
                    known[c + 2] = known[c + 2] - copied[c] + r.offset[c];
                }
                destination.logicalBlurRegion = known;
            }
        } else
            destination.logicalBlurRegion = {};
        auto reset = [&](unsigned slot, bool d) {
            Native::WorldClear c;
            c.targets[slot] = r.targets[slot];
            c.surfaceBindings[slot] = r.surfaceBindings[slot];
            c.viewport = r.viewport;
            c.flags = d ? 48 : 1;
            c.color = r.color;
            c.depth = r.depth;
            c.stencil = r.stencil;
            c.rectangle = std::array<int32_t, 4>{int32_t(r.rectangle[0]), int32_t(r.rectangle[1]),
                                                 int32_t((r.rectangle[2] + 7u) & ~7u),
                                                 int32_t((r.rectangle[3] + 7u) & ~7u)};
            clear(c);
        };
        if ((r.flags & 0x100) && !depth)
            reset(slot, false);
        if ((r.flags & 0x200) && r.targets[4])
            reset(4, true);
        return true;
    }
    void simple(const SimpleMesh &mesh) {
        invalidateBindings();
        if (mesh.vertices.empty() || mesh.indices.empty()) {
            encodeOutcome(mesh.indices.empty() ? IntegrityOutcome::safeEmpty : IntegrityOutcome::rejected,
                          mesh.indices.empty() ? IntegrityReason::none : IntegrityReason::missingInput);
            return;
        }
        for (auto i : mesh.indices)
            if (i >= mesh.vertices.size())
                throw std::invalid_argument("Invalid immediate mesh index");
        id<MTLTexture> t = nil, uv = nil;
        NSString *fragment = @"alphaFragment";
        bool blend = !mesh.opaque;
        std::shared_ptr<const ColorImage> subtitleImage;
        if (mesh.subtitle) {
            const auto factor = Native::subtitleFontRasterScale(height, frameSettings.subtitleScalePercent);
            if (mesh.colorTexture)
                subtitleImage = Native::subtitleFontReplacementFor(mesh.textureId, mesh.colorTexture, factor);
            else if (mesh.texture)
                subtitleImage = Native::subtitleFontReplacementFor(mesh.textureId, mesh.texture, factor);
        }
        if (mesh.video) {
            const auto &video = *mesh.video;
            if (!video.width || !video.height || video.luma.size() != size_t(video.width) * video.height ||
                video.chroma.size() != size_t(video.width) * video.height / 2)
                throw std::invalid_argument("Invalid owned video frame");
            t = texture(video.width, video.height, MTLPixelFormatR8Unorm, MTLTextureUsageShaderRead, false);
            uv = texture(video.width / 2, video.height / 2, MTLPixelFormatRG8Unorm, MTLTextureUsageShaderRead,
                         false);
            [t replaceRegion:MTLRegionMake2D(0, 0, video.width, video.height)
                 mipmapLevel:0
                   withBytes:video.luma.data()
                 bytesPerRow:video.width];
            [uv replaceRegion:MTLRegionMake2D(0, 0, video.width / 2, video.height / 2)
                  mipmapLevel:0
                    withBytes:video.chroma.data()
                  bytesPerRow:video.width];
            fragment = @"videoFragment";
            blend = false;
        } else if (mesh.colorTexture || subtitleImage) {
            auto effective = subtitleImage ? subtitleImage : mesh.colorTexture;
            if (auto replacement =
                    Native::promptReplacementFor(mesh.textureId, effective, promptSource, mesh.promptContext))
                effective = replacement;
            t = image(effective);
            fragment = @"colorFragment";
        } else if (mesh.texture) {
            auto found = alphaImages.find(mesh.texture.get());
            if (found == alphaImages.end()) {
                const auto &a = *mesh.texture;
                if (!a.width || !a.height || a.pixels.size() != size_t(a.width) * a.height)
                    throw std::invalid_argument("Invalid alpha image");
                auto native =
                    texture(a.width, a.height, MTLPixelFormatR8Unorm, MTLTextureUsageShaderRead, false);
                [native replaceRegion:MTLRegionMake2D(0, 0, a.width, a.height)
                          mipmapLevel:0
                            withBytes:a.pixels.data()
                          bytesPerRow:a.width];
                found = alphaImages.emplace(mesh.texture.get(), AlphaTexture{mesh.texture, native}).first;
            }
            t = found->second.texture;
        } else
            throw std::invalid_argument("Immediate mesh has no image");
        auto e = begin(target, nil, "immediate");
        auto state = pipeline(std::string("simple-") + fragment.UTF8String, nativeFunction(@"simpleVertex"),
                              nativeFunction(fragment), nil, target.pixelFormat, MTLPixelFormatInvalid, 0,
                              nullptr, blend);
        [e setRenderPipelineState:state];
        [e setCullMode:MTLCullModeNone];
        [e setDepthStencilState:disabledDepth];
        [e setDepthBias:0 slopeScale:0 clamp:0];
        [e setViewport:MTLViewport{0, 0, double(width), double(height), 0, 1}];
        [e setScissorRect:MTLScissorRect{0, 0, width, height}];
        auto vb = [device newBufferWithBytes:mesh.vertices.data()
                                      length:mesh.vertices.size() * sizeof(SimpleVertex)
                                     options:MTLResourceStorageModeShared];
        auto ib = [device newBufferWithBytes:mesh.indices.data()
                                      length:mesh.indices.size() * 2
                                     options:MTLResourceStorageModeShared];
        if (!vb || !ib)
            encodeOutcome(IntegrityOutcome::rejected, IntegrityReason::allocation);
        [e setVertexBuffer:vb offset:0 atIndex:16];
        vertexConstantArena.invalidateLastBinding();
        [e setVertexBytes:mesh.projection.data() length:sizeof(mesh.projection) atIndex:0];
        [e setFragmentTexture:t atIndex:0];
        [e setFragmentTexture:uv atIndex:1];
        [e setFragmentSamplerState:sampler({}, true) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                      indexCount:mesh.indices.size()
                       indexType:MTLIndexTypeUInt16
                     indexBuffer:ib
               indexBufferOffset:0];
        if (integrityEpoch)
            presentLineageFrame.overwrittenTarget();
        if (profileFrame)
            profileDraw(encoderProfile, fragment.UTF8String);
        ++draws;
    }
    void render(const std::vector<SimpleMesh> &meshes, Native::PreviewFramePart part) {
        if (integrityEpoch) {
            if (part.first || !encodeFrameActive)
                presentLineageFrame.begin(integrityEpoch, frames + 1);
            presentLineageFrame.part(part.integrity.proof.epoch, part.integrity.proof.frameId, part.first);
            const auto &source = part.renderWitness;
            const auto &owner = source.owner;
            presentLineageFrame.owner(source.intervalOccurrence, owner.producerTid, owner.context,
                owner.base, owner.device, source.associationKnown(), source.terminalSwapOccurrence);
            if (source.sourceEpoch != part.integrity.proof.epoch ||
                source.sourceFrameId != part.integrity.proof.frameId)
                presentLineageFrame.fail(MetalPresentLineage::identity);
        }
        if (integrityEpoch) {
            if (part.first && frameOpen)
                encodeIntegrity.invalidate(IntegrityReason::partOrder);
            else {
                if (part.first || !encodeFrameActive) {
                    const bool abandoned = encodeFrameActive || commandFrameId != 0;
                    encodeIntegrity.begin(integrityEpoch, frames + 1, part.first);
                    encodeSourceReceipt = {};
                    encodeFrameActive = true;
                    encodeTailSeen = false;
                    if (abandoned)
                        encodeIntegrity.invalidate(IntegrityReason::lateOutcome);
                }
                encodeSourceReceipt.accept(part.integrity, part.first, part.last);
                const auto source = encodeSourceReceipt.snapshot();
                if (source.epoch != integrityEpoch || source.frameId != frames + 1)
                    encodeIntegrity.invalidate(IntegrityReason::identity);
                if (source.reasons & Native::frameIntegrityReason(IntegrityReason::partOrder))
                    encodeIntegrity.invalidate(IntegrityReason::partOrder);
            }
        }
        if (part.first) {
            if (frameOpen)
                throw std::logic_error("Metal frame begun before previous tail");
            timing.cpuWaitMilliseconds = 0;
            timing.drawableWaitMilliseconds = 0;
            ensureCommand();
            endEncoder();
            worldPresented = false;
            profileFrame =
                gpuProfiler->beginFrame(frames + 1, profilingRequested && Native::previewWorldActive() &&
                                                        !Native::guestMenuPointerActive() &&
                                                        !Native::nativeInput().guestMenuAllowsPointer());
            frameSettings = Native::graphicsSettings();
            captureFrame = inspect;
            inspect = false;
            if (captureFrame) {
                inspectedPrograms.clear();
                attachmentTraceValid = false;
                attachmentTraceRows = 0;
                attachmentTraceEncoderBase = queryCounters.renderEncoders;
            }
            if (captureFrame)
                std::fprintf(stderr, "[MetalInspectFrame] begin frame=%llu\n", frames);
            switch (Native::nativeInput().promptSource()) {
            case Native::PromptInputSource::Controller: promptSource = Native::PromptRenderSource::Controller; break;
            case Native::PromptInputSource::PlayStation: promptSource = Native::PromptRenderSource::PlayStation; break;
            case Native::PromptInputSource::KeyboardMouse: promptSource = Native::PromptRenderSource::KeyboardMouse; break;
            }
            auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = target;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
            EncodeWork frameClear(*this);
            [renderEncoder(pass, "clear") endEncoding];
            frameClear.finish();
        }
        for (size_t meshIndex = 0; meshIndex < meshes.size(); ++meshIndex) {
            const auto &mesh = meshes[meshIndex];
            EncodeWork work(*this);
            if (integrityEpoch)
                lineageCommand(mesh);
            if (mesh.displayGamma) {
                if (!gamma || *gamma != *mesh.displayGamma) {
                    auto next = [device newBufferWithBytes:mesh.displayGamma->entries.data()
                                                    length:sizeof(mesh.displayGamma->entries)
                                                   options:MTLResourceStorageModeShared];
                    if (!next)
                        throw failure("Snapshot display gamma", nil);
                    // Prior command buffers retain their immutable LUT. Never
                    // modify shared contents while a GPU frame can still read it.
                    gammaBuffer = next;
                }
                gamma = mesh.displayGamma;
            } else if (mesh.worldQuery) {
                if (!mesh.worldQuery->result)
                    encodeOutcome(IntegrityOutcome::unknown, IntegrityReason::missingInput);
                if (mesh.worldQueryBegin) {
                    if (activeQuery != SIZE_MAX)
                        throw std::logic_error("Nested Metal visibility query");
                    if (!coalesceQueries)
                        endEncoder();
                    else if (encoder && (!encoderVisibility ||
                                         encoderQuerySlots >= coalescedQueryCapacity)) {
                        if (encoderVisibility)
                            ++queryCounters.capacitySplits;
                        endEncoder();
                    }
                    queries.push_back({mesh.worldQuery, {}});
                    activeQuery = queries.size() - 1;
                } else {
                    if (activeQuery == SIZE_MAX || queries[activeQuery].query != mesh.worldQuery)
                        encodeOutcome(IntegrityOutcome::unknown, IntegrityReason::invalidState);
                    if (!coalesceQueries)
                        endEncoder();
                    else if (encoderQueryEnabled) {
                        [encoder setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
                        encoderQueryEnabled = false;
                    }
                    activeQuery = SIZE_MAX;
                }
            } else if (mesh.worldClear) {
                // One event per DISPATCHED guest WorldClear, before either
                // the direct clear or optional deferred-clear preparation.
                // Internal native frame clears/flush replays are not counted.
                if (profileFrame)
                    profilePreClearStores(*mesh.worldClear);
                if (inEncoderStencilCounters.requested && inEncoderStencilClear(*mesh.worldClear)) {
                    // The same dispatched clear ticket completes below. No
                    // synthetic source work or encoder boundary is introduced.
                } else if (inEncoderPartialStencilCounters.requested &&
                           inEncoderPartialStencilClear(*mesh.worldClear)) {
                    // Retain the original partial-clear draw inside this pass.
                } else {
                    // Local intent only: deferred flushes are already accounted
                    // at this dispatch and cannot acquire a new discard proof.
                    PreparedStencilClear stencilClear;
                    if (preclearStencilCounters.requested)
                        stencilClear = preparePreclearStencil(*mesh.worldClear);
                    const auto *next = meshIndex + 1 < meshes.size() ? &meshes[meshIndex + 1] : nullptr;
                    const bool adjacent = adjacentClearCounters.requested && next && next->world &&
                                          !next->displayGamma && !next->worldQuery && !next->worldClear &&
                                          !next->worldResolve && !next->worldPresent;
                    bool paired = false;
                    if (adjacent) {
                        ++adjacentClearCounters.adjacentPairs;
                        PendingClear pending;
                        pending.work = &work;
                        if (prepareAdjacentClear(pending, *mesh.worldClear)) {
                            ++adjacentClearCounters.deferredEvents;
                            pendingClear = &pending;
                            struct ResetPending {
                                Impl &owner;
                                ~ResetPending() { owner.pendingClear = nullptr; }
                            } reset{*this};
                            // Both scopes stay outstanding until actual encoding.
                            // In particular a tail marker cannot certify an intent
                            // whose clear was never consumed or flushed.
                            try {
                                EncodeWork drawWork(*this);
                                try {
                                    if (integrityEpoch)
                                        lineageCommand(*next);
                                    worldCommand(*next->world, part, meshIndex + 1);
                                    flushAdjacentClear(ClearFallback::drawEnd);
                                } catch (...) {
                                    flushAdjacentClear(ClearFallback::drawEnd);
                                    throw;
                                }
                                if (!pending.resolved)
                                    work.mark(IntegrityOutcome::unknown, IntegrityReason::outstanding);
                                drawWork.finish();
                            } catch (...) {
                                // The nested draw scope has now restored this
                                // clear scope. Preserve a genuinely encoded clear
                                // even when the draw throws; its failed ticket
                                // independently keeps the same frame incomplete.
                                if (pending.resolved)
                                    work.finish();
                                throw;
                            }
                            ++meshIndex;
                            paired = true;
                        } else
                            countClearFallback(ClearFallback::ineligible);
                    }
                    if (!paired && !clear(*mesh.worldClear, stencilClear.pass ? &stencilClear : nullptr))
                        encodeOutcome(IntegrityOutcome::safeEmpty);
                }
            } else if (mesh.worldResolve) {
                if (!resolve(*mesh.worldResolve))
                    encodeOutcome(IntegrityOutcome::rejected, IntegrityReason::invalidState);
            } else if (mesh.worldPresent) {
                auto found = resolved.find(mesh.worldPresent->key());
                auto &precision = displayPrecisionCounters;
                precision.lastCapturedPresentFormat = mesh.worldPresent->format;
                precision.lastCapturedPresentObject = mesh.worldPresent->object;
                precision.lastCapturedPresentStorage = mesh.worldPresent->storage;
                precision.lastCapturedPresentKey = mesh.worldPresent->key();
                precision.lastResolvedSourceFormat = found == resolved.end() ? 0u
                    : uint32_t(found->second.texture.pixelFormat);
                precision.lastPresentFrameId = frames + 1;
                precision.lastPresentGammaPresent = bool(gamma);
                precision.lastPresentGammaPiecewise = gamma && gamma->piecewise;
                if (tracePresentFormats && presentFormatTraceRows < 63) {
                    const auto now = std::chrono::steady_clock::now();
                    if (presentFormatTraceRows < 8 || now >= nextPresentFormatTrace) {
                        ++presentFormatTraceRows;
                        pendingPresentFormatTraceFrame = precision.lastPresentFrameId;
                        nextPresentFormatTrace = now + std::chrono::seconds(5);
                        std::fprintf(stderr,
                            "[MetalPresentFormats] phase=worldPresent row=%u frame=%llu object=%08X storage=%08X key=%016llX "
                            "capturedFormat=%u resolvedSourceFormat=%u targetFormat=%u calibratedFormat=%u "
                            "gamma=%u piecewise=%u precision=%s\n",
                            presentFormatTraceRows, precision.lastPresentFrameId,
                            precision.lastCapturedPresentObject, precision.lastCapturedPresentStorage,
                            precision.lastCapturedPresentKey, precision.lastCapturedPresentFormat,
                            precision.lastResolvedSourceFormat, unsigned(target.pixelFormat),
                            unsigned(calibrated.pixelFormat), unsigned(bool(gamma)),
                            unsigned(gamma && gamma->piecewise),
                            displayPrecision == MetalDisplayPrecision::Original10 ? "original10" : "compatibility8");
                    }
                }
                if (found == resolved.end())
                    reject("present frontbuffer was not resolved", IntegrityReason::missingInput);
                else {
                    bool copied = false;
                    if (!copyWorldPresent(found->second.texture, integrityEpoch ? &copied : nullptr))
                        encodeOutcome(IntegrityOutcome::rejected, IntegrityReason::invalidState);
                    if (integrityEpoch) {
                        lineageWrite(presentLineageTarget);
                        const auto &resource = found->second.lineageResource;
                        const auto &present = *mesh.worldPresent;
                        const auto expectedFormat = present.format == 54 ? 90u : present.format == 6 ? 70u :
                            present.format == 26 ? 110u : present.format == 23 ? 55u : 0u;
                        const bool fullCopy = copied && resource.width == presentLineageTarget.width &&
                            resource.height == presentLineageTarget.height &&
                            uint64_t(present.width) * scale == resource.width &&
                            uint64_t(present.height) * scale == resource.height &&
                            present.faces == 1 && present.mipLevels == 1 && !present.firstMip &&
                            expectedFormat == resource.format;
                        presentLineageFrame.present(found->second.lineageStamp, resource,
                            presentLineageTarget, fullCopy, mesh.worldPresent->object,
                            mesh.worldPresent->storage, mesh.worldPresent->format);
                    }
                    worldPresented = true;
                }
            } else if (mesh.world) {
                worldCommand(*mesh.world, part, meshIndex);
            } else
                simple(mesh);
            work.finish();
        }
        // Defensive fail-closed boundary; the local-pair path must already
        // have consumed/flushed its descriptor before any packet can return.
        if (pendingClear) {
            encodeIntegrity.invalidate(IntegrityReason::outstanding);
            flushAdjacentClear();
        }
        frameOpen = !part.last;
        if (part.last) {
            if (integrityEpoch)
                presentLineageFrame.terminal(part.renderWitness.frontbuffer, part.renderWitness.complete());
            if (integrityEpoch)
                encodeTailSeen = true;
            ++frames;
            commandFrameId = frames;
            Native::recordPreviewRender(meshes.size());
        }
    }
    bool nativeDisplayOneToOne(id<MTLTexture> output) {
        auto &info = nativeDisplayMrtCounters;
        info.lastLayoutOneToOne = false;
        info.drawableWidth = uint32_t(output.width);
        info.drawableHeight = uint32_t(output.height);
        NSView *view = presentationView;
        if (!view || view.layer != presentationContainer || layer.superlayer != presentationContainer ||
            [view isHiddenOrHasHiddenAncestor] || view.inLiveResize || view.boundsRotation != 0 ||
            view.frameRotation != 0 || layer.hidden ||
            presentationContainer.hidden || layer.animationKeys.count ||
            presentationContainer.animationKeys.count || !CATransform3DIsIdentity(layer.transform) ||
            !CATransform3DIsIdentity(layer.sublayerTransform) ||
            !CATransform3DIsIdentity(presentationContainer.transform) ||
            !CATransform3DIsIdentity(presentationContainer.sublayerTransform) || layer.mask ||
            layer.cornerRadius != 0 || layer.wantsExtendedDynamicRangeContent)
            return false;
        const auto bounds = view.bounds;
        const auto backing = [view convertSizeToBacking:bounds.size];
        const auto child = [view convertSizeToBacking:NSSizeFromCGSize(layer.bounds.size)];
        const auto viewOrigin = [view convertPointToBacking:bounds.origin];
        const auto childRect = [view convertRectToBacking:NSRectFromCGRect(layer.frame)];
        const auto fit = Metal::presentationLayout(width, height,
            {bounds.origin.x, bounds.origin.y, bounds.size.width, bounds.size.height},
            backing.width, backing.height, view.isFlipped);
        info.viewBackingWidth = backing.width;
        info.viewBackingHeight = backing.height;
        info.childBackingWidth = child.width;
        info.childBackingHeight = child.height;
        info.childBackingX = childRect.origin.x - viewOrigin.x;
        info.childBackingY = childRect.origin.y - viewOrigin.y;
        const auto same = [](double x, double y) {
            return std::isfinite(x) && std::isfinite(y) && std::abs(x - y) <= 1e-6;
        };
        if (!fit.visible || bounds.size.width <= 0 || bounds.size.height <= 0 ||
            !same(child.width, width) || !same(child.height, height) ||
            !same(childRect.size.width, width) || !same(childRect.size.height, height) ||
            !same(info.childBackingX, std::round(info.childBackingX)) ||
            !same(info.childBackingY, std::round(info.childBackingY)) ||
            !same(layer.bounds.origin.x, 0) || !same(layer.bounds.origin.y, 0) ||
            !same(layer.frame.origin.x, fit.frame.x) ||
            !same(layer.frame.origin.y, fit.frame.y) ||
            !same(layer.frame.size.width, fit.frame.width) ||
            !same(layer.frame.size.height, fit.frame.height) ||
            !CGRectEqualToRect(presentationContainer.bounds, NSRectToCGRect(bounds)) ||
            !same(layer.contentsScale, backing.width / bounds.size.width) ||
            !same(layer.contentsScale, backing.height / bounds.size.height) ||
            !same(layer.drawableSize.width, width) || !same(layer.drawableSize.height, height))
            return false;
        CALayer *visible = layer.presentationLayer;
        CALayer *containerVisible = presentationContainer.presentationLayer;
        if ((visible && (!CGRectEqualToRect(visible.frame, layer.frame) ||
                         !CGRectEqualToRect(visible.bounds, layer.bounds) ||
                         !CATransform3DIsIdentity(visible.transform))) ||
            (containerVisible && (!CGRectEqualToRect(containerVisible.bounds, presentationContainer.bounds) ||
                                  !CATransform3DIsIdentity(containerVisible.transform))))
            return false;
        info.lastLayoutOneToOne = true;
        return true;
    }
    bool original10DisplayRenderExtentsMatch(id<MTLTexture> output) {
        auto &info = original10DisplayMrtCounters;
        // Both paths rasterize and read integer texels in native texture space.
        // Cocoa fitting happens later, identically, to the same BGRA drawable;
        // its point/backing geometry cannot change equality of those pixels.
        info.lastRenderExtentsMatch = target && calibrated && output && width && height &&
            info.sourceWidth == width && info.sourceHeight == height &&
            info.calibratedWidth == width && info.calibratedHeight == height &&
            info.drawableWidth == width && info.drawableHeight == height;
        // Optional actual backing observations, never eligibility conditions.
        if (NSView *view = presentationView) {
            const auto bounds = view.bounds;
            const auto backing = [view convertSizeToBacking:bounds.size];
            const auto child = [view convertSizeToBacking:NSSizeFromCGSize(layer.bounds.size)];
            const auto viewOrigin = [view convertPointToBacking:bounds.origin];
            const auto childRect = [view convertRectToBacking:NSRectFromCGRect(layer.frame)];
            info.viewBackingWidth = backing.width;
            info.viewBackingHeight = backing.height;
            info.childBackingWidth = child.width;
            info.childBackingHeight = child.height;
            info.childBackingX = childRect.origin.x - viewOrigin.x;
            info.childBackingY = childRect.origin.y - viewOrigin.y;
        }
        return info.lastRenderExtentsMatch;
    }

    bool encodeNativeDisplayMrt(id<MTLTexture> output) {
        auto &info = nativeDisplayMrtCounters;
        info.lastLayoutOneToOne = false;
        info.drawableWidth = uint32_t(output.width);
        info.drawableHeight = uint32_t(output.height);
        const auto fallback = [&](uint64_t &reason) {
            ++reason;
            encodeOutcome(IntegrityOutcome::fallback);
            return false;
        };
        if (frameSettings.antialiasing != Native::AntialiasingMode::Off ||
            frameSettings.brightnessPercent != 100)
            return fallback(info.settingsFallbacks);
        if (!gamma || !gammaBuffer || gammaBuffer.length != sizeof(Native::DisplayGamma::entries))
            return fallback(info.gammaFallbacks);
        if (activeQuery != SIZE_MAX || pendingClear)
            return fallback(info.queryFallbacks);
        // The existing MRT proof covers only the compatibility RGBA8 path.
        // Original10 retains the full original two-pass calibration chain.
        if (displayPrecision != MetalDisplayPrecision::Compatibility8)
            return fallback(info.textureFallbacks);
        const auto validTexture = [&](id<MTLTexture> t, MTLPixelFormat format) {
            return t && t.pixelFormat == format && t.width == width && t.height == height &&
                   t.textureType == MTLTextureType2D && t.arrayLength == 1 &&
                   t.mipmapLevelCount == 1 && t.sampleCount == 1;
        };
        if (!validTexture(target, MTLPixelFormatRGBA8Unorm) ||
            !validTexture(calibrated, MTLPixelFormatRGBA8Unorm) ||
            !validTexture(output, MTLPixelFormatBGRA8Unorm) || target == calibrated ||
            target == output || calibrated == output)
            return fallback(info.textureFallbacks);
        if (!nativeDisplayOneToOne(output))
            return fallback(info.layoutFallbacks);
        ++info.eligible;
        if (!nativeDisplayMrtPipeline && !nativeDisplayMrtPipelineFailed) {
            auto descriptor = [MTLRenderPipelineDescriptor new];
            descriptor.vertexFunction = [nativeLibrary newFunctionWithName:@"screenVertex"];
            descriptor.fragmentFunction = [nativeLibrary newFunctionWithName:@"nativeDisplayMrtFragment"];
            descriptor.rasterSampleCount = 1;
            descriptor.alphaToCoverageEnabled = NO;
            for (unsigned slot = 0; slot != 2; ++slot) {
                descriptor.colorAttachments[slot].pixelFormat =
                    slot ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatRGBA8Unorm;
                descriptor.colorAttachments[slot].blendingEnabled = NO;
                descriptor.colorAttachments[slot].writeMask = MTLColorWriteMaskAll;
            }
            NSError *error = nil;
            if (descriptor && descriptor.vertexFunction && descriptor.fragmentFunction)
                nativeDisplayMrtPipeline = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
            if (!nativeDisplayMrtPipeline) {
                nativeDisplayMrtPipelineFailed = true;
                std::fprintf(stderr, "[MetalNativeDisplayMrt] pipelineFallback=%s\n",
                             error ? error.localizedDescription.UTF8String : "missing pipeline input");
            }
        }
        if (!nativeDisplayMrtPipeline)
            return fallback(info.pipelineFallbacks);
        // Resolve every fallible input before any candidate encoder exists.
        auto displaySampler = sampler({}, true);
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        if (!pass)
            return fallback(info.pipelineFallbacks);
        pass.colorAttachments[0].texture = calibrated;
        pass.colorAttachments[1].texture = output;
        for (unsigned slot = 0; slot != 2; ++slot) {
            pass.colorAttachments[slot].loadAction =
                !slot && calibrationDontCare ? MTLLoadActionDontCare : MTLLoadActionLoad;
            pass.colorAttachments[slot].storeAction = MTLStoreActionStore;
        }
        endEncoder();
        ensureCommand();
        size_t profile = MetalGpuProfiler::invalidPass;
        auto e = renderEncoder(pass, "display-native-mrt", &profile);
        if (!e)
            throw failure("Create native display MRT encoder", nil);
        [e setRenderPipelineState:nativeDisplayMrtPipeline];
        [e setDepthStencilState:disabledDepth];
        [e setCullMode:MTLCullModeNone];
        [e setViewport:MTLViewport{0, 0, double(width), double(height), 0, 1}];
        [e setScissorRect:MTLScissorRect{0, 0, width, height}];
        const std::array<uint32_t, 4> values{1, uint32_t(gamma->piecewise), std::bit_cast<uint32_t>(1.0f), 0};
        [e setFragmentBytes:values.data() length:sizeof(values) atIndex:0];
        [e setFragmentBuffer:gammaBuffer offset:0 atIndex:1];
        [e setFragmentTexture:target atIndex:0];
        [e setFragmentSamplerState:displaySampler atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        profileDraw(profile, "display-native-mrt");
        [e endEncoding];
        invalidateBindings();
        ++calibrationPasses;
        calibrationDontCarePasses += calibrationDontCare;
        calibrationFrameId = frames;
        calibrationInitialized = true;
        ++info.applied;
        ++info.nativePasses;
        info.lastFrameId = frames;
        return true;
    }
    bool original10DisplayTexturesEligible(id<MTLTexture> source, id<MTLTexture> intermediate,
                                          id<MTLTexture> output) const {
        const auto validTexture = [&](id<MTLTexture> t, MTLPixelFormat format, bool owned) {
            // Independent renderer inputs cannot alias the drawable's IOSurface.
            return t && t.device == device && t.pixelFormat == format &&
                   t.width == width && t.height == height && t.depth == 1 &&
                   t.textureType == MTLTextureType2D && t.arrayLength == 1 &&
                   t.mipmapLevelCount == 1 && t.sampleCount == 1 &&
                   !t.parentTexture && !t.buffer && !t.heap && !t.isSparse &&
                   !t.remoteStorageTexture && t.storageMode != MTLStorageModeMemoryless &&
                   (!owned || (!t.iosurface && !t.shareable && !t.framebufferOnly));
        };
        return validTexture(source, MTLPixelFormatRGB10A2Unorm, true) &&
               validTexture(intermediate, MTLPixelFormatRGB10A2Unorm, true) &&
               validTexture(output, MTLPixelFormatBGRA8Unorm, false) &&
               source != intermediate && source != output && intermediate != output;
    }
    bool encodeOriginal10DisplayMrt(id<MTLTexture> output) {
        auto &info = original10DisplayMrtCounters;
        ++info.calls;
        info.lastRenderExtentsMatch = false;
        info.sourceWidth = uint32_t(target.width);
        info.sourceHeight = uint32_t(target.height);
        info.calibratedWidth = uint32_t(calibrated.width);
        info.calibratedHeight = uint32_t(calibrated.height);
        info.drawableWidth = uint32_t(output.width);
        info.drawableHeight = uint32_t(output.height);
        info.viewBackingWidth = info.viewBackingHeight = 0;
        info.childBackingWidth = info.childBackingHeight = 0;
        info.childBackingX = info.childBackingY = 0;
        const auto fallback = [&](uint64_t &reason) {
            ++reason;
            ++info.fallbacks;
            // A dispatch miss performs the unchanged original chain and
            // does not alter its semantic completeness accounting.
            return false;
        };
        if (displayPrecision != MetalDisplayPrecision::Original10)
            return fallback(info.precisionFallbacks);
        if (!info.deviceSupported)
            return fallback(info.deviceFallbacks);
        if (frameSettings.antialiasing != Native::AntialiasingMode::Off ||
            frameSettings.brightnessPercent != 100 || calibrationDontCare ||
            displayFetchCounters.requested || nativeDisplayMrtCounters.requested)
            return fallback(info.settingsFallbacks);
        if (!gamma || !gammaBuffer || gammaBuffer.length != sizeof(Native::DisplayGamma::entries))
            return fallback(info.gammaFallbacks);
        if (activeQuery != SIZE_MAX || pendingClear)
            return fallback(info.queryFallbacks);
        if (!original10DisplayTexturesEligible(target, calibrated, output))
            return fallback(info.textureFallbacks);
        if (!original10DisplayRenderExtentsMatch(output))
            return fallback(info.layoutFallbacks);
        ++info.eligible;
        if (!original10DisplayMrtPipeline && !original10DisplayMrtPipelineFailed) {
            auto options = [MTLCompileOptions new];
            options.fastMathEnabled = NO;
            options.preserveInvariance = YES;
            auto source = [[NSString stringWithUTF8String:nativeShaders]
                stringByAppendingString:[NSString stringWithUTF8String:original10DisplayMrtShaders]];
            NSError *error = nil;
            id<MTLLibrary> library = source && options
                ? [device newLibraryWithSource:source options:options error:&error] : nil;
            auto vertex = [library newFunctionWithName:@"screenVertex"];
            auto fragment = [library newFunctionWithName:@"original10DisplayMrtFragment"];
            if (library && vertex && fragment) {
                auto descriptor = [MTLRenderPipelineDescriptor new];
                descriptor.vertexFunction = vertex;
                descriptor.fragmentFunction = fragment;
                descriptor.rasterSampleCount = 1;
                descriptor.alphaToCoverageEnabled = NO;
                for (unsigned slot = 0; slot != 2; ++slot) {
                    auto attachment = descriptor.colorAttachments[slot];
                    attachment.pixelFormat = slot ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatRGB10A2Unorm;
                    attachment.blendingEnabled = NO;
                    attachment.writeMask = MTLColorWriteMaskAll;
                }
                if (descriptor)
                    original10DisplayMrtPipeline = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
            }
            if (!original10DisplayMrtPipeline) {
                original10DisplayMrtPipelineFailed = true;
                const char *description = error.localizedDescription.UTF8String;
                std::fprintf(stderr, "[MetalOriginal10DisplayMrt] pipelineFallback=%s\n",
                             description ? description : "missing pipeline input");
            }
        }
        if (!original10DisplayMrtPipeline)
            return fallback(info.pipelineFallbacks);
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        if (!pass || !disabledDepth)
            return fallback(info.pipelineFallbacks);
        pass.colorAttachments[0].texture = calibrated;
        pass.colorAttachments[1].texture = output;
        for (unsigned slot = 0; slot != 2; ++slot) {
            pass.colorAttachments[slot].loadAction = MTLLoadActionLoad;
            pass.colorAttachments[slot].storeAction = MTLStoreActionStore;
        }
        // Every fallible candidate input is ready before the first GPU work.
        endEncoder();
        ensureCommand();
        size_t profile = MetalGpuProfiler::invalidPass;
        auto e = renderEncoder(pass, "display-original10-mrt", &profile);
        if (!e)
            throw failure("Create Original10 display MRT encoder", nil);
        [e setRenderPipelineState:original10DisplayMrtPipeline];
        [e setDepthStencilState:disabledDepth];
        [e setCullMode:MTLCullModeNone];
        [e setViewport:MTLViewport{0, 0, double(width), double(height), 0, 1}];
        [e setScissorRect:MTLScissorRect{0, 0, width, height}];
        const std::array<uint32_t, 4> values{1, uint32_t(gamma->piecewise), std::bit_cast<uint32_t>(1.0f), 0};
        [e setFragmentBytes:values.data() length:sizeof(values) atIndex:0];
        [e setFragmentBuffer:gammaBuffer offset:0 atIndex:1];
        [e setFragmentTexture:target atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        profileDraw(profile, "display-original10-mrt");
        [e endEncoding];
        invalidateBindings();
        ++calibrationPasses;
        calibrationFrameId = frames;
        calibrationInitialized = true;
        ++nativeDisplayMrtCounters.nativePasses;
        ++info.applied;
        ++info.nativePasses;
        ++info.nativeDraws;
        info.lastAppliedFrameId = frames;
        return true;
    }
    bool encodeNativeDisplayFetch(id<MTLTexture> output) {
        auto &info = displayFetchCounters;
        ++info.calls;
        const auto fallback = [&](uint64_t &reason) {
            ++reason;
            ++info.fallbacks;
            // An optimization dispatch miss leaves the original rendering
            // and its semantic completeness accounting unchanged.
            return false;
        };
        if (displayPrecision != MetalDisplayPrecision::Original10)
            return fallback(info.precisionFallbacks);
        if (!displayFetchSupported)
            return fallback(info.deviceFallbacks);
        if (frameSettings.antialiasing != Native::AntialiasingMode::Off ||
            frameSettings.brightnessPercent != 100 || calibrationDontCare)
            return fallback(info.settingsFallbacks);
        if (!gamma || !gammaBuffer || gammaBuffer.length != sizeof(Native::DisplayGamma::entries))
            return fallback(info.gammaFallbacks);
        if (activeQuery != SIZE_MAX || pendingClear)
            return fallback(info.queryFallbacks);
        const auto validTexture = [&](id<MTLTexture> t, MTLPixelFormat format, bool owned) {
            // The output can be a CAMetalDrawable's IOSurface. Inputs are the
            // renderer's independent, persistent resources, never external views.
            return t && t.device == device && t.pixelFormat == format &&
                   t.width == width && t.height == height && t.depth == 1 &&
                   t.textureType == MTLTextureType2D && t.arrayLength == 1 &&
                   t.mipmapLevelCount == 1 && t.sampleCount == 1 &&
                   !t.parentTexture && !t.buffer && !t.heap && !t.isSparse &&
                   !t.remoteStorageTexture && t.storageMode != MTLStorageModeMemoryless &&
                   (!owned || (!t.iosurface && !t.shareable));
        };
        if (!validTexture(target, MTLPixelFormatRGB10A2Unorm, true) ||
            !validTexture(calibrated, MTLPixelFormatRGB10A2Unorm, true) ||
            !validTexture(output, MTLPixelFormatBGRA8Unorm, false) ||
            target == calibrated || target == output || calibrated == output)
            return fallback(info.textureFallbacks);
        ++info.eligible;
        if ((!displayFetchCalibrationPipeline || !displayFetchOutputPipeline) && !displayFetchPipelineFailed) {
            // Both PSOs and all function inputs must exist before candidate
            // encoding. Keep original nativeLibrary compilation/source intact.
            auto options = [MTLCompileOptions new];
            options.fastMathEnabled = NO;
            options.preserveInvariance = YES;
            auto source = [[NSString stringWithUTF8String:nativeShaders]
                stringByAppendingString:[NSString stringWithUTF8String:displayFetchShaders]];
            NSError *error = nil;
            id<MTLLibrary> library = source && options
                ? [device newLibraryWithSource:source options:options error:&error] : nil;
            auto vertex = [nativeLibrary newFunctionWithName:@"screenVertex"];
            auto calibration = [nativeLibrary newFunctionWithName:@"displayTexelFragment"];
            auto fetch = [library newFunctionWithName:@"nativeDisplayFetchFragment"];
            id<MTLRenderPipelineState> states[2] = {nil, nil};
            if (library && vertex && calibration && fetch) {
                for (unsigned draw = 0; draw != 2; ++draw) {
                    auto descriptor = [MTLRenderPipelineDescriptor new];
                    descriptor.vertexFunction = vertex;
                    descriptor.fragmentFunction = draw ? fetch : calibration;
                    descriptor.rasterSampleCount = 1;
                    descriptor.alphaToCoverageEnabled = NO;
                    for (unsigned slot = 0; slot != 2; ++slot) {
                        auto attachment = descriptor.colorAttachments[slot];
                        attachment.pixelFormat = slot ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatRGB10A2Unorm;
                        attachment.blendingEnabled = NO;
                        attachment.writeMask = slot == draw ? MTLColorWriteMaskAll : MTLColorWriteMaskNone;
                    }
                    if (descriptor)
                        states[draw] = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
                    if (!states[draw])
                        break;
                }
            }
            if (states[0] && states[1]) {
                displayFetchCalibrationPipeline = states[0];
                displayFetchOutputPipeline = states[1];
            } else {
                displayFetchPipelineFailed = true;
                const char *description = error.localizedDescription.UTF8String;
                std::fprintf(stderr, "[MetalDisplayFetch] pipelineFallback=%s\n",
                             description ? description : "missing pipeline input");
            }
        }
        if (!displayFetchCalibrationPipeline || !displayFetchOutputPipeline)
            return fallback(info.pipelineFallbacks);
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        if (!pass || !disabledDepth)
            return fallback(info.pipelineFallbacks);
        pass.colorAttachments[0].texture = calibrated;
        pass.colorAttachments[1].texture = output;
        for (unsigned slot = 0; slot != 2; ++slot) {
            pass.colorAttachments[slot].loadAction = MTLLoadActionLoad;
            // Preserve the calibrated RGB10 resource for public readback and
            // subsequent commands; the hardware storage boundary is essential.
            pass.colorAttachments[slot].storeAction = MTLStoreActionStore;
        }
        endEncoder();
        ensureCommand();
        size_t profile = MetalGpuProfiler::invalidPass;
        auto e = renderEncoder(pass, "display-native-fetch", &profile);
        if (!e)
            throw failure("Create native display fetch encoder", nil);
        [e setDepthStencilState:disabledDepth];
        [e setCullMode:MTLCullModeNone];
        [e setViewport:MTLViewport{0, 0, double(width), double(height), 0, 1}];
        [e setScissorRect:MTLScissorRect{0, 0, width, height}];
        [e setRenderPipelineState:displayFetchCalibrationPipeline];
        const std::array<uint32_t, 4> calibrationValues{1, uint32_t(gamma->piecewise),
                                                     std::bit_cast<uint32_t>(1.0f), 0};
        [e setFragmentBytes:calibrationValues.data() length:sizeof(calibrationValues) atIndex:0];
        [e setFragmentBuffer:gammaBuffer offset:0 atIndex:1];
        [e setFragmentTexture:target atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        profileDraw(profile, "display-calibration-texel");
        ++info.nativeDraws;
        [e setRenderPipelineState:displayFetchOutputPipeline];
        const std::array<uint32_t, 4> displayValues{0, 0, std::bit_cast<uint32_t>(1.0f), 0};
        [e setFragmentBytes:displayValues.data() length:sizeof(displayValues) atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        profileDraw(profile, "display-native-fetch");
        ++info.nativeDraws;
        [e endEncoding];
        invalidateBindings();
        ++calibrationPasses;
        calibrationFrameId = frames;
        calibrationInitialized = true;
        ++nativeDisplayMrtCounters.nativePasses;
        ++info.nativePasses;
        ++info.applied;
        info.lastAppliedFrameId = frames;
        return true;
    }
    void observeEncodedDisplayPrecision() {
        auto &precision = displayPrecisionCounters;
        precision.lastEncodedDisplayFrameId = frames;
        precision.lastEncodedDisplayGammaPresent = bool(gamma);
        precision.lastEncodedDisplayGammaPiecewise = gamma && gamma->piecewise;
        const bool samePresent = frames && precision.lastPresentFrameId == frames;
        precision.lastEncodedPresentKey = samePresent ? precision.lastCapturedPresentKey : 0;
        precision.lastEncodedCapturedPresentFormat = samePresent ? precision.lastCapturedPresentFormat : 0;
        precision.lastEncodedSourceFormat = samePresent ? precision.lastResolvedSourceFormat : 0;
        if (tracePresentFormats && presentFormatTraceRows < 64 && samePresent &&
            pendingPresentFormatTraceFrame == frames) {
            ++presentFormatTraceRows;
            pendingPresentFormatTraceFrame = 0;
            std::fprintf(stderr,
                "[MetalPresentFormats] phase=encodedDisplay row=%u frame=%llu key=%016llX "
                "capturedFormat=%u resolvedSourceFormat=%u targetFormat=%u calibratedFormat=%u "
                "gamma=%u piecewise=%u precision=%s\n",
                presentFormatTraceRows, frames, precision.lastEncodedPresentKey,
                precision.lastEncodedCapturedPresentFormat, precision.lastEncodedSourceFormat,
                unsigned(target.pixelFormat), unsigned(calibrated.pixelFormat),
                unsigned(precision.lastEncodedDisplayGammaPresent),
                unsigned(precision.lastEncodedDisplayGammaPiecewise),
                displayPrecision == MetalDisplayPrecision::Original10 ? "original10" : "compatibility8");
        }
    }
    void encodeNativeDisplay(id<MTLTexture> output) {
        ++nativeDisplayMrtCounters.calls;
        if (original10DisplayMrtCounters.requested && encodeOriginal10DisplayMrt(output)) {
            observeEncodedDisplayPrecision();
            return;
        }
        if (displayFetchCounters.requested && encodeNativeDisplayFetch(output)) {
            if (original10DisplayMrtCounters.requested) {
                ++original10DisplayMrtCounters.nativePasses;
                original10DisplayMrtCounters.nativeDraws += 2;
            }
            observeEncodedDisplayPrecision();
            return;
        }
        if (nativeDisplayMrtCounters.requested && encodeNativeDisplayMrt(output)) {
            if (original10DisplayMrtCounters.requested) {
                ++original10DisplayMrtCounters.nativePasses;
                ++original10DisplayMrtCounters.nativeDraws;
            }
            if (displayFetchCounters.requested) {
                ++displayFetchCounters.nativePasses;
                ++displayFetchCounters.nativeDraws;
            }
            observeEncodedDisplayPrecision();
            return;
        }
        struct Display {
            uint32_t gamma, piecewise;
            float gain;
            uint32_t padding;
        };
        id<MTLTexture> source = target;
        // The console display LUT transforms source texels before scaling and
        // post AA. Keep its quantization independent of drawable dimensions.
        if (gamma) {
            // This native pass writes all RGBA channels over the whole
            // independent intermediate, with no blend/depth/discard. Preserve
            // its mode's quantization; discard only old contents at
            // creation of a new encoder, never split a reusable encoder.
            bool discarded = false;
            auto e = begin(calibrated, nil, "display-calibration",
                           calibrationDontCare ? MTLLoadActionDontCare : MTLLoadActionLoad, &discarded);
            const bool exactTexels = displayPrecision == MetalDisplayPrecision::Original10;
            auto state = pipeline(exactTexels ? "display-calibration-texel" : "display-calibration",
                                  nativeFunction(@"screenVertex"),
                                  nativeFunction(exactTexels ? @"displayTexelFragment" : @"displayFragment"), nil,
                                  calibrated.pixelFormat,
                                  MTLPixelFormatInvalid);
            [e setRenderPipelineState:state];
            [e setViewport:MTLViewport{0, 0, double(width), double(height), 0, 1}];
            [e setScissorRect:MTLScissorRect{0, 0, width, height}];
            const Display values{1, uint32_t(gamma->piecewise), 1, 0};
            [e setFragmentBytes:&values length:sizeof(values) atIndex:0];
            [e setFragmentBuffer:gammaBuffer offset:0 atIndex:1];
            [e setFragmentTexture:target atIndex:0];
            if (!exactTexels)
                [e setFragmentSamplerState:sampler({}, true) atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            ++calibrationPasses;
            ++nativeDisplayMrtCounters.nativePasses;
            if (original10DisplayMrtCounters.requested) {
                ++original10DisplayMrtCounters.nativePasses;
                ++original10DisplayMrtCounters.nativeDraws;
            }
            if (displayFetchCounters.requested) {
                ++displayFetchCounters.nativePasses;
                ++displayFetchCounters.nativeDraws;
            }
            calibrationDontCarePasses += discarded;
            calibrationFrameId = frames;
            calibrationInitialized = true;
            profileDraw(encoderProfile, "display");
            endEncoder();
            source = calibrated;
        }
        const auto aa = frameSettings.antialiasing;
        const bool fxaa = aa != Native::AntialiasingMode::Off;
        if (aa != Native::AntialiasingMode::Off && aa != Native::AntialiasingMode::FXAA) {
            encodeOutcome(IntegrityOutcome::unknown, IntegrityReason::nonEquivalentFallback);
            static bool reported = false;
            if (!reported) {
                reported = true;
                std::fprintf(stderr, "[MetalSettings] SMAA and MSAA are not implemented; applying FXAA for "
                                     "the requested AA mode.\n");
            }
        }
        auto e = begin(output, nil, "display-present");
        const bool exactTexels = !fxaa && displayPrecision == MetalDisplayPrecision::Original10 &&
                                 source.width == output.width && source.height == output.height;
        auto state = pipeline(fxaa ? "display-fxaa" : exactTexels ? "display-native-texel" : "display",
                              nativeFunction(@"screenVertex"),
                              nativeFunction(fxaa ? @"fxaaFragment" : exactTexels ? @"displayTexelFragment"
                                                                                : @"displayFragment"), nil,
                              output.pixelFormat, MTLPixelFormatInvalid);
        [e setRenderPipelineState:state];
        [e setViewport:MTLViewport{0, 0, double(output.width), double(output.height), 0,
                                   1}];
        [e setScissorRect:MTLScissorRect{0, 0, output.width, output.height}];
        [e setFragmentTexture:source atIndex:0];
        if (!exactTexels)
            [e setFragmentSamplerState:sampler({}, true) atIndex:0];
        const Display values{0, 0, float(frameSettings.brightnessPercent) / 100.0f, 0};
        [e setFragmentBytes:&values length:sizeof(values) atIndex:0];
        [e setFragmentBuffer:gammaBuffer offset:0 atIndex:1];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        profileDraw(encoderProfile, "display");
        endEncoder();
        ++nativeDisplayMrtCounters.nativePasses;
        if (original10DisplayMrtCounters.requested) {
            ++original10DisplayMrtCounters.nativePasses;
            ++original10DisplayMrtCounters.nativeDraws;
        }
        if (displayFetchCounters.requested) {
            ++displayFetchCounters.nativePasses;
            ++displayFetchCounters.nativeDraws;
        }
        observeEncodedDisplayPrecision();
    }
    void present() {
        if (frameOpen)
            throw std::logic_error("Cannot present a partial Metal frame");
        EncodeWork display(*this);
        if (!gammaBuffer)
            encodeOutcome(IntegrityOutcome::rejected, IntegrityReason::allocation);
        endEncoder();
        ensureCommand();
        layer.displaySyncEnabled = frameSettings.verticalSync;
        const auto drawableStart = std::chrono::steady_clock::now();
        id<CAMetalDrawable> drawable = [layer nextDrawable];
        timing.drawableWaitMilliseconds =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - drawableStart)
                .count();
        if (!drawable) {
            encodeOutcome(IntegrityOutcome::rejected, IntegrityReason::missingInput);
            display.finish();
            submit(false);
            return;
        }
        encodeNativeDisplay(drawable.texture);
        [command presentDrawable:drawable];
        display.finish();
        submit(false);
        if (captureFrame)
            std::fprintf(stderr, "[MetalInspectFrame] end frame=%llu attachmentRows=%zu attachmentLimit=%zu\n",
                         frames, attachmentTraceRows, attachmentTraceLimit);
        captureFrame = false;
    }
};
MetalInEncoderStencilTestAccess::Snapshot MetalInEncoderStencilTestAccess::snapshot(
    const EnginePreviewMetal &renderer) {
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    MetalUniformActivity::Detail::ObservationGuard preserve;
#endif
    const auto &i = *renderer.impl_;
    return {uint64_t(reinterpret_cast<uintptr_t>((__bridge void *)i.command)),
            uint64_t(reinterpret_cast<uintptr_t>((__bridge void *)i.encoder)),
            i.encoderGeneration, i.queryCounters.renderEncoders, i.submitted.size(),
            i.encodedColor ? i.encodedColor.gpuResourceID._impl : 0,
            i.encodedDepth ? i.encodedDepth.gpuResourceID._impl : 0,
            uint32_t(i.encodedColor.width), uint32_t(i.encodedColor.height),
            uint32_t(i.encodedDepth.width), uint32_t(i.encodedDepth.height),
            i.activeQuery != SIZE_MAX, i.encoderVisibility != nil};
}
void MetalInEncoderStencilTestAccess::forcePreflightMiss(EnginePreviewMetal &renderer) {
    auto &i = *renderer.impl_;
    if (!i.inEncoderStencilCounters.requested || i.command || i.encoder || !i.submitted.empty() ||
        i.frames || i.inEncoderStencilCounters.calls)
        throw std::logic_error("In-encoder stencil preflight control must precede all work");
    i.inEncoderStencilPreflightMiss = true;
}
void MetalInEncoderPartialStencilTestAccess::forcePreflightMiss(EnginePreviewMetal &renderer) {
    auto &i = *renderer.impl_;
    if (!i.inEncoderPartialStencilCounters.requested || i.command || i.encoder || !i.submitted.empty() ||
        i.frames || i.inEncoderPartialStencilCounters.calls)
        throw std::logic_error("Partial stencil preflight control must precede all work");
    i.inEncoderPartialStencilPreflightMiss = true;
}
void MetalPreclearStencilTestAccess::configure(EnginePreviewMetal &renderer, bool deferredAllStore,
                                               bool failAfterDeferredBegin) {
    auto &i = *renderer.impl_;
    EnginePreviewMetal::Impl::StencilExceptionGuard stencilGuard(i);
    if (!i.preclearStencilCounters.requested || i.command || i.encoder || !i.submitted.empty() ||
        i.frames || i.frameOpen || i.deferredStencilOwner)
        throw std::logic_error("Preclear stencil test configuration requires a requested, unused renderer");
    i.preclearAllStore = deferredAllStore;
    i.preclearFailAfterBegin = failAfterDeferredBegin;
}
void MetalPreclearStencilTestAccess::configureFault(EnginePreviewMetal &renderer, Fault fault) {
    auto &i = *renderer.impl_;
    EnginePreviewMetal::Impl::StencilExceptionGuard stencilGuard(i);
    if (!i.preclearStencilCounters.requested || i.command || i.encoder || !i.submitted.empty() ||
        i.frames || i.frameOpen || i.deferredStencilOwner)
        throw std::logic_error("Preclear nil-dependency configuration requires an unused requested renderer");
    i.preclearFault = fault;
}
MetalPreclearStencilTestAccess::Capture MetalPreclearStencilTestAccess::capture(
    EnginePreviewMetal &renderer, uint64_t colorSurfaceKey, uint64_t depthSurfaceKey) {
    auto &i = *renderer.impl_;
    EnginePreviewMetal::Impl::StencilExceptionGuard stencilGuard(i);
    if (i.frameOpen)
        throw std::logic_error("Cannot capture preclear surfaces during a partial frame");
    const auto color = i.surfaces.find(colorSurfaceKey), depth = i.surfaces.find(depthSurfaceKey);
    if (color == i.surfaces.end() || depth == i.surfaces.end() || color->second.depth ||
        !depth->second.depth || !color->second.texture || !depth->second.texture ||
        color->second.texture.pixelFormat != MTLPixelFormatRGBA16Float ||
        !i.knownOwnedStencil(depth->second.texture))
        throw std::logic_error("Unknown preclear capture surface");
    auto colorSource = color->second.texture, depthSource = depth->second.texture;
    i.endEncoder();
    i.ensureCommand();
    if (!i.preclearDepthProbePipeline) {
        // Diagnostic-only integer depth read; the production native library
        // and every production shader body remain byte-for-byte unchanged.
        constexpr const char *probe = R"PROBE(
fragment float preclearDepthRead(ScreenFragment f [[stage_in]],depth2d<float> source [[texture(0)]]) {
    return source.read(uint2(f.position.xy));
}
)PROBE";
        auto options = [MTLCompileOptions new];
        options.fastMathEnabled = NO;
        options.preserveInvariance = YES;
        auto source = [[NSString stringWithUTF8String:nativeShaders]
            stringByAppendingString:[NSString stringWithUTF8String:probe]];
        NSError *error = nil;
        auto library = [i.device newLibraryWithSource:source options:options error:&error];
        if (!library)
            throw failure("Compile preclear depth readback", error);
        auto descriptor = [MTLRenderPipelineDescriptor new];
        descriptor.vertexFunction = [i.nativeLibrary newFunctionWithName:@"screenVertex"];
        descriptor.fragmentFunction = [library newFunctionWithName:@"preclearDepthRead"];
        descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatR32Float;
        descriptor.colorAttachments[0].blendingEnabled = NO;
        descriptor.colorAttachments[0].writeMask = MTLColorWriteMaskAll;
        descriptor.rasterSampleCount = 1;
        descriptor.alphaToCoverageEnabled = NO;
        if (!descriptor || !descriptor.vertexFunction || !descriptor.fragmentFunction)
            throw failure("Create preclear readback inputs", nil);
        i.preclearDepthProbePipeline = [i.device newRenderPipelineStateWithDescriptor:descriptor error:&error];
        if (!i.preclearDepthProbePipeline)
            throw failure("Create preclear depth readback pipeline", error);
    }
    Capture result;
    result.colorWidth = uint32_t(colorSource.width);
    result.colorHeight = uint32_t(colorSource.height);
    result.depthWidth = uint32_t(depthSource.width);
    result.depthHeight = uint32_t(depthSource.height);
    result.colorFormat = uint32_t(colorSource.pixelFormat);
    result.sourceDepthFormat = uint32_t(depthSource.pixelFormat);
    result.depthFormat = uint32_t(MTLPixelFormatR32Float);
    result.colorRowBytes = (size_t(result.colorWidth) * 8 + 255) & ~size_t(255);
    result.depthRowBytes = (size_t(result.depthWidth) * 4 + 255) & ~size_t(255);
    result.frameId = i.commandFrameId;
    result.color = [i.device newBufferWithLength:result.colorRowBytes * result.colorHeight options:MTLResourceStorageModeShared];
    result.depth = [i.device newBufferWithLength:result.depthRowBytes * result.depthHeight options:MTLResourceStorageModeShared];
    if (!result.color || !result.depth || !result.color.contents || !result.depth.contents)
        throw failure("Allocate preclear surface readbacks", nil);
    std::memset(result.color.contents, 0xcd, result.color.length);
    std::memset(result.depth.contents, 0xcd, result.depth.length);
    auto depthImage = i.texture(result.depthWidth, result.depthHeight, MTLPixelFormatR32Float,
                                MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    if (!pass)
        throw failure("Allocate preclear readback pass", nil);
    pass.colorAttachments[0].texture = depthImage;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(-1, 0, 0, 0);
    size_t profile = MetalGpuProfiler::invalidPass;
    auto e = i.renderEncoder(pass, "diagnostic-preclear-depth", &profile);
    if (!e)
        throw failure("Create preclear depth readback encoder", nil);
    [e setRenderPipelineState:i.preclearDepthProbePipeline];
    [e setDepthStencilState:i.disabledDepth];
    [e setCullMode:MTLCullModeNone];
    [e setViewport:MTLViewport{0, 0, double(result.depthWidth), double(result.depthHeight), 0, 1}];
    [e setScissorRect:MTLScissorRect{0, 0, result.depthWidth, result.depthHeight}];
    [e setFragmentTexture:depthSource atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    i.profileDraw(profile, "diagnostic-preclear-depth");
    [e endEncoding];
    auto blit = i.blitEncoder("diagnostic-preclear-surfaces");
    if (!blit)
        throw failure("Create preclear surface readback blit", nil);
    [blit copyFromTexture:colorSource sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
              sourceSize:MTLSizeMake(result.colorWidth, result.colorHeight, 1) toBuffer:result.color destinationOffset:0
   destinationBytesPerRow:result.colorRowBytes destinationBytesPerImage:result.colorRowBytes * result.colorHeight];
    [blit copyFromTexture:depthImage sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
              sourceSize:MTLSizeMake(result.depthWidth, result.depthHeight, 1) toBuffer:result.depth destinationOffset:0
   destinationBytesPerRow:result.depthRowBytes destinationBytesPerImage:result.depthRowBytes * result.depthHeight];
    [blit endEncoding];
    return result;
}
void MetalNativeDisplayMrtTestAccess::uploadTarget(EnginePreviewMetal &renderer,
                                                  const std::vector<uint8_t> &pixels) {
    auto &i = *renderer.impl_;
    if (i.frameOpen || i.target.pixelFormat != MTLPixelFormatRGBA8Unorm ||
        pixels.size() != size_t(i.width) * i.height * 4)
        throw std::logic_error("Invalid diagnostic native display upload");
    i.endEncoder();
    i.ensureCommand();
    auto source = i.texture(i.width, i.height, MTLPixelFormatRGBA8Unorm, MTLTextureUsageShaderRead, false);
    [source replaceRegion:MTLRegionMake2D(0, 0, i.width, i.height) mipmapLevel:0
                withBytes:pixels.data() bytesPerRow:size_t(i.width) * 4];
    auto blit = i.blitEncoder("diagnostic-native-display-upload");
    if (!blit)
        throw failure("Create native display upload blit", nil);
    [blit copyFromTexture:source sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
              sourceSize:MTLSizeMake(i.width, i.height, 1) toTexture:i.target
        destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [blit endEncoding];
}
void MetalNativeDisplayMrtTestAccess::forcePipelineFallback(EnginePreviewMetal &renderer) {
    auto &i = *renderer.impl_;
    if (i.command || !i.submitted.empty() || i.nativeDisplayMrtCounters.calls)
        throw std::logic_error("Configure display MRT pipeline failure only before work");
    i.nativeDisplayMrtPipelineFailed = true;
}
void MetalOriginal10DisplayMrtTestAccess::forcePipelineFallback(EnginePreviewMetal &renderer) {
    auto &i = *renderer.impl_;
    if (i.command || !i.submitted.empty() || i.original10DisplayMrtCounters.calls)
        throw std::logic_error("Configure Original10 MRT pipeline failure only before work");
    i.original10DisplayMrtPipelineFailed = true;
}
bool MetalOriginal10DisplayMrtTestAccess::texturesEligible(EnginePreviewMetal &renderer,
    id<MTLTexture> source, id<MTLTexture> calibrated, id<MTLTexture> output) {
    return renderer.impl_->original10DisplayTexturesEligible(source, calibrated, output);
}
MetalNativeDisplayMrtTestAccess::Capture MetalNativeDisplayMrtTestAccess::encode(
    EnginePreviewMetal &renderer, uint32_t outputWidth, uint32_t outputHeight, MTLPixelFormat format) {
    auto &i = *renderer.impl_;
    if (i.frameOpen)
        throw std::logic_error("Cannot diagnose a partial native display frame");
    using Impl = EnginePreviewMetal::Impl;
    i.endEncoder();
    i.ensureCommand();
    if (!outputWidth) outputWidth = i.width;
    if (!outputHeight) outputHeight = i.height;
    auto output = i.texture(outputWidth, outputHeight, format,
                            MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    for (id<MTLTexture> t : {i.calibrated, output}) {
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = t;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(17.0 / 255, 223.0 / 255, 61.0 / 255, 37.0 / 255);
        auto e = i.renderEncoder(pass, "diagnostic-native-display-poison");
        if (!e) throw failure("Create native display poison encoder", nil);
        [e endEncoding];
    }
    i.calibrationInitialized = true;
    Impl::EncodeWork display(i);
    if (!i.gammaBuffer)
        i.encodeOutcome(Impl::IntegrityOutcome::rejected, Impl::IntegrityReason::allocation);
    i.encodeNativeDisplay(output);
    display.finish();
    i.endEncoder();
    Capture result;
    result.width = i.width; result.height = i.height;
    result.displayWidth = outputWidth; result.displayHeight = outputHeight;
    result.rowBytes = (size_t(i.width) * 4 + 255) & ~size_t(255);
    result.displayRowBytes = (size_t(outputWidth) * 4 + 255) & ~size_t(255);
    result.calibrated = [i.device newBufferWithLength:result.rowBytes * i.height options:MTLResourceStorageModeShared];
    result.displayed = [i.device newBufferWithLength:result.displayRowBytes * outputHeight options:MTLResourceStorageModeShared];
    if (!result.calibrated || !result.displayed)
        throw failure("Allocate native display dual readback", nil);
    auto blit = i.blitEncoder("diagnostic-native-display-dual-readback");
    if (!blit) throw failure("Create native display dual readback", nil);
    [blit copyFromTexture:i.calibrated sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
              sourceSize:MTLSizeMake(i.width, i.height, 1) toBuffer:result.calibrated destinationOffset:0
   destinationBytesPerRow:result.rowBytes destinationBytesPerImage:result.rowBytes * i.height];
    [blit copyFromTexture:output sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
              sourceSize:MTLSizeMake(outputWidth, outputHeight, 1) toBuffer:result.displayed destinationOffset:0
   destinationBytesPerRow:result.displayRowBytes destinationBytesPerImage:result.displayRowBytes * outputHeight];
    [blit endEncoding];
    return result;
}
id<MTLDevice> MetalPresentBlitTestAccess::device(EnginePreviewMetal &renderer) {
    return renderer.impl_->device;
}
id<MTLTexture> MetalPresentBlitTestAccess::target(EnginePreviewMetal &renderer) {
    return renderer.impl_->target;
}
MetalPresentBlitTestAccess::Eligibility MetalPresentBlitTestAccess::classify(
    EnginePreviewMetal &renderer, id<MTLTexture> source, id<MTLTexture> destination, float gain) {
    return renderer.impl_->presentBlitEligibility(source, destination, gain);
}
id<MTLTexture> MetalPresentBlitTestAccess::seedResolved(
    EnginePreviewMetal &renderer, const Native::WorldTexture &descriptor,
    const std::vector<uint32_t> &packed, MTLPixelFormat actualFormat,
    uint32_t actualWidth, uint32_t actualHeight) {
    auto &i = *renderer.impl_;
    if (i.frameOpen || !descriptor.object || !descriptor.width || !descriptor.height ||
        descriptor.faces != 1 || descriptor.mipLevels != 1 ||
        (actualFormat != MTLPixelFormatRGBA8Unorm && actualFormat != MTLPixelFormatRGB10A2Unorm))
        throw std::logic_error("Invalid standalone resolved present-copy fixture");
    const uint64_t w = actualWidth ? actualWidth : uint64_t(descriptor.width) * i.scale;
    const uint64_t h = actualHeight ? actualHeight : uint64_t(descriptor.height) * i.scale;
    if (!w || !h || w > 16384 || h > 16384 || packed.size() != w * h)
        throw std::logic_error("Invalid resolved present-copy fixture extent");
    i.endEncoder();
    i.ensureCommand();
    auto source = i.texture(uint32_t(w), uint32_t(h), actualFormat,
                            MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    auto upload = i.texture(uint32_t(w), uint32_t(h), actualFormat, MTLTextureUsageShaderRead, false);
    [upload replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0
                withBytes:packed.data() bytesPerRow:size_t(w) * 4];
    auto blit = i.blitEncoder("diagnostic-present-source-upload");
    if (!blit) throw failure("Create resolved present-copy fixture upload", nil);
    [blit copyFromTexture:upload sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
              sourceSize:MTLSizeMake(w, h, 1) toTexture:source
        destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [blit endEncoding];
    i.resolved[descriptor.key()] = {source, descriptor.width, descriptor.height, false};
    return source;
}
void MetalDisplayPrecisionTestAccess::uploadTarget(EnginePreviewMetal &renderer,
                                                  const std::vector<uint32_t> &packed) {
    auto &i = *renderer.impl_;
    const auto format = i.target.pixelFormat;
    if (i.frameOpen || packed.size() != size_t(i.width) * i.height ||
        (format != MTLPixelFormatRGBA8Unorm && format != MTLPixelFormatRGB10A2Unorm))
        throw std::logic_error("Invalid raw display-precision upload");
    i.endEncoder();
    i.ensureCommand();
    auto source = i.texture(i.width, i.height, format, MTLTextureUsageShaderRead, false);
    [source replaceRegion:MTLRegionMake2D(0, 0, i.width, i.height) mipmapLevel:0
                withBytes:packed.data() bytesPerRow:size_t(i.width) * 4];
    auto blit = i.blitEncoder("diagnostic-display-precision-upload");
    if (!blit) throw failure("Create raw display precision upload", nil);
    [blit copyFromTexture:source sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
              sourceSize:MTLSizeMake(i.width, i.height, 1) toTexture:i.target
        destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [blit endEncoding];
}
MetalDisplayPrecisionTestAccess::Capture MetalDisplayPrecisionTestAccess::encode(
    EnginePreviewMetal &renderer, uint32_t outputWidth, uint32_t outputHeight, uint32_t outputFormat) {
    auto &i = *renderer.impl_;
    using Impl = EnginePreviewMetal::Impl;
    if (i.frameOpen)
        throw std::logic_error("Cannot capture a partial display-precision frame");
    if (outputFormat != uint32_t(MTLPixelFormatBGRA8Unorm) &&
        outputFormat != uint32_t(MTLPixelFormatRGBA8Unorm))
        throw std::logic_error("Unsupported raw display-precision output format");
    i.endEncoder();
    i.ensureCommand();
    if (!outputWidth) outputWidth = i.width;
    if (!outputHeight) outputHeight = i.height;
    auto output = i.texture(outputWidth, outputHeight, MTLPixelFormat(outputFormat),
                            MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    // Poison only the two display destinations. The source target remains the
    // real packed storage captured by a resolve/present or raw diagnostic upload.
    for (id<MTLTexture> destination : {i.calibrated, output}) {
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = destination;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(17.0 / 255, 223.0 / 255, 61.0 / 255, 37.0 / 255);
        auto e = i.renderEncoder(pass, "diagnostic-display-precision-poison");
        if (!e) throw failure("Create raw display precision poison", nil);
        [e endEncoding];
    }
    i.calibrationInitialized = true;
    Impl::EncodeWork display(i);
    if (!i.gammaBuffer)
        i.encodeOutcome(Impl::IntegrityOutcome::rejected, Impl::IntegrityReason::allocation);
    i.encodeNativeDisplay(output);
    display.finish();
    i.endEncoder();
    Capture result;
    result.width = i.width; result.height = i.height;
    result.displayWidth = outputWidth; result.displayHeight = outputHeight;
    result.rowBytes = (size_t(i.width) * 4 + 255) & ~size_t(255);
    result.displayRowBytes = (size_t(outputWidth) * 4 + 255) & ~size_t(255);
    result.targetFormat = uint32_t(i.target.pixelFormat);
    result.calibratedFormat = uint32_t(i.calibrated.pixelFormat);
    result.displayedFormat = uint32_t(output.pixelFormat);
    result.frameId = i.commandFrameId;
    result.target = [i.device newBufferWithLength:result.rowBytes * i.height options:MTLResourceStorageModeShared];
    result.calibrated = [i.device newBufferWithLength:result.rowBytes * i.height options:MTLResourceStorageModeShared];
    result.displayed = [i.device newBufferWithLength:result.displayRowBytes * outputHeight options:MTLResourceStorageModeShared];
    if (!result.target || !result.calibrated || !result.displayed)
        throw failure("Allocate raw display precision readbacks", nil);
    auto blit = i.blitEncoder("diagnostic-display-precision-readback");
    if (!blit) throw failure("Create raw display precision readback", nil);
    [blit copyFromTexture:i.target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
              sourceSize:MTLSizeMake(i.width, i.height, 1) toBuffer:result.target destinationOffset:0
   destinationBytesPerRow:result.rowBytes destinationBytesPerImage:result.rowBytes * i.height];
    [blit copyFromTexture:i.calibrated sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
              sourceSize:MTLSizeMake(i.width, i.height, 1) toBuffer:result.calibrated destinationOffset:0
   destinationBytesPerRow:result.rowBytes destinationBytesPerImage:result.rowBytes * i.height];
    [blit copyFromTexture:output sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
              sourceSize:MTLSizeMake(outputWidth, outputHeight, 1) toBuffer:result.displayed destinationOffset:0
   destinationBytesPerRow:result.displayRowBytes destinationBytesPerImage:result.displayRowBytes * outputHeight];
    [blit endEncoding];
    return result;
}
uint32_t EnginePreviewMetal::validateShaders() {
    @autoreleasepool {
        NSView *view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 64, 64)];
        Impl renderer(view, 64, 64, 1);
        for (const auto &source : worldFragmentSources) {
            Native::WorldDraw draw;
            draw.fragmentName = source.name;
            draw.fragmentFlags = source.flags;
            renderer.fragmentShader(draw, source.flags);
            draw.attributes[97] = 8;
            renderer.fragmentShader(draw, source.flags);
        }
        // Exercise every vertex option represented in the original program
        // cache. Exact source-key deduplication removes repeated descriptors.
        for (const auto &key : engineWorldVertexDescriptorKeys) {
            std::array<uint8_t, 80> bytes{};
            std::copy(key.begin(), key.end(), bytes.begin());
            const auto options = Native::worldVertexOptions(Native::decodeEngineVertexDescriptor(bytes));
            renderer.vertexShader(options, 0);
            renderer.vertexShader(options, 0, 0);
        }
        renderer.vertexShader(Native::WorldVertexOptions{}, 1);
        renderer.vertexShader(Native::WorldVertexOptions{}, 2);
        renderer.vertexShader(Native::WorldVertexOptions{}, 1, 0);
        renderer.vertexShader(Native::WorldVertexOptions{}, 2, 0);
        std::set<uint16_t> liveMasks;
        for (const auto &[key, fragment] : renderer.fragmentShaders)
            liveMasks.insert(fragment.varyingMask);
        for (auto mask : liveMasks)
            renderer.vertexShader(Native::WorldVertexOptions{}, 0, mask);
        std::fprintf(stderr, "[MetalShaders] unique live varying masks=%zu\n", liveMasks.size());
        std::fprintf(
            stderr, "[MetalShaders] validated fragments=%zu vertexPermutations=%zu nativeCompilations=%llu\n",
            renderer.fragmentShaders.size(), renderer.vertexShaders.size(), renderer.shaderCompiles);
        return uint32_t(renderer.shaderCompiles);
    }
}
void MetalVertexConstantArenaTestAccess::configure(EnginePreviewMetal &renderer, size_t cap,
                                                 size_t page, size_t failures) {
    auto &i = *renderer.impl_;
    auto &arena = i.vertexConstantArena;
    if (i.command || !i.submitted.empty() || arena.stats.largeCalls || arena.stats.ownedBytes ||
        page < arena.bankBytes || page > arena.defaultPageBytes || page % arena.alignment ||
        cap > arena.maximumOwnedBytes)
        throw std::logic_error("Arena regression configuration requires a fresh renderer and bounded shape");
    arena.stats.capBytes = cap;
    arena.stats.pageBytes = page;
    arena.failAllocationsForTest_ = failures;
}
uint32_t MetalVertexPrefixTestAccess::bankBytes(EnginePreviewMetal &renderer,
                                               const Native::WorldDraw &draw) {
    return renderer.impl_->selectVertexPrefix(draw, false);
}
bool MetalLogicalBloomDirtyTestAccess::geometryKnown(EnginePreviewMetal &renderer,
                                                     const Native::WorldTexture &descriptor) {
    const auto found = renderer.impl_->resolved.find(descriptor.key());
    return found != renderer.impl_->resolved.end() && renderer.impl_->logicalBloomGeometryKnown(found->second);
}
void MetalLogicalBloomDirtyTestAccess::invalidateUnknown(EnginePreviewMetal &renderer,
                                                         const Native::WorldTexture &descriptor) {
    const auto found = renderer.impl_->resolved.find(descriptor.key());
    if (found == renderer.impl_->resolved.end()) throw std::logic_error("Unknown logical bloom test source");
    renderer.impl_->invalidateLogicalBloomUnknown(found->second);
}
bool MetalLogicalBloomDirtyTestAccess::writeNative(
    EnginePreviewMetal &renderer, const Native::WorldTexture &descriptor,
    uint32_t x, uint32_t y, uint32_t width, uint32_t height,
    const std::vector<Native::EngineVector> &pixels) {
    auto &i = *renderer.impl_;
    const auto found = i.resolved.find(descriptor.key());
    if (i.frameOpen || found == i.resolved.end()) throw std::logic_error("Invalid logical bloom test write");
    auto &source = found->second;
    if (!i.logicalBloomGeometryKnown(source) || !width || !height ||
        uint64_t(width) * height > 16384 || pixels.size() != uint64_t(width) * height ||
        x >= source.texture.width || y >= source.texture.height ||
        width > source.texture.width - x || height > source.texture.height - y) {
        i.invalidateLogicalBloomUnknown(source);
        return false;
    }
    auto upload = i.texture(width, height, MTLPixelFormatRGBA32Float, MTLTextureUsageShaderRead, false);
    [upload replaceRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0
                withBytes:pixels.data() bytesPerRow:size_t(width) * sizeof(pixels[0])];
    bool success = false, encoded = false;
    try { success = i.transfer(upload, source.texture, {0, 0, width, height}, {x, y}, 1, 0, &encoded); }
    catch (...) { i.invalidateLogicalBloomUnknown(source); throw; }
    i.invalidateLogicalBloomWrite(source, x, y, width, height, success && encoded);
    return success && encoded;
}
MetalLogicalBloomDirtyTestAccess::Capture MetalLogicalBloomDirtyTestAccess::capture(
    EnginePreviewMetal &renderer, const Native::WorldTexture &descriptor) {
    auto &i = *renderer.impl_;
    const auto found = i.resolved.find(descriptor.key());
    if (i.frameOpen || found == i.resolved.end() || !i.logicalBloomGeometryKnown(found->second) ||
        found->second.width > 256 || found->second.height > 256)
        throw std::logic_error("Logical bloom test capture requires a bounded complete 2D source");
    auto view = i.logicalBloomView(found->second);
    Capture result;
    result.width = uint32_t(view.width); result.height = uint32_t(view.height);
    result.rowBytes = (size_t(result.width) * 16 + 255) & ~size_t(255);
    result.bytes = [i.device newBufferWithLength:result.rowBytes * result.height
                                       options:MTLResourceStorageModeShared];
    if (!result.bytes) throw failure("Allocate logical bloom test readback", nil);
    i.endEncoder();
    i.ensureCommand();
    auto blit = i.blitEncoder("diagnostic-logical-bloom-capture");
    if (!blit) throw failure("Create logical bloom test readback", nil);
    [blit copyFromTexture:view sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
              sourceSize:MTLSizeMake(result.width, result.height, 1) toBuffer:result.bytes
       destinationOffset:0 destinationBytesPerRow:result.rowBytes
    destinationBytesPerImage:result.rowBytes * result.height];
    [blit endEncoding];
    return result;
}
MetalVertexPrefixTestAccess::Capture MetalVertexPrefixTestAccess::probe(
    EnginePreviewMetal &renderer, const Native::WorldDraw &draw,
    const std::vector<Native::WorldVertex> &vertices, unsigned clip) {
    auto &i = *renderer.impl_;
    if (i.frameOpen || i.commandFrameId || vertices.empty() || vertices.size() > 128 ||
        clip > 2 || (clip == 2 && vertices.size() % 3))
        throw std::logic_error("Vertex prefix probe requires bounded standalone vertex work");
    const unsigned prefix = i.selectVertexPrefix(draw);
    auto source = i.vertexSource(draw.options, clip, 0x1ff, true);
    auto shader = i.hlsl(source, "rasterMain", true, false, false, prefix);
    if (prefix != 4096 && shader.vertexBankBytes != prefix) i.countVertexPrefixProgramFallback(prefix);
    auto makePipeline = [&] {
        auto description = [MTLRenderPipelineDescriptor new];
        description.vertexFunction = shader.function;
        description.vertexDescriptor = shader.descriptor;
        description.colorAttachments[0].pixelFormat = i.target.pixelFormat;
        description.colorAttachments[0].writeMask = MTLColorWriteMaskNone;
        NSError *error = nil;
        return [i.device newRenderPipelineStateWithDescriptor:description error:&error];
    };
    auto pipeline = makePipeline();
    if (!pipeline && shader.vertexBankBytes != 4096) {
        i.countVertexPrefixProgramFallback(shader.vertexBankBytes);
        shader = i.hlsl(source, "rasterMain", true);
        pipeline = makePipeline();
    }
    if (!pipeline) throw failure("Create production vertex prefix probe pipeline", nil);
    Capture capture;
    capture.vertices = vertices.size();
    capture.bankBytes = shader.vertexBankBytes;
    capture.bytes = [i.device newBufferWithLength:vertices.size() * 40 * sizeof(uint32_t)
                                        options:MTLResourceStorageModeShared];
    auto buffer = [i.device newBufferWithBytes:vertices.data() length:vertices.size() * sizeof(vertices[0])
                                      options:MTLResourceStorageModeShared];
    if (!capture.bytes || !buffer) throw failure("Allocate vertex prefix probe buffers", nil);
    std::memset(capture.bytes.contents, 0xa5, capture.bytes.length);
    id<MTLBuffer> indices = nil;
    if (clip == 2) {
        std::vector<uint32_t> sequential(vertices.size());
        for (size_t v = 0; v < sequential.size(); ++v) sequential[v] = uint32_t(v);
        indices = [i.device newBufferWithBytes:sequential.data() length:sequential.size() * sizeof(uint32_t)
                                       options:MTLResourceStorageModeShared];
        if (!indices) throw failure("Allocate vertex prefix cull probe indices", nil);
    }
    auto e = i.begin(i.target, nil, "diagnostic-vertex-prefix");
    [e setRenderPipelineState:pipeline];
    [e setDepthStencilState:i.disabledDepth];
    [e setCullMode:MTLCullModeNone];
    [e setViewport:MTLViewport{0, 0, double(i.width), double(i.height), 0, 1}];
    [e setScissorRect:MTLScissorRect{0, 0, i.width, i.height}];
    [e setVertexBuffer:buffer offset:0 atIndex:16];
    if (indices) [e setVertexBuffer:indices offset:0 atIndex:17];
    [e setVertexBuffer:capture.bytes offset:0 atIndex:30];
    i.bindWorldVertexBank(e, shader, draw.constants);
    i.bindVertexConstants(e, 1, draw.constants.references.data(), sizeof(draw.constants.references));
    const std::array<Native::EngineVector, 2> viewport{draw.depthRange, Native::EngineVector{1, 0, 0, 0}};
    i.bindVertexConstants(e, 2, viewport.data(), sizeof(viewport));
    struct Clip { std::array<Native::EngineVector, 6> planes; std::array<uint32_t, 4> control; };
    const Clip planes{draw.clipPlanes.planes, {draw.clipPlanes.enabledMask(), 0, 0, 0}};
    i.bindVertexConstants(e, 3, &planes, sizeof(planes));
    if (clip == 2) {
        const std::array<uint32_t, 4> range{};
        i.bindVertexConstants(e, 4, range.data(), sizeof(range));
    }
    [e drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:vertices.size()];
    // Preserve actual constant-bank shadows for same-encoder64/256/64 tests.
    // Other world-state bindings were overwritten and must be rebound.
    i.worldStateValid = false;
    i.boundPipeline = nil; i.boundDepth = nil; i.boundVertex = nil; i.boundCullIndices = nil;
    return capture;
}
id<MTLSharedEvent> MetalVertexConstantArenaTestAccess::makeEvent(EnginePreviewMetal &renderer) {
    return [renderer.impl_->device newSharedEvent];
}
void MetalVertexConstantArenaTestAccess::holdCommand(EnginePreviewMetal &renderer,
                                                   id<MTLSharedEvent> event, uint64_t value) {
    auto &i = *renderer.impl_;
    if (!event || i.encoder || i.frameOpen)
        throw std::logic_error("Invalid arena regression event hold");
    i.ensureCommand();
    [i.command encodeWaitForEvent:event value:value];
}
MetalVertexConstantArenaTestAccess::Capture MetalVertexConstantArenaTestAccess::encode(
    EnginePreviewMetal &renderer, const std::vector<Bank> &banks, const std::vector<unsigned> &boundaries) {
    auto &i = *renderer.impl_;
    if (i.frameOpen || i.commandFrameId || banks.empty() || banks.size() > 64)
        throw std::logic_error("Arena regression probe requires standalone bounded transport work");
    static NSString *source = @R"(
#include <metal_stdlib>
using namespace metal;
vertex void echoBank(uint id [[vertex_id]], constant uint* bank [[buffer(0)]], device uint* result [[buffer(29)]]) {
    for(uint word=0;word<1024;++word) result[word]=bank[word];
})";
    NSError *error = nil;
    MTLCompileOptions *options = [MTLCompileOptions new];
    options.fastMathEnabled = NO;
    auto library = [i.device newLibraryWithSource:source options:options error:&error];
    if (!library) throw failure("Compile arena transport regression", error);
    MTLRenderPipelineDescriptor *pipelineDescriptor = [MTLRenderPipelineDescriptor new];
    pipelineDescriptor.vertexFunction = [library newFunctionWithName:@"echoBank"];
    pipelineDescriptor.rasterizationEnabled = NO;
    pipelineDescriptor.colorAttachments[0].pixelFormat = i.target.pixelFormat;
    pipelineDescriptor.colorAttachments[0].writeMask = MTLColorWriteMaskNone;
    auto pipeline = [i.device newRenderPipelineStateWithDescriptor:pipelineDescriptor error:&error];
    if (!pipeline) throw failure("Create arena transport regression", error);
    Capture capture;
    capture.rows = banks.size();
    capture.bytes = [i.device newBufferWithLength:banks.size() * sizeof(Bank) options:MTLResourceStorageModeShared];
    if (!capture.bytes) throw failure("Allocate arena transport readback", nil);
    std::memset(capture.bytes.contents, 0xa5, capture.bytes.length);
    for (size_t row = 0; row < banks.size(); ++row) {
        const unsigned boundary = row < boundaries.size() ? boundaries[row] : 0;
        if (boundary == 1 || boundary == 2) i.endEncoder();
        if (boundary == 2) {
            auto scratch = [i.device newBufferWithLength:4 options:MTLResourceStorageModeShared];
            if (!scratch) throw failure("Allocate arena helper control", nil);
            auto blit = i.blitEncoder("diagnostic-arena-helper");
            [blit fillBuffer:scratch range:NSMakeRange(0, 4) value:0x31];
            [blit endEncoding];
        }
        auto encoder = i.begin(i.target, nil, "diagnostic-arena-bank");
        if (boundary == 3) {
            const std::array<uint32_t, 4> small{17, 29, 37, 43};
            i.bindVertexConstants(encoder, 0, small.data(), sizeof(small));
            i.bindVertexConstants(encoder, 1, small.data(), sizeof(small));
        }
        [encoder setRenderPipelineState:pipeline];
        [encoder setDepthStencilState:i.disabledDepth];
        [encoder setVertexBuffer:capture.bytes offset:row * sizeof(Bank) atIndex:29];
        const auto before = i.vertexConstantArena.stats.appliedBindings;
        const auto beforeReuse = i.vertexConstantArena.stats.arenaReuseHits;
        i.bindVertexConstants(encoder, 0, banks[row].data(), sizeof(Bank));
        capture.offsets.push_back(before != i.vertexConstantArena.stats.appliedBindings
                                     ? i.vertexConstantArena.active_.back().used - sizeof(Bank)
                                     : beforeReuse != i.vertexConstantArena.stats.arenaReuseHits
                                           ? i.vertexConstantArena.lastBoundOffset_ : UINT64_MAX);
        [encoder drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:1];
    }
    // The caller submits through the real public API. Keep one encoder alive
    // for deliberate same-encoder cache-transition probes.
    return capture;
}
MetalVertexConstantArenaTestAccess::ColorCapture MetalVertexConstantArenaTestAccess::captureTarget(
    EnginePreviewMetal &renderer) {
    auto &i = *renderer.impl_;
    if (i.frameOpen || i.target.width > 64 || i.target.height > 64)
        throw std::logic_error("Arena target capture requires a complete bounded test frame");
    i.endEncoder();
    i.ensureCommand();
    ColorCapture capture;
    capture.width = i.target.width;
    capture.height = i.target.height;
    capture.rowBytes = (capture.width * 4 + 255) & ~size_t(255);
    capture.bytes = [i.device newBufferWithLength:capture.rowBytes * capture.height options:MTLResourceStorageModeShared];
    if (!capture.bytes) throw failure("Allocate arena target regression capture", nil);
    auto blit = i.blitEncoder("diagnostic-arena-world-capture");
    [blit copyFromTexture:i.target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
              sourceSize:MTLSizeMake(capture.width, capture.height, 1) toBuffer:capture.bytes
       destinationOffset:0 destinationBytesPerRow:capture.rowBytes
    destinationBytesPerImage:capture.rowBytes * capture.height];
    [blit endEncoding];
    return capture;
}
MetalInactiveHelperBindTestAccess::Capture MetalInactiveHelperBindTestAccess::encode(
    EnginePreviewMetal &renderer, const std::vector<Step> &steps) {
    auto &i = *renderer.impl_;
    if (i.frameOpen || i.commandFrameId || steps.empty() || steps.size() > 64)
        throw std::logic_error("Inactive-helper echo requires bounded standalone work");
    for (const auto &step : steps)
        if (step.helper >= MetalWorldCpu::helperCount ||
            step.words.size() != MetalWorldCpu::helperBytes[step.helper] / sizeof(uint32_t) ||
            step.boundary > 2 || unsigned(step.mode) > unsigned(Mode::mismatch))
            throw std::invalid_argument("Invalid inactive-helper echo step");
    struct Pair { EnginePreviewMetal::Impl::Pipeline active, inactive; };
    std::array<Pair, MetalWorldCpu::helperCount> programs;
    std::array<bool, MetalWorldCpu::helperCount> ready{};
    const auto compile = [&](unsigned helper) {
        if (ready[helper]) return;
        const bool vertex = helper == MetalWorldCpu::vertexClip;
        const auto slot = vertex ? 3u : helper;
        std::string source = "#include <metal_stdlib>\nusing namespace metal;\n";
        const std::string sentinel = "uint4(0x13579bdfu,0x2468ace0u,0x55aa33ccu,0x0f1e2d3cu)";
        if (vertex) {
            source += "struct V{float4 position [[position]];};\n";
            for (bool active : {false, true}) {
                source += std::string("vertex V ") + (active ? "active" : "inactive") +
                    "(uint n [[vertex_id]],constant uint4* bank [[buffer(3)]],device uint4* output [[buffer(29)]]){";
                source += "output[n]=" + (active ? std::string("bank[n]") : sentinel) +
                    ";V v;v.position=float4(2,2,0,1);return v;}\n";
            }
        } else {
            for (bool active : {false, true}) {
                source += std::string("fragment uint4 ") + (active ? "active" : "inactive") +
                    "(float4 p [[position]],constant uint4* bank [[buffer(" + std::to_string(slot) + ")]]){";
                source += "return " + (active ? std::string("bank[uint(p.x)]") : sentinel) + ";}\n";
            }
        }
        NSError *error = nil;
        auto options = [MTLCompileOptions new];
        options.fastMathEnabled = NO;
        options.preserveInvariance = YES;
        auto library = [i.device newLibraryWithSource:[NSString stringWithUTF8String:source.c_str()]
                                             options:options error:&error];
        if (!library) throw failure("Compile inactive-helper echo", error);
        for (bool active : {false, true}) {
            auto function = [library newFunctionWithName:active ? @"active" : @"inactive"];
            if (!function) throw failure("Find inactive-helper echo function", nil);
            auto desc = [MTLRenderPipelineDescriptor new];
            desc.vertexFunction = vertex ? function : i.nativeFunction(@"screenVertex");
            desc.fragmentFunction = vertex ? nil : function;
            desc.colorAttachments[0].pixelFormat = vertex ? i.target.pixelFormat : MTLPixelFormatRGBA32Uint;
            desc.colorAttachments[0].writeMask = vertex ? MTLColorWriteMaskNone : MTLColorWriteMaskAll;
            MTLRenderPipelineReflection *reflection = nil;
            auto pipeline = [i.device newRenderPipelineStateWithDescriptor:desc
                                                                  options:MTLPipelineOptionArgumentInfo
                                                               reflection:&reflection error:&error];
            if (!pipeline) throw failure("Create inactive-helper echo pipeline", error);
            auto &facts = active ? programs[helper].active : programs[helper].inactive;
            facts.state = pipeline;
            facts.uniformActivity = MetalUniformActivity::fromReflection(reflection);
            const auto bit = uint8_t(1u << helper);
            if (!(facts.uniformActivity.known & bit) || bool(facts.uniformActivity.active & bit) != active)
                throw std::runtime_error("Inactive-helper echo did not reflect its actual use");
        }
        ready[helper] = true;
    };
    Capture capture;
    capture.rows = steps.size();
    capture.bytes = [i.device newBufferWithLength:capture.rows * capture.rowWords * sizeof(uint32_t)
                                        options:MTLResourceStorageModeShared];
    if (!capture.bytes) throw failure("Allocate inactive-helper echo", nil);
    std::memset(capture.bytes.contents, 0xa5, capture.bytes.length);
    auto output = i.texture(16, uint32_t(steps.size()), MTLPixelFormatRGBA32Uint, MTLTextureUsageRenderTarget, false);
    i.endEncoder();
    i.ensureCommand();
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = output;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
    auto clear = i.renderEncoder(pass, "diagnostic-inactive-helper-clear");
    if (!clear) throw failure("Clear inactive-helper echo", nil);
    [clear endEncoding];
    for (size_t row = 0; row < steps.size(); ++row) {
        const auto &step = steps[row];
        compile(step.helper);
        if (step.boundary) i.endEncoder();
        if (step.boundary == 2) {
            auto scratch = [i.device newBufferWithLength:4 options:MTLResourceStorageModeShared];
            if (!scratch) throw failure("Allocate inactive-helper boundary control", nil);
            auto blit = i.blitEncoder("diagnostic-inactive-helper-boundary");
            if (!blit) throw failure("Create inactive-helper boundary control", nil);
            [blit fillBuffer:scratch range:NSMakeRange(0, 4) value:0x31];
            [blit endEncoding];
        }
        auto &pair = programs[step.helper];
        const bool inactive = step.mode == Mode::inactive;
        const auto &actual = inactive ? pair.inactive : pair.active;
        auto unknown = pair.active;
        unknown.uniformActivity = {};
        const auto *facts = step.mode == Mode::unknown ? &unknown :
                            step.mode == Mode::mismatch ? &pair.inactive : &actual;
        const bool vertex = step.helper == MetalWorldCpu::vertexClip;
        auto encoder = i.begin(vertex ? i.target : output, nil, "diagnostic-inactive-helper-echo");
        [encoder setRenderPipelineState:actual.state];
        [encoder setDepthStencilState:i.disabledDepth];
        if (vertex)
            [encoder setVertexBuffer:capture.bytes offset:row * capture.rowWords * sizeof(uint32_t) atIndex:29];
        else {
            const auto vectors = step.words.size() / 4;
            [encoder setViewport:MTLViewport{0, double(row), double(vectors), 1, 0, 1}];
            [encoder setScissorRect:MTLScissorRect{0, row, vectors, 1}];
        }
        const auto beforeUploads = i.constantUploads, beforeSkips = i.constantSkips;
        const auto beforeElided = i.inactiveHelperBindCounters.helpers[step.helper].skippedKnownInactive;
        const auto prepared = MetalUniformActivity::prepare((__bridge void *)actual.state,
            (__bridge void *)facts->state, facts->uniformActivity);
        const auto bind = [&]<unsigned Helper>() {
            if (i.inactiveHelperBindCounters.requested)
                i.bindWorldHelperBytes<Helper>(encoder, prepared, step.words.data(),
                                              step.words.size() * sizeof(uint32_t), nullptr, 0);
            else if constexpr (Helper == MetalWorldCpu::vertexClip)
                i.bindVertexConstants(encoder, 3, step.words.data(), step.words.size() * sizeof(uint32_t));
            else
                i.bindFragmentConstants(encoder, Helper, step.words.data(), step.words.size() * sizeof(uint32_t));
        };
        switch (step.helper) {
        case 0: bind.operator()<0>(); break;
        case 1: bind.operator()<1>(); break;
        case 2: bind.operator()<2>(); break;
        case 3: bind.operator()<3>(); break;
        case 4: bind.operator()<4>(); break;
        case 5: bind.operator()<5>(); break;
        case 6: bind.operator()<6>(); break;
        }
        Observation observed;
        observed.uploads = i.constantUploads - beforeUploads;
        observed.cacheSkips = i.constantSkips - beforeSkips;
        observed.elided = i.inactiveHelperBindCounters.helpers[step.helper].skippedKnownInactive - beforeElided;
        observed.stateMatched = facts->state == actual.state;
        observed.known = prepared.known;
        observed.active = prepared.active;
        capture.observations.push_back(observed);
        [encoder drawPrimitives:vertex ? MTLPrimitiveTypePoint : MTLPrimitiveTypeTriangle
                      vertexStart:0 vertexCount:vertex ? step.words.size() / 4 : 3];
    }
    i.endEncoder();
    auto blit = i.blitEncoder("diagnostic-inactive-helper-readback");
    if (!blit) throw failure("Read inactive-helper echo", nil);
    for (size_t row = 0; row < steps.size(); ++row)
        if (steps[row].helper != MetalWorldCpu::vertexClip) {
            const size_t rowBytes = capture.rowWords * sizeof(uint32_t);
            [blit copyFromTexture:output sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, row, 0)
                      sourceSize:MTLSizeMake(steps[row].words.size() / 4, 1, 1)
                        toBuffer:capture.bytes destinationOffset:row * rowBytes destinationBytesPerRow:rowBytes
           destinationBytesPerImage:rowBytes];
        }
    [blit endEncoding];
    return capture;
}
MetalFragmentBankTestAccess::Capture MetalFragmentBankTestAccess::encode(
    EnginePreviewMetal &renderer, const std::vector<Probe> &probes) {
    auto &i = *renderer.impl_;
    if (i.frameOpen || i.commandFrameId || probes.empty() || probes.size() > 16)
        throw std::logic_error("Fragment bank regression requires bounded standalone work");
    const size_t width = 16, height = 16 * probes.size();
    auto target = i.texture(width, height, MTLPixelFormatRGBA32Uint, MTLTextureUsageRenderTarget);
    Capture capture;
    capture.rowBytes = width * 16;
    capture.bytes = [i.device newBufferWithLength:capture.rowBytes * height options:MTLResourceStorageModeShared];
    if (!capture.bytes) throw failure("Allocate fragment bank regression", nil);
    std::memset(capture.bytes.contents, 0xa5, capture.bytes.length);
    for (size_t n = 0; n < probes.size(); ++n) {
        const auto &probe = probes[n];
        auto shader = i.hlsl(probe.source, "pixelMain", false, false, i.fragmentBankCounters.requested);
        capture.bindingBytes.push_back(shader.fragmentBankBytes);
        MTLRenderPipelineDescriptor *description = [MTLRenderPipelineDescriptor new];
        description.vertexFunction = i.nativeFunction(@"screenVertex");
        description.fragmentFunction = shader.function;
        description.colorAttachments[0].pixelFormat = target.pixelFormat;
        NSError *error = nil;
        auto pipeline = [i.device newRenderPipelineStateWithDescriptor:description error:&error];
        if (!pipeline) throw failure("Create fragment bank regression pipeline", error);
        if (probe.newEncoder) i.endEncoder();
        auto encoder = i.begin(target, nil, "diagnostic-fragment-bank");
        [encoder setRenderPipelineState:pipeline];
        [encoder setDepthStencilState:i.disabledDepth];
        [encoder setViewport:MTLViewport{0, double(n * 16), 16, 16, 0, 1}];
        [encoder setScissorRect:MTLScissorRect{0, n * 16, 16, 16}];
        std::array<Native::EngineVector, 64> captured;
        std::memcpy(captured.data(), probe.bank.data(), sizeof(captured));
        i.bindFragmentBank(encoder, shader, captured);
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    i.endEncoder();
    auto blit = i.blitEncoder("diagnostic-fragment-bank-readback");
    [blit copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
              sourceSize:MTLSizeMake(width, height, 1) toBuffer:capture.bytes destinationOffset:0
    destinationBytesPerRow:capture.rowBytes destinationBytesPerImage:capture.rowBytes * height];
    [blit endEncoding];
    return capture;
}
EnginePreviewMetal::EnginePreviewMetal(void *view, uint32_t width, uint32_t height, uint32_t scale,
                                       const std::function<void()> &startup, MetalDisplayPrecision precision) {
    if (startup)
        startup();
    impl_ = std::make_unique<Impl>((__bridge NSView *)view, width, height, scale, precision);
    if (startup)
        startup();
}
EnginePreviewMetal::~EnginePreviewMetal() {
    if (impl_)
        try {
            impl_->submit();
        } catch (const std::exception &e) {
            impl_->finalizeDeferredStencil(false, Impl::StencilFinalization::shutdown);
            std::fprintf(stderr, "[MetalShutdown] %s\n", e.what());
        }
    if (impl_)
        impl_->reportCommandTimeline("shutdown");
    if (impl_)
        [impl_->layer removeFromSuperlayer];
}
void EnginePreviewMetal::layoutPresentation() noexcept {
    impl_->layoutPresentation();
}
bool EnginePreviewMetal::resizeRenderTarget(uint32_t width, uint32_t height, uint32_t scale) {
    Impl::StencilExceptionGuard stencilGuard(*impl_);
    if (!width || !height || scale < 1 || scale > 3 || impl_->frameOpen)
        return false;
    try {
        impl_->submit();
        auto next = impl_->texture(width, height, impl_->displayFormat(),
                                   MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, false);
        auto nextCalibrated = impl_->texture(width, height, impl_->displayFormat(),
                                             MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
        if (scale != impl_->scale) {
            impl_->surfaces.clear();
            impl_->resolved.clear();
        } else if (impl_->logicalBloomDirtyCounters.requested) {
            for (auto &[key, source] : impl_->resolved) {
                (void)key;
                impl_->invalidateLogicalBloomUnknown(source);
                source.logicalInitialized = false;
            }
        }
        impl_->calibrated = nextCalibrated;
        impl_->calibrationInitialized = false;
        impl_->calibrationFrameId = 0;
        impl_->target = next;
        if (impl_->integrityEpoch)
            impl_->presentLineageTarget = impl_->lineageAllocation(next, 0);
        impl_->width = width;
        impl_->height = height;
        impl_->scale = scale;
        impl_->layer.drawableSize = CGSizeMake(width, height);
        impl_->layoutPresentation();
        return true;
    } catch (const std::exception &e) {
        impl_->finalizeDeferredStencil(false, Impl::StencilFinalization::exception);
        std::fprintf(stderr, "[MetalResize] %s\n", e.what());
        return false;
    }
}
uint32_t EnginePreviewMetal::renderWidth() const {
    return impl_->width;
}
uint32_t EnginePreviewMetal::renderHeight() const {
    return impl_->height;
}
uint32_t EnginePreviewMetal::renderScale() const {
    return impl_->scale;
}
void EnginePreviewMetal::render(const std::vector<SimpleMesh> &meshes, Native::PreviewFramePart part) {
    Impl::StencilExceptionGuard stencilGuard(*impl_);
    @autoreleasepool {
        impl_->render(meshes, part);
    }
}
void EnginePreviewMetal::copyToDisplay() {
    Impl::StencilExceptionGuard stencilGuard(*impl_);
    @autoreleasepool {
        impl_->present();
    }
}
bool EnginePreviewMetal::frameInProgress() const {
    return impl_->frameOpen;
}
bool EnginePreviewMetal::worldPresented() const {
    return !impl_->frameOpen && impl_->worldPresented;
}
Native::FrameIntegrityProof EnginePreviewMetal::frameIntegrity() const noexcept {
    return impl_->encodeIntegrity.snapshot();
}
MetalPresentLineage::Proof EnginePreviewMetal::presentLineage() const noexcept {
    return impl_->completedPresentLineage;
}
bool EnginePreviewMetal::preloadImage(const std::shared_ptr<const ColorImage> &image) {
    Impl::StencilExceptionGuard stencilGuard(*impl_);
    try {
        impl_->image(image);
        return true;
    } catch (const std::exception &e) {
        impl_->finalizeDeferredStencil(false, Impl::StencilFinalization::exception);
        std::fprintf(stderr, "[MetalPreload] %s\n", e.what());
        return false;
    }
}
MetalImageInfo EnginePreviewMetal::imageInfo(const std::shared_ptr<const ColorImage> &image) const noexcept {
    MetalImageInfo info;
    const auto found = impl_->images.find(image.get());
    if (found == impl_->images.end())
        return info;
    const auto texture = found->second.texture;
    info.cached = true;
    info.gpuOptimizationRequested = found->second.gpuOptimizationRequested;
    info.nativeBCFormat = texture.pixelFormat == MTLPixelFormatBC1_RGBA ? 18u
                          : texture.pixelFormat == MTLPixelFormatBC3_RGBA ? 20u : 0u;
    info.width = uint32_t(texture.width);
    info.height = uint32_t(texture.height);
    info.faces = texture.textureType == MTLTextureTypeCube ? 6u : uint32_t(texture.arrayLength);
    info.mipCount = uint32_t(texture.mipmapLevelCount);
    info.allocatedBytes = uint64_t(texture.allocatedSize);
    return info;
}
uint64_t EnginePreviewMetal::textureOptimizationCount() const noexcept {
    return impl_->textureOptimizations;
}
MetalQueryInfo EnginePreviewMetal::queryInfo() const noexcept {
    return impl_->queryCounters;
}
MetalAttachmentInfo EnginePreviewMetal::attachmentInfo() const noexcept {
    return impl_->attachmentCounters;
}
MetalCalibrationInfo EnginePreviewMetal::calibrationInfo() const noexcept {
    return {impl_->calibrationDontCare, impl_->calibrationPasses,
            impl_->calibrationDontCarePasses, impl_->calibrationFrameId};
}
MetalAdjacentClearInfo EnginePreviewMetal::adjacentClearInfo() const noexcept {
    return impl_->adjacentClearCounters;
}
MetalVertexConstantArenaInfo EnginePreviewMetal::constantArenaInfo() const noexcept {
    return impl_->vertexConstantArena.stats;
}
MetalFragmentBankInfo EnginePreviewMetal::fragmentBankInfo() const noexcept {
    return impl_->fragmentBankCounters;
}
MetalVertexPrefixInfo EnginePreviewMetal::vertexPrefixInfo() const noexcept {
    return impl_->vertexPrefixCounters;
}
MetalVertexPrefixInfo EnginePreviewMetal::vertexPrefix128Info() const noexcept {
    return impl_->vertexPrefix128Counters;
}
MetalLogicalBloomDirtyInfo EnginePreviewMetal::logicalBloomDirtyInfo() const noexcept {
    return impl_->logicalBloomDirtyCounters;
}
MetalNativeDisplayMrtInfo EnginePreviewMetal::nativeDisplayMrtInfo() const noexcept {
    return impl_->nativeDisplayMrtCounters;
}
MetalDisplayFetchInfo EnginePreviewMetal::displayFetchInfo() const noexcept {
    return impl_->displayFetchCounters;
}
MetalOriginal10DisplayMrtInfo EnginePreviewMetal::original10DisplayMrtInfo() const noexcept {
    return impl_->original10DisplayMrtCounters;
}
MetalPreclearStencilInfo EnginePreviewMetal::preclearStencilInfo() const noexcept {
    auto info = impl_->preclearStencilCounters;
    // Actual read-only log context is meaningful for both OFF and ON. It is
    // not a requested-only work counter and never mutates the render path.
    info.frameOpen = impl_->frameOpen;
    info.encodingFrame = impl_->frameOpen ? impl_->frames + 1 : impl_->frames;
    if (info.requested) {
        info.deferredAllStoreControl = impl_->preclearAllStore;
        info.outstandingDeferred = impl_->deferredStencilOwner != nil;
        if (impl_->encodeFrameActive)
            info.encodingFrame = std::max(info.encodingFrame, impl_->encodeIntegrity.snapshot().frameId);
    }
    return info;
}
MetalInEncoderStencilInfo EnginePreviewMetal::inEncoderStencilInfo() const noexcept {
    auto info = impl_->inEncoderStencilCounters;
    info.frameOpen = impl_->frameOpen;
    info.encodingFrame = impl_->frameOpen ? impl_->frames + 1 : impl_->frames;
    if (info.requested && impl_->encodeFrameActive)
        info.encodingFrame = std::max(info.encodingFrame, impl_->encodeIntegrity.snapshot().frameId);
    return info;
}
MetalInEncoderPartialStencilInfo EnginePreviewMetal::inEncoderPartialStencilInfo() const noexcept {
    auto info = impl_->inEncoderPartialStencilCounters;
    info.frameOpen = impl_->frameOpen;
    info.encodingFrame = impl_->frameOpen ? impl_->frames + 1 : impl_->frames;
    if (info.requested && impl_->encodeFrameActive)
        info.encodingFrame = std::max(info.encodingFrame, impl_->encodeIntegrity.snapshot().frameId);
    return info;
}
MetalDisplayPrecisionInfo EnginePreviewMetal::displayPrecisionInfo() const noexcept {
    auto result = impl_->displayPrecisionCounters;
    result.mode = impl_->displayPrecision;
    result.targetFormat = uint32_t(impl_->target.pixelFormat);
    result.calibratedFormat = uint32_t(impl_->calibrated.pixelFormat);
    result.gammaPresent = bool(impl_->gamma);
    result.gammaPiecewise = impl_->gamma && impl_->gamma->piecewise;
    return result;
}
MetalPresentBlitInfo EnginePreviewMetal::presentBlitInfo() const noexcept {
    return impl_->presentBlitCounters;
}
MetalInactiveHelperBindInfo EnginePreviewMetal::inactiveHelperBindInfo() const noexcept {
    auto info = impl_->inactiveHelperBindCounters;
    info.frameOpen = impl_->frameOpen;
    info.encodingFrame = impl_->frames + unsigned(info.frameOpen);
    return info;
}
MetalStateLookupInfo EnginePreviewMetal::stateLookupInfo() const noexcept {
    auto info = impl_->stateLookupCounters;
    info.completedFrames = impl_->frames;
    info.frameOpen = impl_->frameOpen;
    info.encodingFrame = impl_->frames + unsigned(info.frameOpen);
    return info;
}
void EnginePreviewMetal::poisonCalibration(std::array<uint8_t, 4> color) {
    Impl::StencilExceptionGuard stencilGuard(*impl_);
    if (impl_->frameOpen || impl_->commandFrameId)
        throw std::logic_error("Cannot poison calibration during an unfinished guest frame");
    impl_->endEncoder();
    impl_->ensureCommand();
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = impl_->calibrated;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor =
        MTLClearColorMake(double(color[0]) / 255, double(color[1]) / 255,
                         double(color[2]) / 255, double(color[3]) / 255);
    auto encoder = impl_->renderEncoder(pass, "diagnostic-calibration-poison");
    if (!encoder)
        throw failure("Create diagnostic calibration poison encoder", nil);
    [encoder endEncoding];
    impl_->submit();
    impl_->calibrationInitialized = true;
    impl_->calibrationFrameId = 0;
}
std::vector<uint8_t> EnginePreviewMetal::readCalibrationPixels() {
    Impl::StencilExceptionGuard stencilGuard(*impl_);
    if (impl_->frameOpen || impl_->commandFrameId)
        throw std::logic_error("Cannot read calibration during an unfinished guest frame");
    if (!impl_->calibrationInitialized)
        throw std::logic_error("Calibration intermediate has not been initialized");
    const size_t row = (size_t(impl_->width) * 4 + 255) & ~size_t(255);
    auto bytes = [impl_->device newBufferWithLength:row * impl_->height
                                          options:MTLResourceStorageModeShared];
    if (!bytes)
        throw failure("Allocate diagnostic calibration readback", nil);
    impl_->endEncoder();
    impl_->ensureCommand();
    auto blit = impl_->blitEncoder("diagnostic-calibration-readback");
    if (!blit)
        throw failure("Create diagnostic calibration readback encoder", nil);
    [blit copyFromTexture:impl_->calibrated sourceSlice:0 sourceLevel:0
            sourceOrigin:MTLOriginMake(0, 0, 0)
              sourceSize:MTLSizeMake(impl_->width, impl_->height, 1)
                toBuffer:bytes destinationOffset:0 destinationBytesPerRow:row
 destinationBytesPerImage:row * impl_->height];
    [blit endEncoding];
    impl_->submit();
    std::vector<uint8_t> pixels(size_t(impl_->width) * impl_->height * 4);
    for (unsigned y = 0; y < impl_->height; ++y)
        decodeDisplayRow(pixels.data() + size_t(y) * impl_->width * 4,
                         static_cast<const uint8_t *>(bytes.contents) + size_t(y) * row,
                         impl_->width, impl_->calibrated.pixelFormat);
    return pixels;
}
size_t EnginePreviewMetal::textureBudget() const {
    return Impl::imageBudget;
}
uint32_t EnginePreviewMetal::readPixel(uint32_t x, uint32_t y) {
    Impl::StencilExceptionGuard stencilGuard(*impl_);
    if (impl_->frameOpen)
        throw std::logic_error("Cannot read an incomplete guest frame");
    if (x >= impl_->width || y >= impl_->height)
        throw std::out_of_range("Metal readback pixel");
    impl_->submit();
    uint32_t pixel = 0;
    [impl_->target getBytes:&pixel bytesPerRow:4 fromRegion:MTLRegionMake2D(x, y, 1, 1) mipmapLevel:0];
    return impl_->target.pixelFormat == MTLPixelFormatRGB10A2Unorm ? rgba8From10(pixel) : pixel;
}
std::vector<uint8_t> EnginePreviewMetal::readPixels() {
    Impl::StencilExceptionGuard stencilGuard(*impl_);
    if (impl_->frameOpen)
        throw std::logic_error("Cannot read an incomplete guest frame");
    impl_->submit();
    const auto width = impl_->width, height = impl_->height;
    std::vector<uint8_t> pixels(size_t(width) * height * 4);
    [impl_->target getBytes:pixels.data()
                bytesPerRow:width * 4
                 fromRegion:MTLRegionMake2D(0, 0, width, height)
                mipmapLevel:0];
    for (unsigned y = 0; y != height; ++y)
        decodeDisplayRow(pixels.data() + size_t(y) * width * 4,
                         pixels.data() + size_t(y) * width * 4, width, impl_->target.pixelFormat);
    return pixels;
}
void EnginePreviewMetal::saveBmp(const std::filesystem::path &path) {
    Impl::StencilExceptionGuard stencilGuard(*impl_);
    auto pixels = readPixels();
    const auto width = impl_->width, height = impl_->height;
    std::array<uint8_t, 54> header{};
    auto put = [&](unsigned o, uint32_t v) { std::memcpy(header.data() + o, &v, 4); };
    header[0] = 'B';
    header[1] = 'M';
    put(2, uint32_t(pixels.size() + 54));
    put(10, 54);
    put(14, 40);
    put(18, width);
    put(22, uint32_t(-int32_t(height)));
    header[26] = 1;
    header[28] = 32;
    for (size_t i = 0; i < pixels.size(); i += 4)
        std::swap(pixels[i], pixels[i + 2]);
    std::ofstream out(path, std::ios::binary);
    if (!out)
        throw std::runtime_error("Cannot create Metal capture");
    out.write(reinterpret_cast<const char *>(header.data()), header.size());
    out.write(reinterpret_cast<const char *>(pixels.data()), pixels.size());
    if (!out)
        throw std::runtime_error("Cannot write Metal capture");
}
void EnginePreviewMetal::printPerformance() const {
    const auto lookup = stateLookupInfo();
    std::fprintf(stderr,
        "[MetalStateLookupPerformance] schema=%u requested=%u depthRequests=%llu depthHits=%llu "
        "depthSlowRequests=%llu depthConfirmedUpdates=%llu samplerRequests=%llu samplerPrimaryHits=%llu "
        "samplerSecondaryHits=%llu samplerSlowRequests=%llu samplerConfirmedUpdates=%llu "
        "depthLastAppliedFrame=%llu samplerLastAppliedFrame=%llu lastAppliedFrame=%llu "
        "completedFrames=%llu encodingFrame=%llu frameOpen=%u\n",
        lookup.schema, unsigned(lookup.requested), lookup.depthRequests, lookup.depthHits,
        lookup.depthSlowRequests, lookup.depthConfirmedUpdates, lookup.samplerRequests,
        lookup.samplerPrimaryHits, lookup.samplerSecondaryHits, lookup.samplerSlowRequests,
        lookup.samplerConfirmedUpdates, lookup.depthLastAppliedFrame, lookup.samplerLastAppliedFrame,
        lookup.lastAppliedFrame, lookup.completedFrames, lookup.encodingFrame, unsigned(lookup.frameOpen));
    const auto helper = inactiveHelperBindInfo();
    MetalInactiveHelperBindSlotInfo helperTotals;
    for (const auto &slot : helper.helpers) {
        helperTotals.reachedSites += slot.reachedSites;
        helperTotals.skippedKnownInactive += slot.skippedKnownInactive;
        helperTotals.boundKnownActive += slot.boundKnownActive;
        helperTotals.boundUnknown += slot.boundUnknown;
        helperTotals.completedBindings += slot.completedBindings;
        helperTotals.uploads += slot.uploads;
        helperTotals.cacheSkips += slot.cacheSkips;
        helperTotals.otherDelta += slot.otherDelta;
    }
    std::fprintf(stderr,
        "[MetalInactiveHelperBindsPerformance] requested=%u reachedSites=%llu skippedKnownInactive=%llu "
        "boundKnownActive=%llu boundUnknown=%llu completedBindings=%llu uploads=%llu cacheSkips=%llu "
        "otherDelta=%llu lastAppliedFrame=%llu encodingFrame=%llu frameOpen=%u\n",
        unsigned(helper.requested), helperTotals.reachedSites, helperTotals.skippedKnownInactive,
        helperTotals.boundKnownActive, helperTotals.boundUnknown, helperTotals.completedBindings,
        helperTotals.uploads, helperTotals.cacheSkips, helperTotals.otherDelta,
        helper.lastAppliedFrame, helper.encodingFrame, unsigned(helper.frameOpen));
    for (unsigned h = 0; h < helper.helpers.size(); ++h) {
        const auto &slot = helper.helpers[h];
        std::fprintf(stderr,
            "[MetalInactiveHelperBindSlot] requested=%u helper=%u reachedSites=%llu skippedKnownInactive=%llu "
            "boundKnownActive=%llu boundUnknown=%llu completedBindings=%llu uploads=%llu cacheSkips=%llu otherDelta=%llu\n",
            unsigned(helper.requested), h, slot.reachedSites, slot.skippedKnownInactive,
            slot.boundKnownActive, slot.boundUnknown, slot.completedBindings, slot.uploads, slot.cacheSkips, slot.otherDelta);
    }
    const auto &dirtyBloom = impl_->logicalBloomDirtyCounters;
    std::fprintf(stderr,
                 "[MetalLogicalBloomDirtyPerformance] requested=%u calls=%llu reuses=%llu fullConversions=%llu "
                 "partialConversions=%llu conversionPixels=%llu fullEquivalentPixels=%llu fallbacks=%llu\n",
                 unsigned(dirtyBloom.requested), dirtyBloom.calls, dirtyBloom.reuses, dirtyBloom.fullConversions,
                 dirtyBloom.partialConversions, dirtyBloom.conversionPixels,
                 dirtyBloom.fullEquivalentPixels, dirtyBloom.fallbacks);
    auto printPrefix = [](const char *tag, const MetalVertexPrefixInfo &prefix, unsigned bytes) {
        std::fprintf(stderr,
                 "[%s] requested=%u calls=%llu eligibleDraws=%llu appliedDraws=%llu "
                 "fullCalls=%llu skinningFallbacks=%llu rangeFallbacks=%llu programFallbacks=%llu "
                 "qualifiedPrograms=%llu fullPrograms=%llu compactUploads=%llu compactHits=%llu "
                 "fullUploads=%llu fullHits=%llu uploadedBytes=%llu prefixBytes=%u "
                 "compactUploadedBytes=%llu fullUploadedBytes=%llu otherPrefixCalls=%llu "
                 "otherPrefixUploads=%llu otherPrefixHits=%llu otherPrefixPrograms=%llu "
                 "otherPrefixUploadedBytes=%llu\n",
                 tag, unsigned(prefix.requested), prefix.calls, prefix.eligibleDraws, prefix.appliedDraws,
                 prefix.fullCalls, prefix.skinningFallbacks, prefix.rangeFallbacks, prefix.programFallbacks,
                 prefix.qualifiedPrograms, prefix.fullPrograms, prefix.compactUploads, prefix.compactHits,
                 prefix.fullUploads, prefix.fullHits, prefix.uploadedBytes, bytes,
                 prefix.compactUploadedBytes, prefix.fullUploadedBytes, prefix.otherPrefixCalls,
                 prefix.otherPrefixUploads, prefix.otherPrefixHits, prefix.otherPrefixPrograms,
                 prefix.otherPrefixUploadedBytes);
    };
    printPrefix("MetalVertexPrefixPerformance", impl_->vertexPrefixCounters, 1024);
    printPrefix("MetalVertexPrefix128Performance", impl_->vertexPrefix128Counters, 2048);
    const auto &bank = impl_->fragmentBankCounters;
    std::fprintf(stderr,
                 "[MetalFragmentBankPerformance] requested=%u calls=%llu compactCalls=%llu fullCalls=%llu "
                 "compactUploads=%llu fullUploads=%llu compactHits=%llu fullHits=%llu uploadedBytes=%llu "
                 "qualifiedShaders=%llu fullShaders=%llu\n", unsigned(bank.requested), bank.calls,
                 bank.compactCalls, bank.fullCalls, bank.compactUploads, bank.fullUploads,
                 bank.compactHits, bank.fullHits, bank.uploadedBytes, bank.qualifiedShaders, bank.fullShaders);
    const auto &arena = impl_->vertexConstantArena.stats;
    std::fprintf(stderr,
                 "[MetalVertexConstantArenaPerformance] requested=%u cacheRequested=%u cacheEffective=%u "
                 "cacheComparisons=%llu cacheCompareBytes=%llu arenaReuseHits=%llu legacyReuseHits=%llu "
                 "applied=%llu largeCalls=%llu "
                 "legacyCalls=%llu legacyUploads=%llu legacyHits=%llu copyBytes=%llu "
                 "pagesAllocated=%llu pagesReused=%llu capFallbacks=%llu allocationFallbacks=%llu "
                 "activeBytes=%llu inFlightBytes=%llu poolBytes=%llu ownedBytes=%llu peakOwnedBytes=%llu "
                 "capBytes=%llu pageBytes=%llu completedPages=%llu discardedPages=%llu\n",
                 unsigned(arena.requested), unsigned(arena.cacheRequested), unsigned(arena.cacheEffective),
                 arena.cacheComparisons, arena.cacheCompareBytes, arena.arenaReuseHits, arena.legacyReuseHits,
                 arena.appliedBindings, arena.largeCalls,
                 arena.legacyCalls, arena.legacyUploads, arena.legacyHits, arena.copyBytes,
                 arena.pagesAllocated, arena.pagesReused, arena.capFallbacks, arena.allocationFallbacks,
                 arena.activeBytes, arena.inFlightBytes, arena.poolBytes, arena.ownedBytes,
                 arena.peakOwnedBytes, arena.capBytes, arena.pageBytes, arena.completedPages, arena.discardedPages);
    const auto &clear = impl_->adjacentClearCounters;
    std::fprintf(stderr,
                 "[MetalAdjacentClearPerformance] requested=%u effective=%u adjacentPairs=%llu "
                 "deferred=%llu fused=%llu fusedAttachments=%llu color=%llu depth=%llu stencil=%llu "
                 "fallback=%llu ineligible=%llu barrier=%llu growth=%llu attachment=%llu drawEnd=%llu "
                 "lastFrame=%llu\n",
                 unsigned(clear.requested), unsigned(clear.fusedEvents != 0), clear.adjacentPairs,
                 clear.deferredEvents, clear.fusedEvents, clear.fusedAttachments, clear.fusedColor,
                 clear.fusedDepth, clear.fusedStencil, clear.fallbackEvents, clear.ineligibleFallbacks,
                 clear.barrierFallbacks, clear.growthFallbacks, clear.attachmentFallbacks,
                 clear.drawEndFallbacks, clear.lastFrameId);
    std::fprintf(stderr,
                 "[MetalCalibrationPerformance] requested=%u passes=%llu dontCarePasses=%llu lastFrame=%llu\n",
                 unsigned(impl_->calibrationDontCare), impl_->calibrationPasses,
                 impl_->calibrationDontCarePasses, impl_->calibrationFrameId);
    const auto &mrt = impl_->nativeDisplayMrtCounters;
    const auto &original10Mrt = impl_->original10DisplayMrtCounters;
    std::fprintf(stderr,
        "[MetalOriginal10DisplayMrtPerformance] requested=%u deviceSupported=%u calls=%llu eligible=%llu "
        "applied=%llu nativePasses=%llu nativeDraws=%llu fallbacks=%llu precisionFallbacks=%llu "
        "deviceFallbacks=%llu settingsFallbacks=%llu gammaFallbacks=%llu layoutFallbacks=%llu "
        "textureFallbacks=%llu queryFallbacks=%llu pipelineFallbacks=%llu lastFrame=%llu "
        "renderExtentsMatch=%u source=%ux%u calibrated=%ux%u drawable=%ux%u "
        "viewBacking=%.3fx%.3f childBacking=%.3fx%.3f childOrigin=%.3f,%.3f\n",
        unsigned(original10Mrt.requested), unsigned(original10Mrt.deviceSupported), original10Mrt.calls,
        original10Mrt.eligible, original10Mrt.applied, original10Mrt.nativePasses, original10Mrt.nativeDraws,
        original10Mrt.fallbacks, original10Mrt.precisionFallbacks, original10Mrt.deviceFallbacks,
        original10Mrt.settingsFallbacks, original10Mrt.gammaFallbacks, original10Mrt.layoutFallbacks,
        original10Mrt.textureFallbacks, original10Mrt.queryFallbacks, original10Mrt.pipelineFallbacks,
        original10Mrt.lastAppliedFrameId, unsigned(original10Mrt.lastRenderExtentsMatch),
        original10Mrt.sourceWidth, original10Mrt.sourceHeight,
        original10Mrt.calibratedWidth, original10Mrt.calibratedHeight,
        original10Mrt.drawableWidth, original10Mrt.drawableHeight,
        original10Mrt.viewBackingWidth, original10Mrt.viewBackingHeight,
        original10Mrt.childBackingWidth, original10Mrt.childBackingHeight,
        original10Mrt.childBackingX, original10Mrt.childBackingY);
    std::fprintf(stderr,
                 "[MetalNativeDisplayMrtPerformance] requested=%u calls=%llu eligible=%llu applied=%llu "
                 "nativePasses=%llu lastFrame=%llu settingsFallbacks=%llu gammaFallbacks=%llu "
                 "layoutFallbacks=%llu textureFallbacks=%llu queryFallbacks=%llu pipelineFallbacks=%llu "
                 "layoutOneToOne=%u viewBacking=%.3fx%.3f childBacking=%.3fx%.3f childOrigin=%.3f,%.3f drawable=%ux%u\n",
                 unsigned(mrt.requested), mrt.calls, mrt.eligible, mrt.applied, mrt.nativePasses, mrt.lastFrameId,
                 mrt.settingsFallbacks, mrt.gammaFallbacks, mrt.layoutFallbacks, mrt.textureFallbacks,
                 mrt.queryFallbacks, mrt.pipelineFallbacks, unsigned(mrt.lastLayoutOneToOne),
                 mrt.viewBackingWidth, mrt.viewBackingHeight, mrt.childBackingWidth, mrt.childBackingHeight,
                 mrt.childBackingX, mrt.childBackingY,
                 mrt.drawableWidth, mrt.drawableHeight);
    const auto partialStencil = inEncoderPartialStencilInfo();
    std::fprintf(stderr,
        "[MetalInEncoderPartialStencilClearPerformance] requested=%u calls=%llu exactFlag32Calls=%llu "
        "eligible=%llu applied=%llu helperDraws=%llu fallbacks=%llu "
        "fallbackFlags=%llu fallbackPolicy=%llu fallbackQuery=%llu fallbackNoEncoder=%llu "
        "fallbackMissing=%llu fallbackGrowthOrOverflow=%llu fallbackEmpty=%llu fallbackFull=%llu fallbackNonfiniteDepth=%llu "
        "fallbackIdentity=%llu fallbackShape=%llu fallbackPreflight=%llu "
        "sameEncoderApplications=%llu sameCommandApplications=%llu newEncoderDelta=%llu newSubmittedDelta=%llu "
        "lastAppliedFrame=%llu encodingFrame=%llu frameOpen=%u lastEncoderGeneration=%llu "
        "lastEncoderBefore=%llu lastEncoderAfter=%llu lastCommandBefore=%llu lastCommandAfter=%llu "
        "lastColorResource=%llu lastDepthResource=%llu width=%u height=%u lastScissorX=%u lastScissorY=%u lastScissorWidth=%u lastScissorHeight=%u lastDepthBits=%u dispatchedWorldClearOnly=1 afterFullMissOnly=1 baselineAlreadyDraws=1\n",
        unsigned(partialStencil.requested), partialStencil.calls, partialStencil.exactFlag32Calls, partialStencil.eligible,
        partialStencil.applied, partialStencil.helperDraws, partialStencil.fallbacks, partialStencil.fallbackFlags,
        partialStencil.fallbackPolicy, partialStencil.fallbackQuery, partialStencil.fallbackNoEncoder,
        partialStencil.fallbackMissing, partialStencil.fallbackGrowthOrOverflow, partialStencil.fallbackEmpty, partialStencil.fallbackFull, partialStencil.fallbackNonfiniteDepth,
        partialStencil.fallbackIdentity, partialStencil.fallbackShape, partialStencil.fallbackPreflight,
        partialStencil.sameEncoderApplications, partialStencil.sameCommandApplications,
        partialStencil.newEncoderDelta, partialStencil.newSubmittedDelta, partialStencil.lastAppliedFrame,
        partialStencil.encodingFrame, unsigned(partialStencil.frameOpen), partialStencil.lastEncoderGeneration,
        partialStencil.lastEncoderBefore, partialStencil.lastEncoderAfter, partialStencil.lastCommandBefore,
        partialStencil.lastCommandAfter, partialStencil.lastColorResource, partialStencil.lastDepthResource,
        partialStencil.width, partialStencil.height, partialStencil.lastScissorX, partialStencil.lastScissorY,
        partialStencil.lastScissorWidth, partialStencil.lastScissorHeight, partialStencil.lastDepthBits);
    const auto inEncoder = inEncoderStencilInfo();
    std::fprintf(stderr,
        "[MetalInEncoderStencilClearPerformance] requested=%u calls=%llu exactFlag32Calls=%llu "
        "eligible=%llu applied=%llu helperDraws=%llu fallbacks=%llu "
        "fallbackFlags=%llu fallbackPolicy=%llu fallbackQuery=%llu fallbackNoEncoder=%llu "
        "fallbackMissing=%llu fallbackGrowthOrOverflow=%llu fallbackPartial=%llu "
        "fallbackIdentity=%llu fallbackShape=%llu fallbackPreflight=%llu "
        "sameEncoderApplications=%llu sameCommandApplications=%llu newEncoderDelta=%llu newSubmittedDelta=%llu "
        "lastAppliedFrame=%llu encodingFrame=%llu frameOpen=%u lastEncoderGeneration=%llu "
        "lastEncoderBefore=%llu lastEncoderAfter=%llu lastCommandBefore=%llu lastCommandAfter=%llu "
        "lastColorResource=%llu lastDepthResource=%llu width=%u height=%u dispatchedWorldClearOnly=1\n",
        unsigned(inEncoder.requested), inEncoder.calls, inEncoder.exactFlag32Calls, inEncoder.eligible,
        inEncoder.applied, inEncoder.helperDraws, inEncoder.fallbacks, inEncoder.fallbackFlags,
        inEncoder.fallbackPolicy, inEncoder.fallbackQuery, inEncoder.fallbackNoEncoder,
        inEncoder.fallbackMissing, inEncoder.fallbackGrowthOrOverflow, inEncoder.fallbackPartial,
        inEncoder.fallbackIdentity, inEncoder.fallbackShape, inEncoder.fallbackPreflight,
        inEncoder.sameEncoderApplications, inEncoder.sameCommandApplications,
        inEncoder.newEncoderDelta, inEncoder.newSubmittedDelta, inEncoder.lastAppliedFrame,
        inEncoder.encodingFrame, unsigned(inEncoder.frameOpen), inEncoder.lastEncoderGeneration,
        inEncoder.lastEncoderBefore, inEncoder.lastEncoderAfter, inEncoder.lastCommandBefore,
        inEncoder.lastCommandAfter, inEncoder.lastColorResource, inEncoder.lastDepthResource,
        inEncoder.width, inEncoder.height);
    const auto stencil = preclearStencilInfo();
    std::fprintf(stderr,
        "[MetalPreclearStencilPerformance] requested=%u deferredAllStoreControl=%u "
        "deferredStencilEncoders=%llu finalizedStore=%llu finalizedDontCare=%llu "
        "exceptionStoreFinalizations=%llu shutdownStoreFinalizations=%llu badDeferredOwner=%llu outstandingDeferred=%llu "
        "clearCalls=%llu exactFlag32Calls=%llu eligibleFullMatches=%llu encodedDiscards=%llu "
        "replacementClearsEncoded=%llu replacementEncoderFailures=%llu "
        "fallbackFlags=%llu fallbackPolicy=%llu fallbackQuery=%llu fallbackNoEncoder=%llu "
        "fallbackNotDeferred=%llu fallbackMissing=%llu fallbackGrowthOrOverflow=%llu fallbackPartial=%llu "
        "fallbackIdentity=%llu fallbackShape=%llu fallbackPassAllocation=%llu lastAppliedFrame=%llu "
        "encodingFrame=%llu frameOpen=%u dispatchedWorldClearOnly=1\n",
        unsigned(stencil.requested), unsigned(stencil.deferredAllStoreControl), stencil.deferredStencilEncoders,
        stencil.finalizedStore, stencil.finalizedDontCare, stencil.exceptionStoreFinalizations,
        stencil.shutdownStoreFinalizations, stencil.badDeferredOwner, stencil.outstandingDeferred,
        stencil.clearCalls, stencil.exactFlag32Calls, stencil.eligibleFullMatches, stencil.encodedDiscards,
        stencil.replacementClearsEncoded, stencil.replacementEncoderFailures,
        stencil.fallbackFlags, stencil.fallbackPolicy, stencil.fallbackQuery, stencil.fallbackNoEncoder,
        stencil.fallbackNotDeferred, stencil.fallbackMissing, stencil.fallbackGrowthOrOverflow,
        stencil.fallbackPartial, stencil.fallbackIdentity, stencil.fallbackShape, stencil.fallbackPassAllocation,
        stencil.lastAppliedFrame, stencil.encodingFrame, unsigned(stencil.frameOpen));
    const auto &fetch = impl_->displayFetchCounters;
    std::fprintf(stderr,
                 "[MetalDisplayFetchPerformance] requested=%u calls=%llu eligible=%llu applied=%llu "
                 "nativePasses=%llu nativeDraws=%llu fallbacks=%llu precisionFallbacks=%llu "
                 "deviceFallbacks=%llu settingsFallbacks=%llu gammaFallbacks=%llu textureFallbacks=%llu "
                 "queryFallbacks=%llu pipelineFallbacks=%llu lastAppliedFrame=%llu\n",
                 unsigned(fetch.requested), fetch.calls, fetch.eligible, fetch.applied,
                 fetch.nativePasses, fetch.nativeDraws, fetch.fallbacks, fetch.precisionFallbacks,
                 fetch.deviceFallbacks, fetch.settingsFallbacks, fetch.gammaFallbacks,
                 fetch.textureFallbacks, fetch.queryFallbacks, fetch.pipelineFallbacks,
                 fetch.lastAppliedFrameId);
    const auto &presentCopy = impl_->presentBlitCounters;
    std::fprintf(stderr,
                 "[MetalPresentBlitPerformance] requested=%u attempted=%llu eligible=%llu applied=%llu "
                 "failed=%llu fallbacks=%llu precisionFallbacks=%llu formatFallbacks=%llu extentFallbacks=%llu "
                 "resourceFallbacks=%llu aliasFallbacks=%llu queryFallbacks=%llu gainFallbacks=%llu lastFrame=%llu\n",
                 unsigned(presentCopy.requested), presentCopy.attempted, presentCopy.eligible, presentCopy.applied,
                 presentCopy.failed, presentCopy.fallbacks, presentCopy.precisionFallbacks,
                 presentCopy.formatFallbacks, presentCopy.extentFallbacks, presentCopy.resourceFallbacks,
                 presentCopy.aliasFallbacks, presentCopy.queryFallbacks, presentCopy.gainFallbacks,
                 presentCopy.lastAppliedFrameId);
    std::fprintf(stderr,
                 "[MetalPerformance] frames=%llu draws=%llu rejected=%llu compiled=%llu uploads=%llu "
                 "imageMiB=%zu constants=%llu constantBytes=%llu constantSkips=%llu textureBinds=%llu "
                 "stateBinds=%llu gpuMs=%.3f cpuWaitMs=%.3f drawableWaitMs=%.3f completed=%llu "
                 "contractOffFragments=%llu contractOffHelpers=%llu\n",
                 impl_->frames, impl_->draws, impl_->rejected, impl_->shaderCompiles, impl_->uploads,
                 impl_->imageBytes / (1024 * 1024), impl_->constantUploads, impl_->constantBytes,
                 impl_->constantSkips, impl_->textureBinds, impl_->stateBindings,
                 impl_->timing.gpuMilliseconds, impl_->timing.cpuWaitMilliseconds,
                 impl_->timing.drawableWaitMilliseconds, impl_->timing.completedFrameId,
                 impl_->contractOffFragmentCompiles, impl_->contractOffHelperDefinitions);
    std::fprintf(stderr,
                 "[MetalTexturePerformance] nativeBCRequested=%u nativeBCSupported=%u bc1Uploads=%llu "
                 "bc3Uploads=%llu originalBCBytes=%llu rejectedProofs=%llu "
                 "unsupportedBCShapes=%llu "
                 "imageResidentAllocatedMiB=%zu bcResidentAllocatedMiB=%zu "
                 "losslessOptimizationRequested=%u optimizedImages=%llu optimizedSubresources=%llu\n",
                 unsigned(impl_->nativeBcRequested), unsigned(impl_->nativeBcSupported), impl_->bc1Uploads,
                 impl_->bc3Uploads, impl_->bcUploadBytes, impl_->bcRejectedProofs, impl_->bcUnsupportedShapes,
                 impl_->imageAllocatedBytes / (1024 * 1024), impl_->bcAllocatedBytes / (1024 * 1024),
                 unsigned(impl_->optimizeTextures), impl_->textureOptimizations,
                 impl_->optimizedSubresources);
    std::fprintf(stderr,
                 "[MetalQueryPerformance] coalescingRequested=%u renderEncoders=%llu "
                 "visibilityBuffers=%llu segments=%llu reusedQueryRegions=%llu capacitySplits=%llu\n",
                 unsigned(impl_->coalesceQueries), impl_->queryCounters.renderEncoders,
                 impl_->queryCounters.visibilityBuffers, impl_->queryCounters.segments,
                 impl_->queryCounters.reusedQueryRegions, impl_->queryCounters.capacitySplits);
    std::fprintf(stderr,
                 "[MetalAttachmentPerformance] omitUnusedDepthRequested=%u eligibleDraws=%llu "
                 "omittedDepthDraws=%llu retainedDepthDraws=%llu requiredDepthDraws=%llu "
                 "retainDepthColorRequested=%u retainedColorDraws=%llu retainedColorEncoders=%llu\n",
                 unsigned(impl_->omitUnusedDepth), impl_->attachmentCounters.eligibleDraws,
                 impl_->attachmentCounters.omittedDepthDraws, impl_->attachmentCounters.retainedDepthDraws,
                 impl_->attachmentCounters.requiredDepthDraws, unsigned(impl_->retainDepthColor),
                 impl_->attachmentCounters.retainedColorDraws, impl_->attachmentCounters.retainedColorEncoders);
    if (impl_->profileGeometry) {
        const auto &v = impl_->vertexProfile, &i = impl_->indexProfile;
        // Cache-resident resource API bytes only, not physical residency.
        // Device totals also include allocator overhead, evicted resources
        // retained by commands, textures and other device allocations.
        std::fprintf(stderr,
                     "[MetalGeometryPerformance] cacheOnly=1 policy=map-list-lru deviceCurrentAllocatedBytes=%llu "
                     "vHits=%llu vMisses=%llu vEvictions=%llu vScannedCandidates=%llu "
                     "vEntries=%zu vPeakEntries=%zu vRequestedBytes=%zu vPeakRequestedBytes=%zu "
                     "vResourceAllocatedBytes=%zu vPeakResourceAllocatedBytes=%zu vCullBytes=%zu "
                     "vImmediateMisses=%llu vStoredMisses=%llu vDecodeNs=%llu vUploadNs=%llu "
                     "vEvictionNs=%llu vWorstEvictionNs=%llu vScanNs=%llu vReleaseNs=%llu "
                     "iHits=%llu iMisses=%llu iEvictions=%llu iScannedCandidates=%llu "
                     "iEntries=%zu iPeakEntries=%zu iRequestedBytes=%zu iPeakRequestedBytes=%zu "
                     "iResourceAllocatedBytes=%zu iPeakResourceAllocatedBytes=%zu iCullBytes=%zu iCullUploads=%llu "
                     "iImmediateMisses=%llu iStoredMisses=%llu iSmallMisses=%llu iMediumMisses=%llu "
                     "iLargeMisses=%llu iQuad012023Misses=%llu iQuad012213Misses=%llu "
                     "iDecodeNs=%llu iUploadNs=%llu iEvictionNs=%llu iWorstEvictionNs=%llu "
                     "iScanNs=%llu iReleaseNs=%llu\n",
                     uint64_t(impl_->device.currentAllocatedSize), v.hits, v.misses, v.evictions,
                     v.scannedCandidates, v.entries, v.peakEntries, v.requestedBytes, v.peakRequestedBytes,
                     v.resourceAllocatedBytes, v.peakResourceAllocatedBytes, v.cullBytes, v.immediateMisses, v.storedMisses,
                     v.decodeNs, v.uploadNs, v.evictionNs, v.worstEvictionNs, v.scanNs, v.releaseNs,
                     i.hits, i.misses, i.evictions,
                     i.scannedCandidates, i.entries, i.peakEntries, i.requestedBytes, i.peakRequestedBytes,
                     i.resourceAllocatedBytes, i.peakResourceAllocatedBytes, i.cullBytes, i.cullUploads, i.immediateMisses,
                     i.storedMisses, i.smallMisses, i.mediumMisses, i.largeMisses, i.quad012023Misses,
                     i.quad012213Misses, i.decodeNs, i.uploadNs, i.evictionNs, i.worstEvictionNs,
                     i.scanNs, i.releaseNs);
    }
}
MetalFrameTimings EnginePreviewMetal::timings() const noexcept {
    return impl_->timing;
}
void EnginePreviewMetal::takeCompletedTimings(std::vector<MetalFrameTimings> &output) {
    Impl::StencilExceptionGuard stencilGuard(*impl_);
    // A fatal GPU retirement must not leave the caller's previous successful
    // records in its output vector, where they could be mistaken for this call.
    output.clear();
    impl_->retire(false);
    output.reserve(impl_->completionCount);
    while (impl_->completionCount) {
        output.push_back(impl_->completedTimings[impl_->completionHead]);
        impl_->completionHead = (impl_->completionHead + 1) % impl_->completedTimings.size();
        --impl_->completionCount;
    }
}
void EnginePreviewMetal::waitForGpu() {
    Impl::StencilExceptionGuard stencilGuard(*impl_);
    // _Exit shutdown does not run renderer destructors. Concretize even if
    // this is a partial-frame retire-only drain; do not add an end/commit.
    impl_->finalizeDeferredStencil(false,
        impl_->integrityEpoch && Native::integrityCollectionEpoch() != impl_->integrityEpoch
            ? Impl::StencilFinalization::shutdown : Impl::StencilFinalization::boundary);
    if (impl_->integrityEpoch && impl_->encodeFrameActive &&
        Native::integrityCollectionEpoch() != impl_->integrityEpoch)
        impl_->encodeIntegrity.cancel();
    if (impl_->frameOpen)
        impl_->retire(true);
    else
        impl_->submit();
}
void EnginePreviewMetal::submitToGpu() {
    Impl::StencilExceptionGuard stencilGuard(*impl_);
    if (impl_->frameOpen)
        throw std::logic_error("Cannot submit an incomplete guest frame");
    impl_->submit(false);
}
void EnginePreviewMetal::setDiagnostics(bool enabled) {
    impl_->diagnostics = enabled;
}
void EnginePreviewMetal::inspectNextWorldFrame() {
    impl_->inspect = true;
}
} // namespace DarkRecomp
