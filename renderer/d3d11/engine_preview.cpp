#include "engine_preview.h"
#include "power_ring_overlay.h"
#include "stall_profile_d3d11.h"
#include "renderer/engine/engine_performance.h"
#include "runtime/native/graphics_settings.h"
#include "runtime/native/startup_trace.h"
#include "renderer/engine/prompt_icons.h"
#include "renderer/engine/prompt_layout.h"
#include "renderer/engine/subtitle_font.h"
#include "renderer/engine/display_layout.h"
#include "renderer/engine/video_layout.h"
#include "runtime/native/input.h"
#include <d3dcompiler.h>
#include <xmmintrin.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>

namespace DarkRecomp {
namespace {
void check(HRESULT result, const char* operation) {
    if (SUCCEEDED(result)) return;
    char error[180];
    std::snprintf(error, sizeof(error), "Engine preview %s failed: 0x%08X", operation, unsigned(result));
    throw std::runtime_error(error);
}
// McDonald GDC12: UpdateSubresource costs more CPU than Map/Unmap on dynamic
// buffers. Preview constant uploads use DISCARD mapping.
void updateConstants(ID3D11DeviceContext* context,ID3D11Buffer* buffer,const void* data,size_t bytes) {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    check(stallProfileMap(context,buffer,0,D3D11_MAP_WRITE_DISCARD,0,&mapped,
                         "preview constants Map"),"preview constant map");
    std::memcpy(mapped.pData,data,bytes);
    context->Unmap(buffer,0);
}
using Native::rgba8From10;
constexpr char shader[] = R"(
cbuffer Transform : register(b0) { row_major float4x4 projection; };
struct Input { float3 position : POSITION; float2 uv : TEXCOORD0; float4 color : COLOR0; };
struct Fragment { float4 position : SV_POSITION; float2 uv : TEXCOORD0; float4 color : COLOR0; };
Fragment vertexMain(Input v) {
    Fragment o; o.position = mul(float4(v.position, 1), projection);
    o.uv = v.uv; o.color = v.color; return o;
}
Texture2D<float> alphaImage : register(t0);
SamplerState imageSampler : register(s0);
float4 pixelMain(Fragment f) : SV_TARGET {
    return float4(f.color.rgb, f.color.a * alphaImage.Sample(imageSampler, f.uv));
}
Texture2D<float2> chromaImage : register(t1);
Texture2D<float4> colorImage : register(t2);
float4 colorMain(Fragment f) : SV_TARGET {
    return colorImage.Sample(imageSampler, f.uv) * f.color;
}
float4 videoMain(Fragment f) : SV_TARGET {
    // The captured decoder CImage has BE A8L8 bytes V,U. A saved TopCow
    // frame matches FFmpeg's decoded Y and pair-reversed NV12 exactly;
    // host R8G8 preserves these physical bytes, so select logical U,V.
    float y = alphaImage.Sample(imageSampler, f.uv);
    float2 uv = chromaImage.Sample(imageSampler, f.uv).yx - 0.5;
    float3 rgb = y * 1.164 - 0.073035294117647058823529411764044;
    rgb += float3(1.596 * uv.y, -0.391 * uv.x - 0.813 * uv.y, 2.018 * uv.x);
    return float4(saturate(rgb * f.color.rgb), 0);
}
struct Presentation { float4 position : SV_POSITION; float2 uv : TEXCOORD0; };
Presentation presentationVertex(uint id : SV_VertexID) {
    Presentation o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.position = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
Texture2D<float4> presentationImage : register(t3);
Buffer<uint2> displayGammaRamp : register(t4);
cbuffer PresentationSettings : register(b1) { float4 displayTone; };
float displayGammaChannel(float value,uint channel) {
    if(displayTone.z!=0.0) {
        uint q=(uint)(saturate(value)*1023.0+0.5);
        uint2 ramp=displayGammaRamp[(q>>3)*3+channel];
        return saturate((float(ramp.x)+float((q&7)*ramp.y)/8.0)/(64.0*1023.0));
    }
    uint q=(uint)(saturate(value)*255.0+0.5);
    return saturate(float(displayGammaRamp[q*3+channel].x)/(64.0*1023.0));
}
float4 displayGammaPixel(Presentation f) : SV_TARGET {
    // Apply the Xbox LUT to source texels before scaling or post-process AA.
    float4 color=presentationImage.Load(int3(int2(f.position.xy),0));
    color.rgb=float3(displayGammaChannel(color.r,0),displayGammaChannel(color.g,1),displayGammaChannel(color.b,2));
    color.a=1.0;
    return color;
}
float4 gammaTablePixel(Presentation f) : SV_TARGET {
    float value=float(uint(f.position.x))/1023.0;
    return float4(displayGammaChannel(value,0),displayGammaChannel(value,1),displayGammaChannel(value,2),1);
}
Texture2D<float4> calibratedTable : register(t5);
float4 applyGammaTablePixel(Presentation f) : SV_TARGET {
    float3 color=presentationImage.Load(int3(int2(f.position.xy),0)).rgb;
    uint3 q=uint3(saturate(color)*1023.0+0.5);
    return float4(calibratedTable.Load(int3(q.r,0,0)).r,calibratedTable.Load(int3(q.g,0,0)).g,
                  calibratedTable.Load(int3(q.b,0,0)).b,1);
}
float4 applyDisplayTone(float4 color) {
    if (displayTone.y != 1.0) color.rgb = saturate(color.rgb * displayTone.y);
    return color;
}
float4 presentationPixel(Presentation f) : SV_TARGET {
    return applyDisplayTone(presentationImage.SampleLevel(imageSampler, f.uv, 0));
}
// Directional FXAA on the final, display-encoded UNORM image. Measure offsets
// in source texels so resizing and ultrawide output do not change the filter.
float4 antialiasingPixel(Presentation f) : SV_TARGET {
    uint width, height;
    presentationImage.GetDimensions(width, height);
    float2 texel = 1.0 / float2(width, height);
    float4 center = presentationImage.SampleLevel(imageSampler, f.uv, 0);
    float3 nw = presentationImage.SampleLevel(imageSampler, f.uv + texel * float2(-1,-1), 0).rgb;
    float3 ne = presentationImage.SampleLevel(imageSampler, f.uv + texel * float2( 1,-1), 0).rgb;
    float3 sw = presentationImage.SampleLevel(imageSampler, f.uv + texel * float2(-1, 1), 0).rgb;
    float3 se = presentationImage.SampleLevel(imageSampler, f.uv + texel * float2( 1, 1), 0).rgb;
    const float3 luma = float3(0.299, 0.587, 0.114);
    float m = dot(center.rgb, luma);
    float a = dot(nw, luma), b = dot(ne, luma), c = dot(sw, luma), d = dot(se, luma);
    float low = min(m, min(min(a,b), min(c,d)));
    float high = max(m, max(max(a,b), max(c,d)));
    // Preserve flat areas and very low contrast detail exactly.
    if (high - low < max(1.0/32.0, high * (1.0/8.0))) return applyDisplayTone(center);
    float2 direction = float2((c+d)-(a+b), (a+c)-(b+d));
    float reduction = max((a+b+c+d) * (1.0/32.0), 1.0/128.0);
    direction = clamp(direction / (min(abs(direction.x), abs(direction.y)) + reduction), -8.0, 8.0) * texel;
    float3 inner = 0.5 * (
        presentationImage.SampleLevel(imageSampler, f.uv - direction / 6.0, 0).rgb +
        presentationImage.SampleLevel(imageSampler, f.uv + direction / 6.0, 0).rgb);
    float3 outer = inner * 0.5 + 0.25 * (
        presentationImage.SampleLevel(imageSampler, f.uv - direction * 0.5, 0).rgb +
        presentationImage.SampleLevel(imageSampler, f.uv + direction * 0.5, 0).rgb);
    float filteredLuma = dot(outer, luma);
    return applyDisplayTone(float4(filteredLuma < low || filteredLuma > high ? inner : outer, center.a));
}
)";
}

EnginePreviewD3D11::EnginePreviewD3D11(ID3D11Device* device, ID3D11DeviceContext* context, IDXGISwapChain* swapChain,
                                     uint32_t renderWidth, uint32_t renderHeight, uint32_t scale,
                                     bool highPrecisionDisplay, bool stretchToFill,
                                     const std::function<void()>& startup, unsigned shaderWorkers)
    : device_(device), context_(context), swapChain_(swapChain),highPrecisionDisplay_(highPrecisionDisplay),
      stretchToFill_(stretchToFill) {
    if (!device || !context || !swapChain) throw std::invalid_argument("Engine preview requires initialized display");
    if (scale<1 || scale>3) throw std::invalid_argument("World render scale must be between one and three");
    if (startup) startup();
    Ptr<ID3D11Texture2D> back;
    check(swapChain_->GetBuffer(0, IID_PPV_ARGS(&back)), "GetBuffer");
    D3D11_TEXTURE2D_DESC desc{}; back->GetDesc(&desc);
    if (renderWidth && renderHeight) { desc.Width = renderWidth; desc.Height = renderHeight; }
    width_ = desc.Width; height_ = desc.Height;
    if(highPrecisionDisplay_)desc.Format=DXGI_FORMAT_R10G10B10A2_UNORM;
    targetFormat_ = desc.Format;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE; desc.MiscFlags = 0;
    check(device_->CreateTexture2D(&desc, nullptr, &target_), "create target");
    check(device_->CreateRenderTargetView(target_.Get(), nullptr, &rtv_), "create target view");
    check(device_->CreateShaderResourceView(target_.Get(), nullptr, &presentationSource_), "create presentation source");
    desc.BindFlags = 0; desc.Usage = D3D11_USAGE_STAGING; desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    check(device_->CreateTexture2D(&desc, nullptr, &staging_), "create readback");
    if (startup) startup();
    Ptr<ID3DBlob> vertex, pixel, errors;
    constexpr UINT kCompileFlags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3;
    HRESULT hr = D3DCompile(shader, sizeof(shader)-1, "engine_text_preview", nullptr, nullptr,
                           "vertexMain", "vs_5_0", kCompileFlags, 0, &vertex, &errors);
    if (FAILED(hr) && errors) std::fprintf(stderr, "%s\n", static_cast<const char*>(errors->GetBufferPointer()));
    check(hr, "compile vertex shader");
    check(D3DCompile(shader, sizeof(shader)-1, "engine_text_preview", nullptr, nullptr,
                    "pixelMain", "ps_5_0", kCompileFlags, 0, &pixel, &errors), "compile pixel shader");
    check(device_->CreateVertexShader(vertex->GetBufferPointer(), vertex->GetBufferSize(), nullptr, &vs_), "create vertex shader");
    check(device_->CreatePixelShader(pixel->GetBufferPointer(), pixel->GetBufferSize(), nullptr, &ps_), "create pixel shader");
    if (startup) startup();
    pixel.Reset(); errors.Reset();
    check(D3DCompile(shader, sizeof(shader)-1, "engine_video_preview", nullptr, nullptr,
                    "videoMain", "ps_5_0", kCompileFlags, 0, &pixel, &errors), "compile video shader");
    check(device_->CreatePixelShader(pixel->GetBufferPointer(), pixel->GetBufferSize(), nullptr, &videoPs_), "create video shader");
    if (startup) startup();
    pixel.Reset(); errors.Reset();
    check(D3DCompile(shader, sizeof(shader)-1, "engine_color_preview", nullptr, nullptr,
                    "colorMain", "ps_5_0", kCompileFlags, 0, &pixel, &errors), "compile color shader");
    check(device_->CreatePixelShader(pixel->GetBufferPointer(), pixel->GetBufferSize(), nullptr, &colorPs_), "create color shader");
    if (startup) startup();
    D3D11_INPUT_ELEMENT_DESC elements[] = {
        {"POSITION",0,DXGI_FORMAT_R32G32B32_FLOAT,0,0,D3D11_INPUT_PER_VERTEX_DATA,0},
        {"TEXCOORD",0,DXGI_FORMAT_R32G32_FLOAT,0,12,D3D11_INPUT_PER_VERTEX_DATA,0},
        {"COLOR",0,DXGI_FORMAT_R32G32B32A32_FLOAT,0,20,D3D11_INPUT_PER_VERTEX_DATA,0}
    };
    static_assert(sizeof(SimpleVertex) == 36);
    check(device_->CreateInputLayout(elements, 3, vertex->GetBufferPointer(), vertex->GetBufferSize(), &layout_), "create vertex layout");
    D3D11_BUFFER_DESC buffer{}; buffer.ByteWidth = 64; buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    buffer.Usage = D3D11_USAGE_DYNAMIC; buffer.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    check(device_->CreateBuffer(&buffer, nullptr, &constants_), "create matrix buffer");
    buffer.ByteWidth = 16;
    check(device_->CreateBuffer(&buffer, nullptr, &presentationConstants_), "create presentation settings buffer");
    D3D11_BUFFER_DESC gammaBuffer{};
    gammaBuffer.ByteWidth=sizeof(Native::DisplayGamma{}.entries);
    gammaBuffer.Usage=D3D11_USAGE_DEFAULT;gammaBuffer.BindFlags=D3D11_BIND_SHADER_RESOURCE;
    check(device_->CreateBuffer(&gammaBuffer,nullptr,&displayGammaBuffer_),"create display gamma buffer");
    D3D11_SHADER_RESOURCE_VIEW_DESC gammaView{};
    gammaView.Format=DXGI_FORMAT_R32G32_UINT;gammaView.ViewDimension=D3D11_SRV_DIMENSION_BUFFER;
    gammaView.Buffer.NumElements=768;
    check(device_->CreateShaderResourceView(displayGammaBuffer_.Get(),&gammaView,&displayGammaView_),"create display gamma view");
    // Worst-case single immediate mesh: 16384 vertices (36 bytes each) and
    // 49152 indices. One DISCARD upload per mesh avoids per-frame kernel
    // allocations while keeping each draw's contents independent.
    D3D11_BUFFER_DESC dynamicDesc{};
    dynamicDesc.ByteWidth = 16384 * sizeof(SimpleVertex);
    dynamicDesc.Usage = D3D11_USAGE_DYNAMIC; dynamicDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    dynamicDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    check(device_->CreateBuffer(&dynamicDesc, nullptr, &dynamicVB_), "create dynamic VB");
    dynamicDesc.ByteWidth = 49152 * sizeof(uint16_t);
    dynamicDesc.BindFlags = D3D11_BIND_INDEX_BUFFER;
    check(device_->CreateBuffer(&dynamicDesc, nullptr, &dynamicIB_), "create dynamic IB");
    D3D11_BLEND_DESC blend{};
    auto& rt = blend.RenderTarget[0]; rt.BlendEnable = TRUE;
    rt.SrcBlend = D3D11_BLEND_SRC_ALPHA; rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA; rt.BlendOp = D3D11_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D11_BLEND_ONE; rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA; rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    check(device_->CreateBlendState(&blend, &blend_), "create blending");
    D3D11_DEPTH_STENCIL_DESC depth{}; depth.DepthFunc = D3D11_COMPARISON_ALWAYS;
    check(device_->CreateDepthStencilState(&depth, &depth_), "create depth state");
    D3D11_RASTERIZER_DESC raster{}; raster.FillMode = D3D11_FILL_SOLID; raster.CullMode = D3D11_CULL_NONE; raster.DepthClipEnable = TRUE;
    check(device_->CreateRasterizerState(&raster, &raster_), "create raster state");
    D3D11_SAMPLER_DESC sampler{}; sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler.MaxLOD = D3D11_FLOAT32_MAX; sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
    check(device_->CreateSamplerState(&sampler, &sampler_), "create sampler");
    sampler.MaxLOD=0;sampler.Filter=D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    if(FAILED(device_->CreateSamplerState(&sampler,&subtitleSampler_)))
        std::fputs("[SubtitleFont] GPU sampler unavailable; retaining original\n",stderr);
    vertex.Reset(); pixel.Reset();
    check(D3DCompile(shader, sizeof(shader)-1, "presentation", nullptr, nullptr,
                    "presentationVertex", "vs_5_0", kCompileFlags, 0, &vertex, nullptr), "compile presentation vertex");
    check(D3DCompile(shader, sizeof(shader)-1, "presentation", nullptr, nullptr,
                    "presentationPixel", "ps_5_0", kCompileFlags, 0, &pixel, nullptr), "compile presentation pixel");
    check(device_->CreateVertexShader(vertex->GetBufferPointer(), vertex->GetBufferSize(), nullptr, &presentationVs_), "create presentation vertex");
    check(device_->CreatePixelShader(pixel->GetBufferPointer(), pixel->GetBufferSize(), nullptr, &presentationPs_), "create presentation pixel");
    if (startup) startup();
    pixel.Reset();errors.Reset();
    check(D3DCompile(shader,sizeof(shader)-1,"display_gamma",nullptr,nullptr,
                    "displayGammaPixel","ps_5_0",kCompileFlags,0,&pixel,&errors),"compile display gamma shader");
    check(device_->CreatePixelShader(pixel->GetBufferPointer(),pixel->GetBufferSize(),nullptr,&displayGammaPs_),"create display gamma shader");
    auto compileGammaStage=[&](const char* entry,Ptr<ID3D11PixelShader>& stage) {
        pixel.Reset();errors.Reset();
        check(D3DCompile(shader,sizeof(shader)-1,"display_gamma",nullptr,nullptr,entry,"ps_5_0",kCompileFlags,0,&pixel,&errors),entry);
        check(device_->CreatePixelShader(pixel->GetBufferPointer(),pixel->GetBufferSize(),nullptr,&stage),entry);
    };
    compileGammaStage("gammaTablePixel",gammaTablePs_);
    compileGammaStage("applyGammaTablePixel",applyGammaTablePs_);
    if (startup) startup();
    pixel.Reset(); errors.Reset();
    hr = D3DCompile(shader, sizeof(shader)-1, "presentation", nullptr, nullptr,
                    "antialiasingPixel", "ps_5_0", kCompileFlags, 0, &pixel, &errors);
    if (FAILED(hr) && errors) std::fprintf(stderr, "%s\n", static_cast<const char*>(errors->GetBufferPointer()));
    check(hr, "compile FXAA pixel shader");
    check(device_->CreatePixelShader(pixel->GetBufferPointer(), pixel->GetBufferSize(), nullptr, &antialiasingPs_), "create FXAA pixel shader");
    if (startup) startup();
    Native::StartupTrace::mark("world-renderer.begin");
    world_=std::make_unique<WorldRendererD3D11>(device,context,scale,startup,shaderWorkers);
    Native::StartupTrace::mark("world-renderer.end");
    world_->setSubtitleRenderHeight(height_);
    Native::StartupTrace::mark("engine-preview-initial-render.begin");
    if (startup) startup();
    render({});
    if (startup) startup();
    Native::StartupTrace::mark("engine-preview-initial-render.end");
}

void EnginePreviewD3D11::configureTextureMods(const TextureMods::Config& config) {
    if(frameOpen_)throw std::logic_error("Texture packs require a completed frame boundary");
    world_->configureTextureMods(config);
}
bool EnginePreviewD3D11::resizeRenderTarget(uint32_t width,uint32_t height,uint32_t scale) {
    Native::StallProfiler::Scope stallRender(Native::StallProfiler::Section::Rendering, "EnginePreviewD3D11::resizeRenderTarget");
    if(frameOpen_)throw std::logic_error("Cannot resize an unfinished preview frame");
    if(scale<1 || scale>3 || !width || !height ||
       width>D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || height>D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        throw std::invalid_argument("Invalid preview render size or scale");
    const auto previousScale=world_->renderScale();
    if(width_%previousScale || height_%previousScale || width%scale || height%scale ||
       width/scale!=width_/previousScale || height/scale!=height_/previousScale)
        throw std::invalid_argument("Live resizing must preserve logical guest dimensions");
    world_->requireResizeBoundary();
    if(width==width_ && height==height_ && scale==previousScale)return false;
    if(!targetMaterialized_ && directWorldSource_)materializeWorldTarget();
    context_->ClearState();world_->invalidateBindings();
    // Prepare the preview target and all of its views before changing world
    // scale. After world migration commits, only nonthrowing owner moves remain.
    auto target=world_->resizedTexture(target_.Get(),width,height);
    Ptr<ID3D11RenderTargetView> rtv;
    Ptr<ID3D11ShaderResourceView> presentationSource;
    Ptr<ID3D11Texture2D> staging;
    check(device_->CreateRenderTargetView(target.Get(),nullptr,&rtv),"resized target view");
    check(device_->CreateShaderResourceView(target.Get(),nullptr,&presentationSource),"resized presentation source");
    D3D11_TEXTURE2D_DESC desc{};target->GetDesc(&desc);
    desc.BindFlags=desc.MiscFlags=0;desc.Usage=D3D11_USAGE_STAGING;desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    check(device_->CreateTexture2D(&desc,nullptr,&staging),"resized readback");
    Ptr<ID3D11Texture2D> calibrated,calibratedStaging;
    Ptr<ID3D11ShaderResourceView> calibratedSource;
    Ptr<ID3D11RenderTargetView> calibratedTarget;
    if(displayGamma_) {
        // Calibration allocations belong to the same resize transaction. An
        // allocation failure must leave the previous F6 output usable.
        target->GetDesc(&desc);desc.Format=DXGI_FORMAT_R10G10B10A2_UNORM;
        check(device_->CreateTexture2D(&desc,nullptr,&calibrated),"resized calibrated image");
        check(device_->CreateShaderResourceView(calibrated.Get(),nullptr,&calibratedSource),"resized calibrated source");
        check(device_->CreateRenderTargetView(calibrated.Get(),nullptr,&calibratedTarget),"resized calibrated target");
        desc.BindFlags=0;desc.Usage=D3D11_USAGE_STAGING;desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
        check(device_->CreateTexture2D(&desc,nullptr,&calibratedStaging),"resized calibrated readback");
    }
    world_->setRenderScale(scale);
    world_->setSubtitleRenderHeight(height);
    target_=std::move(target);rtv_=std::move(rtv);presentationSource_=std::move(presentationSource);
    staging_=std::move(staging);width_=width;height_=height;
    calibrated_=std::move(calibrated);calibratedStaging_=std::move(calibratedStaging);
    calibratedSource_=std::move(calibratedSource);calibratedTarget_=std::move(calibratedTarget);calibrationDirty_=true;
    directWorldSource_=nullptr;targetMaterialized_=false;
    return true;
}

size_t EnginePreviewD3D11::preloadImage(const std::shared_ptr<const ColorImage>& image) {
    Native::StallProfiler::Scope stallRender(Native::StallProfiler::Section::Rendering, "EnginePreviewD3D11::preloadImage");
    if(frameOpen_)return 0;
    return world_->preloadImage(image);
}
void EnginePreviewD3D11::uploadVideoFrame(const VideoFrame& video) {
    Native::StallProfiler::Scope stallRender(Native::StallProfiler::Section::Rendering, "EnginePreviewD3D11::uploadVideoFrame");
    if (videoTexY_ && videoTexUV_ && videoWidth_ == video.width && videoHeight_ == video.height) {
        context_->UpdateSubresource(videoTexY_.Get(), 0, nullptr, video.luma.data(), video.width, 0);
        context_->UpdateSubresource(videoTexUV_.Get(), 0, nullptr, video.chroma.data(), video.width, 0);
        return;
    }
    D3D11_TEXTURE2D_DESC yDesc{};
    yDesc.Width = video.width; yDesc.Height = video.height;
    yDesc.MipLevels = yDesc.ArraySize = yDesc.SampleDesc.Count = 1;
    yDesc.Format = DXGI_FORMAT_R8_UNORM;
    yDesc.Usage = D3D11_USAGE_DEFAULT; yDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA yData{video.luma.data(), video.width, 0};
    Ptr<ID3D11Texture2D> yTex;
    check(device_->CreateTexture2D(&yDesc, &yData, &yTex), "upload original video plane");
    D3D11_TEXTURE2D_DESC uvDesc{};
    uvDesc.Width = video.width / 2; uvDesc.Height = video.height / 2;
    uvDesc.MipLevels = uvDesc.ArraySize = uvDesc.SampleDesc.Count = 1;
    uvDesc.Format = DXGI_FORMAT_R8G8_UNORM;
    uvDesc.Usage = D3D11_USAGE_DEFAULT; uvDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA uvData{video.chroma.data(), video.width, 0};
    Ptr<ID3D11Texture2D> uvTex;
    check(device_->CreateTexture2D(&uvDesc, &uvData, &uvTex), "upload original video plane");
    Ptr<ID3D11ShaderResourceView> yView, uvView;
    check(device_->CreateShaderResourceView(yTex.Get(), nullptr, &yView), "create video plane view");
    check(device_->CreateShaderResourceView(uvTex.Get(), nullptr, &uvView), "create video plane view");
    videoTexY_ = std::move(yTex); videoTexUV_ = std::move(uvTex);
    videoY_ = std::move(yView); videoUV_ = std::move(uvView);
    videoWidth_ = video.width; videoHeight_ = video.height;
}

EnginePreviewD3D11::CachedColor& EnginePreviewD3D11::colorImage(const std::shared_ptr<const ColorImage>& source) {
    const auto& image=*source;
    if(!image.valid() || image.faces!=1)throw std::invalid_argument("Invalid preview color image");
    if(!colorTextures_.contains(source.get())) {
        constexpr size_t budget=64*1024*1024;
        const unsigned levels=image.authoredMips?unsigned(image.mips.size()+1):1;
        size_t gpuBytes=0;
        for(unsigned mip=0;mip<levels;++mip)gpuBytes+=size_t((std::max)(1u,image.width>>mip))*(std::max)(1u,image.height>>mip)*4;
        auto makeRoom=[&] {
            while((colorBytes_+gpuBytes>budget || colorTextures_.size()>=256) && !colorTextures_.empty()) {
                auto oldest=std::min_element(colorTextures_.begin(),colorTextures_.end(),[](const auto& a,const auto& b){return a.second.used<b.second.used;});
                colorBytes_-=oldest->second.bytes;colorTextures_.erase(oldest);
            }
        };
        if(!image.generatedSubtitleFont)makeRoom();
        D3D11_TEXTURE2D_DESC td{};td.Width=image.width;td.Height=image.height;
        td.MipLevels=levels;td.ArraySize=td.SampleDesc.Count=1;td.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
        td.Usage=D3D11_USAGE_DEFAULT;td.BindFlags=D3D11_BIND_SHADER_RESOURCE;
        Ptr<ID3D11Texture2D> texture;CachedColor cached{source,{},0,gpuBytes,{}};
        check(device_->CreateTexture2D(&td,nullptr,&texture),"upload original color texture");
        for(unsigned mip=image.firstMip;mip<levels;++mip) {
            const auto& pixels=mip?image.mips[mip-1]:image.pixels;
            context_->UpdateSubresource(texture.Get(),mip,nullptr,pixels.data(),(std::max)(1u,image.width>>mip)*4,0);
        }
        check(device_->CreateShaderResourceView(texture.Get(),nullptr,&cached.view),"create color view");
        if(image.firstMip) {
            D3D11_SAMPLER_DESC desc{};sampler_->GetDesc(&desc);desc.MinLOD=float(image.firstMip);
            check(device_->CreateSamplerState(&desc,&cached.sampler),"create resident color sampler");
        }
        if(image.generatedSubtitleFont)makeRoom();
        colorTextures_.emplace(source.get(),std::move(cached));colorBytes_+=gpuBytes;
    }
    auto& cached=colorTextures_.at(source.get());cached.used=++colorUse_;return cached;
}
void EnginePreviewD3D11::render(const std::vector<SimpleMesh>& meshes,Native::PreviewFramePart part) {
    Native::StallProfiler::Scope stallRender(Native::StallProfiler::Section::Rendering, "EnginePreviewD3D11::render");
    if(part.first==frameOpen_)throw std::logic_error("Preview frame parts are out of order");
    if(part.first) {
    const auto previousTextureBudget=world_->textureBudget();
    world_->beginFrame();
    if(world_->textureBudget()!=previousTextureBudget)
        Native::setPreviewTextureBudget(world_->textureBudget());
    if(inspectionPending_) {world_->inspectNextFrame();inspectionPending_=false;}
    worldPresented_=false;
    directWorldSource_=nullptr;
    targetMaterialized_=false;
    targetCleared_=false;
    calibrationDirty_=true;
    // Prompt source is read once per frame: no per-mesh input locks, and all
    // prompt meshes in the frame agree. Each owned draw carries its original
    // HUD/menu context; the same input source feeds the world renderer.
    const auto inputSource=Native::nativeInput().promptSource();
    framePromptSource_ = inputSource==Native::PromptInputSource::KeyboardMouse ? Native::PromptRenderSource::KeyboardMouse :
        inputSource==Native::PromptInputSource::PlayStation ? Native::PromptRenderSource::PlayStation : Native::PromptRenderSource::Controller;
    world_->setPromptSource(framePromptSource_);
    if (framePromptSource_ == Native::PromptRenderSource::KeyboardMouse) {
        static std::atomic<unsigned> sourceLogs{0};
        if (sourceLogs.load() < 4) {
            sourceLogs++;
            std::fprintf(stderr, "[PromptSource] keyboard/mouse frame\n");
        }
    }
    world_->pollHistograms();
    }
    auto ensureTargetCleared = [&] {
        if (!targetCleared_) {
            const float black[] = {0,0,0,1};
            context_->ClearRenderTargetView(rtv_.Get(), black);
            targetCleared_ = true;
        }
    };
    frameOpen_=!part.last;
    const auto promptSource=framePromptSource_;
    auto restoreSimpleState=[&] {
    world_->invalidateBindings();
    ID3D11RenderTargetView* target = rtv_.Get(); context_->OMSetRenderTargets(1, &target, nullptr);
    context_->OMSetBlendState(blend_.Get(), nullptr, ~0u); context_->OMSetDepthStencilState(depth_.Get(), 0);
    context_->RSSetState(raster_.Get());
    D3D11_VIEWPORT vp{0,0,float(width_),float(height_),0,1}; context_->RSSetViewports(1, &vp);
    context_->IASetInputLayout(layout_.Get()); context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vs_.Get(), nullptr, 0); context_->PSSetShader(ps_.Get(), nullptr, 0);
    context_->GSSetShader(nullptr, nullptr, 0); context_->HSSetShader(nullptr, nullptr, 0); context_->DSSetShader(nullptr, nullptr, 0);
    ID3D11Buffer* constant = constants_.Get(); context_->VSSetConstantBuffers(0,1,&constant);
    ID3D11SamplerState* sampler = sampler_.Get(); context_->PSSetSamplers(0,1,&sampler);
    };
    bool simpleStateDirty = true;
    // Each captured draw is its own block last written by the engine thread.
    // Ask for the lines draw() reads one command ahead, while the current
    // draw is being submitted.
    const auto prefetchWorld=[](const Native::WorldDraw& draw) noexcept {
        const auto line=[](const void* address,size_t offset=0) noexcept {
            _mm_prefetch(static_cast<const char*>(address)+offset,_MM_HINT_T0);
        };
        line(&draw);
        line(draw.attributes.data()+92);
        line(draw.constants.vectors.data());
        line(draw.fragmentConstants.data());
        line(draw.textureObjects.data());
        line(draw.samplers.data());
        line(draw.textures.data());
        line(&draw.fogDepthSnapshot);
    };
    const size_t meshCount=meshes.size();
    // The previous command, if it was a world draw that was drawn: a repeat
    // of the same WorldDraw right after it continues its bindings.
    const Native::WorldDraw* drawnWorld=nullptr;
    for (size_t i=0;i<meshCount;++i) {
        const auto& mesh=meshes[i];
        const auto* const previousWorld=drawnWorld;drawnWorld=nullptr;
        if (mesh.world) {
            size_t runEnd=i+1;
            while(runEnd<meshCount && meshes[runEnd].world.get()==mesh.world.get() && meshes[runEnd].repeat) {
                if(runEnd+2<meshCount)
                    _mm_prefetch(reinterpret_cast<const char*>(&meshes[runEnd+2]),_MM_HINT_T0);
                ++runEnd;
            }
            if(runEnd>i+1) {
                if(runEnd<meshCount) {
                    const auto* next=&meshes[runEnd];
                    _mm_prefetch(reinterpret_cast<const char*>(next),_MM_HINT_T0);
                    if(next->world && next->world.get()!=mesh.world.get())prefetchWorld(*next->world);
                }
                const bool anchorContinues=mesh.repeat && previousWorld==mesh.world.get();
                if(world_->drawWorldRun(*mesh.world,mesh.repeat?&mesh.repeat:nullptr,
                                        meshes.data()+i+1,runEnd-(i+1),anchorContinues))
                    drawnWorld=mesh.world.get();
                simpleStateDirty=true;
                i=runEnd-1;
                continue;
            }
            if(const auto* next=(i+1<meshCount)?&meshes[i+1]:nullptr) {
                _mm_prefetch(reinterpret_cast<const char*>(next),_MM_HINT_T0);
                if(next->world && next->world.get()!=mesh.world.get())prefetchWorld(*next->world);
                else if(next->repeat) {
                    _mm_prefetch(reinterpret_cast<const char*>(next->repeat.vertices.get()),_MM_HINT_T0);
                    _mm_prefetch(reinterpret_cast<const char*>(next->repeat.indices.get()),_MM_HINT_T0);
                }
                if(i+2<meshCount) {
                    const auto* next2=&meshes[i+2];
                    _mm_prefetch(reinterpret_cast<const char*>(next2),_MM_HINT_T0);
                    if(next2->repeat.indices)
                        _mm_prefetch(reinterpret_cast<const char*>(next2->repeat.indices.get()),_MM_HINT_T0);
                }
            }
            if(world_->draw(*mesh.world,mesh.repeat?&mesh.repeat:nullptr,mesh.repeat && previousWorld==mesh.world.get()))
                drawnWorld=mesh.world.get();
            else {static unsigned failures=0;if(failures++<20)std::fprintf(stderr,"[EngineWorldDrawRejected] material=%u program=%s flags=%u\n",unsigned(mesh.world->material),mesh.world->fragmentName.c_str(),mesh.world->fragmentFlags);}
            simpleStateDirty = true;continue;
        }
        if(i+1<meshCount) {
            const auto* next=&meshes[i+1];
            _mm_prefetch(reinterpret_cast<const char*>(next),_MM_HINT_T0);
            if(next->world)prefetchWorld(*next->world);
        }
        Native::setRenderSamplePhase(Native::RenderSamplePhase::other);
        if(mesh.displayGamma) {
            if(!displayGamma_ || *displayGamma_!=*mesh.displayGamma) {
                context_->UpdateSubresource(displayGammaBuffer_.Get(),0,nullptr,mesh.displayGamma->entries.data(),0,0);
                gammaTableDirty_=true;
            }
            displayGamma_=mesh.displayGamma;calibrationDirty_=true;
            continue;
        }
        if(mesh.worldQuery) {world_->histogram(mesh.worldQuery,mesh.worldQueryBegin);continue;}
        // Partial clears replace the pipeline; surface growth also unbinds targets.
        if (mesh.worldClear) {world_->clear(*mesh.worldClear);simpleStateDirty=true;continue;}
        if (mesh.worldResolve) {
            if(!targetMaterialized_ && directWorldSource_ && mesh.worldResolve->destination.key()==pendingWorldPresent_.key())
                materializeWorldTarget();
            if(!world_->resolve(*mesh.worldResolve)) {static unsigned failures=0;if(failures++<16)std::fprintf(stderr,"[EngineWorldResolveRejected] flags=%08X destination=%08X format=%u\n",mesh.worldResolve->flags,mesh.worldResolve->destination.object,mesh.worldResolve->destination.format);}
            simpleStateDirty = true;continue;
        }
        if (mesh.worldPresent) {
            ID3D11ShaderResourceView* directView=nullptr;
            if(world_->tryDirectPresent(*mesh.worldPresent,width_,height_,targetFormat_,directView)) {
                pendingWorldPresent_=*mesh.worldPresent;
                directWorldSource_=directView;
                worldPresented_=true;
                targetMaterialized_=false;
                targetCleared_=true;
            } else {
                directWorldSource_=nullptr;
                worldPresented_=world_->present(*mesh.worldPresent,target_.Get());
                targetMaterialized_=worldPresented_;
                if(worldPresented_)targetCleared_=true;
            }
            simpleStateDirty = true;continue;
        }
        const auto promptContext = mesh.promptContext;
        auto projection = mesh.projection;
        if (mesh.vertices.empty() || mesh.indices.empty() || int(bool(mesh.texture)) + int(bool(mesh.video)) + int(bool(mesh.colorTexture)) != 1 ||
            mesh.vertices.size() > 16384 || mesh.indices.size() > 49152)
            throw std::invalid_argument("Invalid preview mesh");
        for (auto index : mesh.indices) if (index >= mesh.vertices.size()) throw std::invalid_argument("Invalid preview index");
        if (!targetMaterialized_ && directWorldSource_) materializeWorldTarget();
        ensureTargetCleared();
        if (simpleStateDirty) { restoreSimpleState(); simpleStateDirty = false; }
        if (isFullscreenVideo(mesh)) {
            const auto fit = presentationRect(mesh.video->width, mesh.video->height, width_, height_, stretchToFill_);
            const D3D11_VIEWPORT viewport{fit.x, fit.y, fit.width, fit.height, 0, 1};
            context_->RSSetViewports(1, &viewport);
            simpleStateDirty = true;
        }
        ID3D11SamplerState* defaultSampler=sampler_.Get();context_->PSSetSamplers(0,1,&defaultSampler);
        std::shared_ptr<const ColorImage> subtitleImage;
        if(mesh.subtitle && subtitleSampler_) {
            const auto factor=Native::subtitleFontRasterScale(height_,Native::graphicsSettings().subtitleScalePercent);
            const std::shared_ptr<const void> source=mesh.colorTexture?
                std::shared_ptr<const void>(mesh.colorTexture):std::shared_ptr<const void>(mesh.texture);
            const bool failed=std::any_of(failedSubtitles_.begin(),failedSubtitles_.end(),
                [&](const auto& entry){return entry.factor==factor && entry.source.lock()==source;});
            if(!failed) {
                if(mesh.colorTexture)subtitleImage=Native::subtitleFontReplacementFor(mesh.textureId,mesh.colorTexture,factor);
                else if(mesh.texture)subtitleImage=Native::subtitleFontReplacementFor(mesh.textureId,mesh.texture,factor);
                if(subtitleImage)try {colorImage(subtitleImage);}
                catch(const std::exception&) {
                    failedSubtitles_[failedSubtitleNext_++%failedSubtitles_.size()]={source,factor};subtitleImage.reset();
                    std::fprintf(stderr,"[SubtitleFont] GPU atlas unavailable id=%u factor=%u; retaining original\n",mesh.textureId,factor);
                }
            }
        }
        if (mesh.video) {
            const auto& video = *mesh.video;
            if (!video.width || !video.height || video.width > 2048 || video.height > 2048 ||
                video.width % 2 || video.height % 2 || video.luma.size() != uint64_t(video.width) * video.height ||
                video.chroma.size() != uint64_t(video.width) * video.height / 2)
                throw std::invalid_argument("Invalid preview video frame");
            if (videoImage_ != mesh.video) {
                uploadVideoFrame(video);
                videoImage_ = mesh.video;
            }
            ID3D11ShaderResourceView* views[]{videoY_.Get(),videoUV_.Get(),nullptr};
            context_->PSSetShaderResources(0,3,views); context_->PSSetShader(videoPs_.Get(),nullptr,0);
            // Original blend factors ONE,ZERO; video shader deliberately outputs alpha zero.
            context_->OMSetBlendState(nullptr,nullptr,~0u);
        } else if (mesh.colorTexture || subtitleImage) {
            // Verified prompt textures resolve to cached native keycap/mouse
            // icons under keyboard/mouse source; anything else (including the
            // controller source) keeps the original artwork and cache entry.
            // The draw's sampled UV bounds travel with the request so wide
            // canvases and atlas tiles keep exact sample behavior instead of
            // stretching or cropping the replacement (look tutorial 64x32).
            std::shared_ptr<const ColorImage> promptIcon;
            if (!subtitleImage && promptSource != Native::PromptRenderSource::Controller && mesh.colorTexture &&
                DarkRecomp::Prompts::buttonFromOriginByte(mesh.colorTexture->promptOrigin) !=
                DarkRecomp::Prompts::Button::Unknown && !mesh.vertices.empty()) {
                float u0 = mesh.vertices[0].uv[0], v0 = mesh.vertices[0].uv[1];
                float u1 = u0, v1 = v0;
                for (const auto& vertex : mesh.vertices) {
                    if (!std::isfinite(vertex.uv[0]) || !std::isfinite(vertex.uv[1])) { u0 = 0; v0 = 0; u1 = 1; v1 = 1; break; }
                    u0 = (std::min)(u0, vertex.uv[0]); v0 = (std::min)(v0, vertex.uv[1]);
                    u1 = (std::max)(u1, vertex.uv[0]); v1 = (std::max)(v1, vertex.uv[1]);
                }
                promptIcon = Native::promptReplacementForUv(mesh.textureId, mesh.colorTexture,
                    promptSource, promptContext, u0, v0, u1, v1);
            } else if(!subtitleImage) {
                promptIcon = Native::promptReplacementFor(mesh.textureId, mesh.colorTexture, promptSource, promptContext);
            }
            const auto& effective = subtitleImage?subtitleImage:(promptIcon ? promptIcon : mesh.colorTexture);
            if (promptIcon && promptSource==Native::PromptRenderSource::KeyboardMouse && mesh.vertices.size() == 4 && mesh.indices.size() == 6) {
                std::array<std::array<float,4>,4> clip{};
                for (unsigned vertex = 0; vertex < 4; ++vertex)
                    for (unsigned column = 0; column < 4; ++column) {
                        clip[vertex][column] = projection[12 + column];
                        for (unsigned row = 0; row < 3; ++row)
                            clip[vertex][column] += mesh.vertices[vertex].position[row] * projection[row * 4 + column];
                    }
                const auto transform = Prompts::promptQuadTransform(clip, mesh.indices);
                if (transform[3]) for (unsigned row = 0; row < 4; ++row) {
                    projection[row * 4] = transform[0] * projection[row * 4] + transform[1] * projection[row * 4 + 3];
                    projection[row * 4 + 1] = transform[0] * projection[row * 4 + 1] + transform[2] * projection[row * 4 + 3];
                }
            }
            auto& cached=colorImage(effective);
            if(cached.sampler) {ID3D11SamplerState* sampler=cached.sampler.Get();context_->PSSetSamplers(0,1,&sampler);}
            if(subtitleImage) {ID3D11SamplerState* sampler=subtitleSampler_.Get();context_->PSSetSamplers(0,1,&sampler);}
            ID3D11ShaderResourceView* views[]{nullptr,nullptr,cached.view.Get()};
            context_->PSSetShaderResources(0,3,views); context_->PSSetShader(colorPs_.Get(),nullptr,0);
            context_->OMSetBlendState(mesh.opaque ? nullptr : blend_.Get(),nullptr,~0u);
        } else {
          if (!mesh.texture->width || !mesh.texture->height || mesh.texture->width > 2048 || mesh.texture->height > 2048 ||
              mesh.texture->pixels.size() != uint64_t(mesh.texture->width) * mesh.texture->height)
              throw std::invalid_argument("Invalid preview alpha image");
          if (!textures_.contains(mesh.texture.get())) {
            if (textures_.size() >= 64) textures_.clear();
            D3D11_TEXTURE2D_DESC td{}; td.Width = mesh.texture->width; td.Height = mesh.texture->height;
            td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1; td.Format = DXGI_FORMAT_R8_UNORM;
            td.Usage = D3D11_USAGE_IMMUTABLE; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA data{mesh.texture->pixels.data(), mesh.texture->width, 0};
            Ptr<ID3D11Texture2D> texture; CachedImage cached{mesh.texture,{}};
            check(device_->CreateTexture2D(&td, &data, &texture), "upload original alpha pixels");
            check(device_->CreateShaderResourceView(texture.Get(), nullptr, &cached.view), "create alpha view");
            textures_.emplace(mesh.texture.get(), std::move(cached));
          }
          ID3D11ShaderResourceView* views[]{textures_.at(mesh.texture.get()).view.Get(),nullptr,nullptr};
          context_->PSSetShaderResources(0,3,views); context_->PSSetShader(ps_.Get(),nullptr,0);
          context_->OMSetBlendState(blend_.Get(),nullptr,~0u);
        }
        D3D11_MAPPED_SUBRESOURCE mappedVB{}, mappedIB{};
        check(stallProfileMap(context_.Get(),dynamicVB_.Get(),0,D3D11_MAP_WRITE_DISCARD,0,&mappedVB,
                             "preview dynamic VB Map"), "map dynamic VB");
        std::memcpy(mappedVB.pData,mesh.vertices.data(),mesh.vertices.size()*sizeof(SimpleVertex));
        context_->Unmap(dynamicVB_.Get(),0);
        check(stallProfileMap(context_.Get(),dynamicIB_.Get(),0,D3D11_MAP_WRITE_DISCARD,0,&mappedIB,
                             "preview dynamic IB Map"), "map dynamic IB");
        std::memcpy(mappedIB.pData,mesh.indices.data(),mesh.indices.size()*sizeof(uint16_t));
        context_->Unmap(dynamicIB_.Get(),0);
        ID3D11Buffer* vertexBuffer = dynamicVB_.Get(); UINT stride = sizeof(SimpleVertex), offset = 0;
        context_->IASetVertexBuffers(0,1,&vertexBuffer,&stride,&offset); context_->IASetIndexBuffer(dynamicIB_.Get(),DXGI_FORMAT_R16_UINT,0);
        updateConstants(context_.Get(),constants_.Get(),projection.data(),sizeof(projection));
        {
            GpuPassProfiler::ScopedSpan gpuSpan(world_->gpuPassProfiler(),GpuPassBucket::SimpleGui);
            context_->DrawIndexed(UINT(mesh.indices.size()),0,0);
        }
    }
    if(part.last) {
        if(!worldPresented_ && !targetCleared_) ensureTargetCleared();
        world_->endFrame();
    }
}
void EnginePreviewD3D11::materializeWorldTarget() {
    if(targetMaterialized_ || !directWorldSource_)return;
    targetMaterialized_=world_->present(pendingWorldPresent_,target_.Get(),false);
    if(targetMaterialized_)targetCleared_=true;
    directWorldSource_=nullptr;
}
void EnginePreviewD3D11::releaseDisplayTarget() {
    context_->OMSetRenderTargets(0, nullptr, nullptr);
    presentationTarget_.Reset();
    world_->invalidateBindings();
}
void EnginePreviewD3D11::updateCalibratedImage(ID3D11RenderTargetView* output,bool useGammaTable) {
    if(!displayGamma_ || (!output && !calibrationDirty_))return;
    if(!output && !calibrated_) {
        D3D11_TEXTURE2D_DESC desc{};target_->GetDesc(&desc);
        desc.Format=DXGI_FORMAT_R10G10B10A2_UNORM;
        Ptr<ID3D11Texture2D> texture,staging;
        Ptr<ID3D11RenderTargetView> target;
        Ptr<ID3D11ShaderResourceView> source;
        check(device_->CreateTexture2D(&desc,nullptr,&texture),"create calibrated image");
        check(device_->CreateRenderTargetView(texture.Get(),nullptr,&target),"create calibrated target");
        check(device_->CreateShaderResourceView(texture.Get(),nullptr,&source),"create calibrated source");
        desc.BindFlags=0;desc.Usage=D3D11_USAGE_STAGING;desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
        check(device_->CreateTexture2D(&desc,nullptr,&staging),"create calibrated readback");
        calibrated_=std::move(texture);calibratedTarget_=std::move(target);
        calibratedSource_=std::move(source);calibratedStaging_=std::move(staging);
    }
    world_->invalidateBindings();
    std::array<ID3D11ShaderResourceView*,16> emptySrv{};
    context_->PSSetShaderResources(0,16,emptySrv.data());
    ID3D11RenderTargetView* target=output?output:calibratedTarget_.Get();context_->OMSetRenderTargets(1,&target,nullptr);
    context_->OMSetBlendState(nullptr,nullptr,~0u);
    context_->OMSetDepthStencilState(depth_.Get(),0);context_->RSSetState(raster_.Get());
    const D3D11_VIEWPORT viewport{0,0,float(width_),float(height_),0,1};context_->RSSetViewports(1,&viewport);
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->GSSetShader(nullptr,nullptr,0);context_->HSSetShader(nullptr,nullptr,0);context_->DSSetShader(nullptr,nullptr,0);
    context_->VSSetShader(presentationVs_.Get(),nullptr,0);context_->PSSetShader(displayGammaPs_.Get(),nullptr,0);
    const float tone[]{0,1,displayGamma_->piecewise?1.0f:0.0f,0};
    updateConstants(context_.Get(),presentationConstants_.Get(),tone,sizeof(tone));
    ID3D11Buffer* constants=presentationConstants_.Get();context_->PSSetConstantBuffers(1,1,&constants);
    ID3D11ShaderResourceView* sourceView=(!targetMaterialized_ && directWorldSource_)?directWorldSource_:presentationSource_.Get();
    ID3D11ShaderResourceView* sources[]{sourceView,displayGammaView_.Get()};context_->PSSetShaderResources(3,2,sources);
    if(useGammaTable) {
        if(gammaTableDirty_) {
            if(!gammaTableTarget_) {
                D3D11_TEXTURE2D_DESC desc{};
                desc.Width=1024;desc.Height=desc.MipLevels=desc.ArraySize=desc.SampleDesc.Count=1;
                desc.Format=DXGI_FORMAT_R10G10B10A2_UNORM;
                desc.BindFlags=D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE;
                Ptr<ID3D11Texture2D> texture;
                check(device_->CreateTexture2D(&desc,nullptr,&texture),"create calibrated table");
                check(device_->CreateShaderResourceView(texture.Get(),nullptr,&gammaTableView_),"create calibrated table view");
                check(device_->CreateRenderTargetView(texture.Get(),nullptr,&gammaTableTarget_),"create calibrated table target");
            }
            // Apply the output merger's actual R10 conversion to all possible
            // source codes whenever the guest changes its calibration ramp.
            auto* tableTarget=gammaTableTarget_.Get();
            const D3D11_VIEWPORT strip{0,0,1024,1,0,1};
            context_->OMSetRenderTargets(1,&tableTarget,nullptr);context_->RSSetViewports(1,&strip);
            context_->PSSetShader(gammaTablePs_.Get(),nullptr,0);context_->Draw(3,0);
            context_->OMSetRenderTargets(1,&target,nullptr);context_->RSSetViewports(1,&viewport);
            gammaTableDirty_=false;
        }
        auto* tableView=gammaTableView_.Get();
        context_->PSSetShaderResources(5,1,&tableView);context_->PSSetShader(applyGammaTablePs_.Get(),nullptr,0);
    }
    {
        GpuPassProfiler::ScopedSpan gpuSpan(world_->gpuPassProfiler(),GpuPassBucket::DisplayGamma);
        context_->Draw(3,0);
    }
    ID3D11ShaderResourceView* empty[3]{};context_->PSSetShaderResources(3,3,empty);
    context_->OMSetRenderTargets(0,nullptr,nullptr);
    if(!output)calibrationDirty_=false;
}
void EnginePreviewD3D11::setFpsOverlayText(std::string_view text) {
    if (fpsOverlayText_ == text) return;
    fpsOverlayText_.assign(text.data(), text.size());
    fpsOverlay_.dirty = true;
}
void EnginePreviewD3D11::drawOverlay(ID3D11Texture2D* back, uint32_t backWidth, uint32_t backHeight, Overlay& overlay) {
    const bool ring = &overlay == &ringOverlay_;
    if (!backWidth || !backHeight) return;
    if (overlay.dirty || !overlay.view) {
        const auto raster = ring ? PowerRingOverlay::rasterize(ringView_) : FpsOverlay::rasterize(fpsOverlayText_);
        if (!raster.width || !raster.height) return;
        if (!overlay.texture || overlay.width != raster.width || overlay.height != raster.height) {
            overlay.texture.Reset();
            overlay.view.Reset();
            D3D11_TEXTURE2D_DESC td{};
            td.Width = raster.width;
            td.Height = raster.height;
            td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA init{raster.rgba.data(), raster.width * 4, 0};
            check(device_->CreateTexture2D(&td, &init, &overlay.texture), "create display overlay texture");
            check(device_->CreateShaderResourceView(overlay.texture.Get(), nullptr, &overlay.view), "create display overlay view");
            overlay.width = raster.width;
            overlay.height = raster.height;
        } else {
            context_->UpdateSubresource(overlay.texture.Get(), 0, nullptr, raster.rgba.data(), raster.width * 4, 0);
        }
        overlay.dirty = false;
    }
    if (!fpsOverlaySampler_) {
        D3D11_SAMPLER_DESC sampler{};
        sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampler.MaxLOD = D3D11_FLOAT32_MAX;
        sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
        check(device_->CreateSamplerState(&sampler, &fpsOverlaySampler_), "create display overlay sampler");
    }
    if (!presentationTarget_)
        check(device_->CreateRenderTargetView(back, nullptr, &presentationTarget_), "create presentation target");
    const auto rect = ring ? PowerRingOverlay::placement(backWidth, backHeight)
                           : FpsOverlay::topRightPlacement(overlay.width, overlay.height, backWidth, backHeight);
    if (rect.width <= 0 || rect.height <= 0) return;

    const SimpleVertex quad[4]{
        {{rect.x,              rect.y,               0.f}, {0.f, 0.f}, {1.f, 1.f, 1.f, 1.f}},
        {{rect.x + rect.width, rect.y,               0.f}, {1.f, 0.f}, {1.f, 1.f, 1.f, 1.f}},
        {{rect.x + rect.width, rect.y + rect.height, 0.f}, {1.f, 1.f}, {1.f, 1.f, 1.f, 1.f}},
        {{rect.x,              rect.y + rect.height, 0.f}, {0.f, 1.f}, {1.f, 1.f, 1.f, 1.f}},
    };
    const uint16_t indices[6]{0, 1, 2, 0, 2, 3};
    const float projection[16]{
        2.f / float(backWidth), 0.f, 0.f, 0.f,
        0.f, -2.f / float(backHeight), 0.f, 0.f,
        0.f, 0.f, 1.f, 0.f,
        -1.f, 1.f, 0.f, 1.f,
    };

    context_->ClearState();
    world_->invalidateBindings();
    ID3D11RenderTargetView* target = presentationTarget_.Get();
    context_->OMSetRenderTargets(1, &target, nullptr);
    context_->OMSetBlendState(blend_.Get(), nullptr, ~0u);
    context_->OMSetDepthStencilState(depth_.Get(), 0);
    context_->RSSetState(raster_.Get());
    const D3D11_VIEWPORT viewport{0.f, 0.f, float(backWidth), float(backHeight), 0.f, 1.f};
    context_->RSSetViewports(1, &viewport);
    context_->IASetInputLayout(layout_.Get());
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vs_.Get(), nullptr, 0);
    context_->PSSetShader(colorPs_.Get(), nullptr, 0);
    ID3D11Buffer* cbuf = constants_.Get();
    updateConstants(context_.Get(), constants_.Get(), projection, sizeof(projection));
    context_->VSSetConstantBuffers(0, 1, &cbuf);
    ID3D11SamplerState* sampler = fpsOverlaySampler_.Get();
    context_->PSSetSamplers(0, 1, &sampler);
    ID3D11ShaderResourceView* views[]{nullptr, nullptr, overlay.view.Get()};
    context_->PSSetShaderResources(0, 3, views);

    D3D11_MAPPED_SUBRESOURCE mappedVB{}, mappedIB{};
    check(stallProfileMap(context_.Get(), dynamicVB_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedVB,
                          "display overlay dynamic VB Map"), "map display overlay VB");
    std::memcpy(mappedVB.pData, quad, sizeof(quad));
    context_->Unmap(dynamicVB_.Get(), 0);
    check(stallProfileMap(context_.Get(), dynamicIB_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedIB,
                          "display overlay dynamic IB Map"), "map display overlay IB");
    std::memcpy(mappedIB.pData, indices, sizeof(indices));
    context_->Unmap(dynamicIB_.Get(), 0);
    ID3D11Buffer* vb = dynamicVB_.Get();
    UINT stride = sizeof(SimpleVertex), offset = 0;
    context_->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
    context_->IASetIndexBuffer(dynamicIB_.Get(), DXGI_FORMAT_R16_UINT, 0);
    context_->DrawIndexed(6, 0, 0);

    ID3D11ShaderResourceView* empty[3]{};
    context_->PSSetShaderResources(0, 3, empty);
    context_->OMSetRenderTargets(0, nullptr, nullptr);
}
void EnginePreviewD3D11::copyToDisplay() {
    Native::StallProfiler::Scope stallRender(Native::StallProfiler::Section::Rendering, "EnginePreviewD3D11::copyToDisplay");
    if(frameOpen_)throw std::logic_error("Cannot display an unfinished preview frame");
    struct EndGpuFrame {
        WorldRendererD3D11& world;
        ~EndGpuFrame() { world.gpuPassProfiler().endFrame(); }
    } endGpuFrame{*world_};
    Ptr<ID3D11Texture2D> back; check(swapChain_->GetBuffer(0, IID_PPV_ARGS(&back)), "get display target");
    D3D11_TEXTURE2D_DESC desc{}; back->GetDesc(&desc);
    const auto settings = Native::graphicsSettings();
    const bool fxaa = settings.antialiasing == Native::AntialiasingMode::FXAA;
    const bool smaa = settings.antialiasing == Native::AntialiasingMode::SMAA;
    const auto drawOverlays = [&] {
        if (ringView_.open) drawOverlay(back.Get(), desc.Width, desc.Height, ringOverlay_);
        if (settings.showFps && !fpsOverlayText_.empty()) drawOverlay(back.Get(), desc.Width, desc.Height, fpsOverlay_);
    };
    ID3D11ShaderResourceView* activeWorldSource = (!targetMaterialized_ && directWorldSource_) ? directWorldSource_ : nullptr;
    if (!fxaa && !smaa && !displayGamma_ && !highPrecisionDisplay_ && settings.brightnessPercent == 100 &&
        desc.Format == targetFormat_ && desc.Width == width_ && desc.Height == height_) {
        if (!targetMaterialized_ && directWorldSource_) materializeWorldTarget();
        GpuPassProfiler::ScopedSpan gpuSpan(world_->gpuPassProfiler(), GpuPassBucket::CopyToDisplay);
        context_->CopyResource(back.Get(), target_.Get());
        drawOverlays();
        return;
    }
    if (!presentationTarget_)
        check(device_->CreateRenderTargetView(back.Get(), nullptr, &presentationTarget_), "create presentation target");
    // At 1:1 each display pixel reads exactly one calibrated texel.
    // For an R8 output, preserve the R10 conversion in a 1024-entry table.
    const bool eightBit=desc.Format==DXGI_FORMAT_R8G8B8A8_UNORM && targetFormat_==DXGI_FORMAT_R10G10B10A2_UNORM;
    if (displayGamma_ && !fxaa && !smaa && settings.brightnessPercent == 100 &&
        (eightBit || desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM) && desc.Width == width_ && desc.Height == height_) {
        updateCalibratedImage(presentationTarget_.Get(),eightBit);
        drawOverlays();
        return;
    }
    const auto fit = presentationRect(width_, height_, desc.Width, desc.Height, stretchToFill_);
    updateCalibratedImage();
    GpuPassProfiler::ScopedSpan gpuSpan(world_->gpuPassProfiler(), GpuPassBucket::CopyToDisplay);
    ID3D11ShaderResourceView* source = displayGamma_
        ? calibratedSource_.Get()
        : (activeWorldSource ? activeWorldSource : presentationSource_.Get());
    if(smaa) {
        if(!smaa_)smaa_=std::make_unique<SmaaD3D11>(device_.Get(),context_.Get());
        // Rebuild at the calibrated source's resolution after F6 changes. Each
        // copy begins with the owned original, so repaints never compound AA.
        source=smaa_->filter(source);
    }
    context_->ClearState(); world_->invalidateBindings();
    const D3D11_VIEWPORT viewport{fit.x, fit.y, fit.width, fit.height, 0, 1};
    if (fit.x > 0.0f || fit.y > 0.0f || fit.x + fit.width < float(desc.Width) || fit.y + fit.height < float(desc.Height)) {
        const float black[]{0, 0, 0, 1};
        context_->ClearRenderTargetView(presentationTarget_.Get(), black);
    }
    ID3D11RenderTargetView* target = presentationTarget_.Get();
    context_->OMSetRenderTargets(1, &target, nullptr);
    context_->OMSetDepthStencilState(depth_.Get(), 0);
    context_->RSSetState(raster_.Get());
    context_->RSSetViewports(1, &viewport);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(presentationVs_.Get(), nullptr, 0);
    context_->PSSetShader(fxaa ? antialiasingPs_.Get() : presentationPs_.Get(), nullptr, 0);
    const float tone[]{0, settings.brightnessPercent / 100.0f, 0, 0};
    updateConstants(context_.Get(),presentationConstants_.Get(),tone,sizeof(tone));
    ID3D11Buffer* constants = presentationConstants_.Get(); context_->PSSetConstantBuffers(1, 1, &constants);
    ID3D11SamplerState* sampler = sampler_.Get(); context_->PSSetSamplers(0, 1, &sampler);
    context_->PSSetShaderResources(3, 1, &source);
    context_->Draw(3, 0);
    source = nullptr; context_->PSSetShaderResources(3, 1, &source);
    drawOverlays();
}
uint32_t EnginePreviewD3D11::readPixel(uint32_t x, uint32_t y) {
    if(frameOpen_)throw std::logic_error("Cannot read an unfinished preview frame");
    if (x >= width_ || y >= height_) throw std::invalid_argument("Invalid preview pixel coordinate");
    if (!targetMaterialized_ && directWorldSource_) materializeWorldTarget();
    context_->CopyResource(staging_.Get(), target_.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{}; check(stallProfileMap(context_.Get(),staging_.Get(),0,D3D11_MAP_READ,0,&mapped,
                                                          "preview pixel readback Map"), "read pixel");
    uint32_t value; std::memcpy(&value, static_cast<const uint8_t*>(mapped.pData)+y*mapped.RowPitch+x*4,4);
    context_->Unmap(staging_.Get(),0); return highPrecisionDisplay_?rgba8From10(value):value;
}
bool EnginePreviewD3D11::trySaveShadowCapture(const std::filesystem::path& path) noexcept {
    try {
        if(std::filesystem::exists(path))throw std::runtime_error("Shadow capture screenshot already exists");
        saveBmp(path);
        return true;
    } catch(const std::exception& error) {
        std::fprintf(stderr,"[ShadowCapture] Screenshot failed; gameplay continues: %s\n",error.what());
    } catch(...) {
        std::fputs("[ShadowCapture] Screenshot failed; gameplay continues.\n",stderr);
    }
    return false;
}
void EnginePreviewD3D11::saveBmp(const std::filesystem::path& path) {
    Native::StallProfiler::Scope stallCapture(Native::StallProfiler::Section::FileIO, "EnginePreviewD3D11::saveBmp");
    if(frameOpen_)throw std::logic_error("Cannot capture an unfinished preview frame");
    if(!targetMaterialized_ && directWorldSource_)materializeWorldTarget();
    std::vector<uint8_t> pixels(size_t(width_)*height_*4);
    updateCalibratedImage();
    auto* staging=displayGamma_?calibratedStaging_.Get():staging_.Get();
    context_->CopyResource(staging,displayGamma_?calibrated_.Get():target_.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{}; check(stallProfileMap(context_.Get(),staging,0,D3D11_MAP_READ,0,&mapped,
                                                          "preview screenshot readback Map"), "capture frame");
    for (uint32_t y=0;y<height_;++y) {
        const auto* row = static_cast<const uint8_t*>(mapped.pData)+y*mapped.RowPitch;
        for (uint32_t x=0;x<width_;++x) {
            auto* output = pixels.data()+(size_t(y)*width_+x)*4;
            uint32_t value;std::memcpy(&value,row+x*4,4);
            if(displayGamma_ || highPrecisionDisplay_)value=rgba8From10(value);
            output[0]=uint8_t(value>>16);output[1]=uint8_t(value>>8);output[2]=uint8_t(value);output[3]=255;
        }
    }
    context_->Unmap(staging,0);
    BITMAPFILEHEADER file{}; file.bfType=0x4D42; file.bfOffBits=sizeof(file)+sizeof(BITMAPINFOHEADER);
    file.bfSize=file.bfOffBits+DWORD(pixels.size());
    BITMAPINFOHEADER info{}; info.biSize=sizeof(info); info.biWidth=width_; info.biHeight=-LONG(height_);
    info.biPlanes=1; info.biBitCount=32; info.biSizeImage=DWORD(pixels.size());
    std::ofstream output(path,std::ios::binary);
    output.write(reinterpret_cast<const char*>(&file),sizeof(file)); output.write(reinterpret_cast<const char*>(&info),sizeof(info));
    output.write(reinterpret_cast<const char*>(pixels.data()),pixels.size()); output.close();
    if (!output) throw std::runtime_error("Cannot save native preview frame");
}
}
