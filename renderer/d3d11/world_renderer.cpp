#include "world_renderer.h"
#include "renderer/engine/scene_work.h"
#include "stall_profile_d3d11.h"
#include "world_render_state.h"
#include "world_darkness_bloom.h"
#include "world_eye_glow.h"
#include "shader_bytecode_cache.h"
#include "screen_fog_sample_positions.h"
#include "texture_budget_policy.h"
#include "runtime/native/graphics_settings.h"
#include "runtime/native/startup_trace.h"
#include "renderer/engine/prompt_icons.h"
#include "renderer/engine/prompt_layout.h"
#include "renderer/engine/subtitle_font.h"
#include "renderer/engine/engine_performance.h"
#include "renderer/engine/render_trace.h"
#include "renderer/engine/screen_fog.h"
#include <d3d11shader.h>
#include <emmintrin.h>
#include "engine_world_template.generated.h"
#include "engine_world_fragments.generated.h"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <stdexcept>
#include <set>
#include <chrono>
#include <filesystem>
#include <fstream>

namespace DarkRecomp {
namespace {
constexpr UINT kPositionStride=sizeof(Native::EngineVector);
constexpr UINT kSurfaceStride=6*kPositionStride;
constexpr UINT kSkinStride=5*kPositionStride;
bool packedSkinVerticesEnabled() {
    static const bool enabled=[] {
        const char* value=std::getenv("DARK_PACK_SKIN_VERTICES");
        return value && std::string_view(value)=="1";
    }();
    return enabled;
}
// Low-detail LFM uses the diffuse UV, lightmap UV and light intensity.
// LF uses the diffuse UV and the three tangent-to-world rows.
constexpr unsigned materialMask(unsigned variant) { return variant==4?0x13u:variant==5?0xE1u:0u; }
bool materialVerticesEnabled() {
    static const bool enabled=[] {
        const char* value=std::getenv("DARK_MATERIAL_VERTEX");
        return value && std::string_view(value)=="1";
    }();
    return enabled;
}
bool packedWorldVerticesEnabled() {
    static const bool enabled=[] {
        const char* value=std::getenv("DARK_PACK_STATIC_VERTICES");
        return value && std::string_view(value)=="1";
    }();
    return enabled;
}
void check(HRESULT hr,const char* op) {if (FAILED(hr)) throw std::runtime_error(std::string(op)+": "+std::to_string(hr));}
uint32_t word(const uint8_t* b) {return uint32_t(b[0])<<24|uint32_t(b[1])<<16|uint32_t(b[2])<<8|b[3];}
using BlurRect=std::array<uint32_t,4>;
bool blurRectEmpty(const BlurRect& r) {return r[0]>=r[2] || r[1]>=r[3];}
bool blurRectOverlaps(const BlurRect& a,const BlurRect& b) {
    return !blurRectEmpty(a) && !blurRectEmpty(b) && a[0]<b[2] && b[0]<a[2] && a[1]<b[3] && b[1]<a[3];
}
BlurRect blurRectIntersection(const BlurRect& a,const BlurRect& b) {
    BlurRect r{(std::max)(a[0],b[0]),(std::max)(a[1],b[1]),(std::min)(a[2],b[2]),(std::min)(a[3],b[3])};
    return blurRectEmpty(r)?BlurRect{}:r;
}
uint64_t blurRectArea(const BlurRect& r) {return blurRectEmpty(r)?0:uint64_t(r[2]-r[0])*(r[3]-r[1]);}
BlurRect blurRectBounds(const BlurRect& a,const BlurRect& b) {
    if(blurRectEmpty(a))return b;
    if(blurRectEmpty(b))return a;
    return {(std::min)(a[0],b[0]),(std::min)(a[1],b[1]),(std::max)(a[2],b[2]),(std::max)(a[3],b[3])};
}
// A write invalidates only what it covers. One rectangle describes the
// proof, so keep the largest of the up to four strips left over; any
// sub-rectangle of a proven region is still proven.
void invalidateBlurRect(BlurRect& known,const BlurRect& written) {
    if(!blurRectOverlaps(known,written))return;
    const BlurRect strips[]{
        {known[0],known[1],written[0],known[3]},{written[2],known[1],known[2],known[3]},
        {known[0],known[1],known[2],written[1]},{known[0],written[3],known[2],known[3]}};
    BlurRect best{};
    for(const auto& strip:strips) {
        const auto r=blurRectIntersection(strip,known);
        if(blurRectArea(r)>blurRectArea(best))best=r;
    }
    known=best;
}
// Two proven rectangles as one: their union when it is exactly a rectangle,
// otherwise the larger of the two.
BlurRect blurRectMerge(const BlurRect& a,const BlurRect& b) {
    if(blurRectEmpty(a))return blurRectEmpty(b)?BlurRect{}:b;
    if(blurRectEmpty(b))return a;
    const BlurRect hull=blurRectBounds(a,b);
    if(blurRectArea(hull)==blurRectArea(a)+blurRectArea(b)-blurRectArea(blurRectIntersection(a,b)))return hull;
    return blurRectArea(a)>=blurRectArea(b)?a:b;
}
struct FlatPostQuad {
    BlurRect rectangle{};
    std::array<double,4> screen{};
    std::array<std::array<double,2>,4> uv{}; // x/y corner bits, not index order.
};
std::optional<FlatPostQuad> flatPostQuad(const Native::WorldDraw& draw,unsigned scale,const Native::WorldGeometry* repeat=nullptr,
                                       bool uniformDepthBoundary=false) {
    const auto& g=repeat?*repeat:draw.geometry;const auto& o=draw.options;
    if(!g || g.vertices->vertexCount!=4 || g.indexCount!=6 ||
       g.firstIndex>g.indices->indices.size() || g.indices->indices.size()-g.firstIndex<6 ||
       o.weights || o.positionConversion || o.normal || o.tangents || o.vertexColor ||
       o.modes[0]!=0 || o.conversions[0] || o.matrices[0] || o.coordinates[0]>=8 ||
       !draw.viewport[2] || !draw.viewport[3] ||
       uint64_t(draw.viewport[0])+draw.viewport[2]>16384 ||
       uint64_t(draw.viewport[1])+draw.viewport[3]>16384 || draw.clipPlanes.enabledMask())return {};
    // Limit the proof to separable postprocess projections. A general matrix
    // can cancel huge float products into an apparently aligned double result.
    const auto& m=draw.constants.vectors;
    if(!scale || scale>3 || !m[0][0] || m[0][1] || m[0][2] || m[0][3] ||
       !m[1][1] || m[1][0] || m[1][2] || m[1][3] || m[3][0] || m[3][1] ||
       bool(m[3][2])==bool(m[3][3]))return {};
    const auto normalOrZero=[](float x) {return std::isfinite(x) && (x==0 || std::abs(x)>=0x1p-126f);};
    for(unsigned row=0;row<4;++row)for(float x:m[row])if(!normalOrZero(x))return {};
    for(float x:m[7])if(!normalOrZero(x))return {};
    std::vector<Native::WorldVertex> vertices;
    if(!Native::decodeWorldVertices(*g.vertices,vertices) || vertices.size()!=4)return {};
    if(uniformDepthBoundary) {
        // Equal mathematical sums alone do not guarantee equal GPU rounding.
        // Require identical Z/W operands and no XY contribution to clip Z.
        if(m[2][0] || m[2][1])return {};
        for(unsigned v=1;v<4;++v)if(vertices[v].position[2]!=vertices[0].position[2] ||
                                    vertices[v].position[3]!=vertices[0].position[3])return {};
    }
    FlatPostQuad result;
    std::array<std::array<double,2>,4> screen{};
    double commonW=0,commonZ=0;std::array<double,2> screenError{};
    constexpr double epsilon=0x1p-23;
    for(unsigned v=0;v<4;++v) {
        std::array<double,4> clip{},clipError{};double depthMagnitude=0;
        for(unsigned row=0;row<4;++row)for(unsigned column=0;column<4;++column) {
            if(!normalOrZero(vertices[v].position[column]))return {};
            const float p=vertices[v].position[column]+m[7][column];
            if(!normalOrZero(p))return {};
            const double term=double(m[row][column])*p;
            if(term && (std::abs(term)<0x1p-126 || std::abs(term)>0x1.fffffep127))return {};
            clip[row]+=term;clipError[row]+=std::abs(term)*8*epsilon;
            if(row==2)depthMagnitude+=std::abs(term);
        }
        // Bound every float DP4 partial sum independently of depthDelta.
        // Even a zero depth delta cannot make 0 * infinity a valid clip depth.
        if(depthMagnitude>0x1p126)return {};
        if(!std::all_of(clip.begin(),clip.end(),[](double x){return std::isfinite(x);}) ||
           clip[3]<0x1p-12 || clip[3]>0x1p20 || clip[3]<=clipError[3])return {};
        if(v && clip[3]!=commonW)return {};
        commonW=clip[3];
        // Atlas sampling only needs the quad's XY extent. At uniform Z/W,
        // hardware depth clipping keeps the entire quad or rejects all of it;
        // uncertainty at the far plane cannot cut a partial XY footprint.
        // Ordinary copy-footprint proofs retain their stricter depth margin.
        if(v && uniformDepthBoundary && clip[2]!=commonZ)return {};
        commonZ=clip[2];
        const double nativeZ=double(draw.depthRange[0])*clip[3]+double(draw.depthRange[1]-draw.depthRange[0])*clip[2];
        const double depthDelta=double(draw.depthRange[1]-draw.depthRange[0]);
        const double zError=std::abs(double(draw.depthRange[0]))*clipError[3]+std::abs(depthDelta)*clipError[2]+
            4*epsilon*(std::abs(double(draw.depthRange[0])*clip[3])+std::abs(depthDelta*clip[2]));
        if(!std::isfinite(nativeZ) || !std::isfinite(zError) ||
           (!uniformDepthBoundary && (nativeZ-zError<0 || nativeZ+zError>clip[3]-clipError[3])))return {};
        for(unsigned c=0;c<2;++c) {
            double low=INFINITY,high=-INFINITY;
            for(int numerator:{-1,1})for(int denominator:{-1,1}) {
                const double ratio=(clip[c]+numerator*clipError[c])/(clip[3]+denominator*clipError[3]);
                low=(std::min)(low,ratio);high=(std::max)(high,ratio);
            }
            const double center=clip[c]/clip[3];
            const double error=(std::max)(center-low,high-center)*draw.viewport[c+2]*.5+8*epsilon*draw.viewport[c+2];
            screenError[c]=(std::max)(screenError[c],error);
        }
        screen[v]={draw.viewport[0]+(clip[0]/clip[3]+1)*draw.viewport[2]*.5,
                   draw.viewport[1]+(1-clip[1]/clip[3])*draw.viewport[3]*.5};
    }
    result.screen={screen[0][0],screen[0][1],screen[0][0],screen[0][1]};
    for(const auto& p:screen)for(unsigned c=0;c<2;++c) {
        result.screen[c]=(std::min)(result.screen[c],p[c]);
        result.screen[c+2]=(std::max)(result.screen[c+2],p[c]);
    }
    for(unsigned i=0;i<4;++i) {
        const double rounded=std::round(result.screen[i]);
        // Stay inside half the distance to the closest standard 8x-MSAA
        // sample (1/16 physical pixel from an integer boundary), including
        // the bounded float transform and viewport arithmetic above.
        if(std::abs(rounded-result.screen[i])+screenError[i%2]>=1.0/(32*scale) || rounded<draw.viewport[i%2] ||
           rounded>double(draw.viewport[i%2])+draw.viewport[i%2+2])return {};
        result.rectangle[i]=uint32_t(rounded);
    }
    if(blurRectEmpty(result.rectangle))return {};
    unsigned corners=0;std::array<unsigned,4> cornerByVertex{};
    for(unsigned v=0;v<4;++v) {
        unsigned corner=0;
        for(unsigned c=0;c<2;++c) {
            if(screen[v][c]==result.screen[c+2])corner|=1u<<c;
            else if(screen[v][c]!=result.screen[c])return {};
        }
        if(corners&(1u<<corner))return {};
        corners|=1u<<corner;cornerByVertex[v]=corner;
        for(unsigned c=0;c<2;++c) {
            const double uv=vertices[v].tex[o.coordinates[0]][c];
            if(!std::isfinite(uv) || uv<0 || uv>1)return {};
            result.uv[corner][c]=uv;
        }
    }
    std::array<unsigned,2> absent{};
    for(unsigned triangle=0;triangle<2;++triangle) {
        unsigned mask=0;
        for(unsigned n=0;n<3;++n) {
            const auto index=g.indices->indices[g.firstIndex+triangle*3+n];
            if(index>=4)return {};
            mask|=1u<<cornerByVertex[index];
        }
        if(std::popcount(mask)!=3)return {};
        absent[triangle]=std::countr_zero(15u^mask);
    }
    if((absent[0]^absent[1])!=3)return {};
    for(unsigned c=0;c<2;++c)
        if(result.uv[0][c]+result.uv[3][c]!=result.uv[1][c]+result.uv[2][c])return {};
    return result;
}
std::optional<Native::EngineVector> bloomAtlasMaximum(const Native::WorldDraw& draw,const FlatPostQuad& quad) {
    const auto& texture=draw.textureObjects[0];
    const auto width=texture.width,height=texture.height;
    // The original full-atlas UVs assume an exact eighth of the video mode.
    // Native modes such as 960x540 truncate the drawn reduction to 120x67;
    // row67 still belongs to the shared scene, not to that bloom image.
    // Recognize only this opaque HDR atlas pass, including its original UV
    // bounds. Full-image/exposure/damage Gaussian filters retain their inputs.
    if(draw.fragmentName!="XREngine_GaussClamped" || draw.fragmentFlags ||
       texture.format!=26 || texture.exponent!=4 || texture.faces!=1 ||
       !width || !height || (!(width%8) && !(height%8)) ||
       draw.viewport!=std::array<uint32_t,4>{0,0,width,height} ||
       quad.rectangle!=BlurRect{0,0,width/8,height/8})return {};
    const auto* a=draw.attributes.data();
    const auto flags=uint32_t(a[92])<<24|uint32_t(a[93])<<16|uint32_t(a[94])<<8|a[95];
    if((flags&(1u|6u|8u|0x800u|0x4000u|0x40000u)) || a[97]!=8 ||
       (flags&0x01100000u)!=0x01100000u)return {};
    const auto closeTo=[](double x,double y) {return std::isfinite(x) && std::abs(x-y)<1e-7;};
    for(unsigned corner=0;corner<4;++corner)for(unsigned axis=0;axis<2;++axis)
        if(!closeTo(quad.uv[corner][axis],(corner&(1u<<axis))?.125:0))return {};
    auto maximum=draw.fragmentConstants[4];
    for(unsigned lane=0;lane<4;++lane) {
        const auto dimension=lane%2?height:width;
        if(!closeTo(draw.fragmentConstants[3][lane],.5/dimension) ||
           !closeTo(maximum[lane],.125-.5/dimension))return {};
        maximum[lane]=(float(dimension/8)-.5f)/dimension;
    }
    return maximum;
}
bool blurCopyFootprint(const FlatPostQuad& quad,const BlurRect& known,unsigned width,unsigned height,unsigned scale) {
    if(blurRectEmpty(known) || !width || !height || scale<2)return false;
    // Evaluate a conservative rectangle containing every covered physical
    // sample center. The 1/16 physical-pixel margin exceeds the projection
    // uncertainty admitted above. Expand bounded [0,1] UVs separately for
    // float interpolation, remap and normalized-coordinate arithmetic.
    const double inset=.4375/scale;
    const std::array<double,4> centers{quad.rectangle[0]+inset,quad.rectangle[1]+inset,
                                     quad.rectangle[2]-inset,quad.rectangle[3]-inset};
    std::array<double,2> low{INFINITY,INFINITY},high{-INFINITY,-INFINITY};
    for(unsigned corner=0;corner<4;++corner) {
        const double x=(centers[(corner&1)?2:0]-quad.screen[0])/(quad.screen[2]-quad.screen[0]);
        const double y=(centers[(corner&2)?3:1]-quad.screen[1])/(quad.screen[3]-quad.screen[1]);
        for(unsigned c=0;c<2;++c) {
            const double uv=quad.uv[0][c]+x*(quad.uv[1][c]-quad.uv[0][c])+y*(quad.uv[2][c]-quad.uv[0][c]);
            low[c]=(std::min)(low[c],uv);high[c]=(std::max)(high[c],uv);
        }
    }
    for(unsigned c=0;c<2;++c) {
        const double size=c?height:width;
        constexpr double uvError=32*0x1p-23;
        const double first=std::clamp(std::floor((low[c]-uvError)*size-.5),0.0,size-1);
        const double last=std::clamp(std::ceil((high[c]+uvError)*size-.5),0.0,size-1);
        if(first<known[c] || last>=known[c+2])return false;
    }
    return true;
}

double millisBetween(std::chrono::steady_clock::time_point begin,std::chrono::steady_clock::time_point end) {
    return std::chrono::duration<double,std::milli>(end-begin).count();
}
// McDonald GDC12: UpdateSubresource costs more CPU than Map/Unmap on dynamic
// buffers. Constant updates below stay gated on content changes exactly as
// before; only the upload mechanism changes to DISCARD mapping.
// Constant uploads of the world renderer (the repeat short-path check counts them).
uint64_t worldConstantUpdates=0;
void updateConstants(ID3D11DeviceContext* context,ID3D11Buffer* buffer,const void* data,size_t bytes) {
    ++worldConstantUpdates;
    D3D11_MAPPED_SUBRESOURCE mapped{};
    check(stallProfileMap(context,buffer,0,D3D11_MAP_WRITE_DISCARD,0,&mapped,
                         "world constants Map"),"world constant map");
    std::memcpy(mapped.pData,data,bytes);
    context->Unmap(buffer,0);
}
// Upload only the planned rows. WRITE_DISCARD leaves the other rows undefined,
// which the plan proves the bound shader never reads.
void updateConstantRows(ID3D11DeviceContext* context,ID3D11Buffer* buffer,const Native::EngineVector* rows,
                        const WorldConstantRanges& plan) {
    ++worldConstantUpdates;
    D3D11_MAPPED_SUBRESOURCE mapped{};
    check(stallProfileMap(context,buffer,0,D3D11_MAP_WRITE_DISCARD,0,&mapped,
                         "world constants Map"),"world constant map");
    auto* destination=static_cast<Native::EngineVector*>(mapped.pData);
    for(unsigned i=0;i<plan.count;++i) {
        const auto range=plan.ranges[i];
        std::memcpy(destination+range.first,rows+range.first,size_t(range.count)*sizeof(Native::EngineVector));
    }
    context->Unmap(buffer,0);
}
// Proven normal-independent output modes (audit38): texcoord0, linear1,
// void4, shadowvolume2 mode7, mspos8, constant9, wspos10 and distance attenuation
// in mode16 never move R9 (or the R0/R1 tangent basis) into an output.
// Modes13/17/18/20/22 do, so they stay strict. Unknown modes stay strict;
// template stage gates still apply at generation time.
bool normalIndependentDrawModes(const Native::WorldVertexOptions& o) {
    for (auto m:o.modes) switch (m) {
        case 0:case 1:case 4:case 7:case 8:case 9:case 10:case 16:break;
        default:return false;
    }
    return true;
}
constexpr unsigned kShaderBatchSize=4;
// The worker pool joins each small batch before the display thread pumps
// messages or publishes results. Preserve the compiler's actual error and
// never use a partially prepared shader after a worker failure.
template<class Work>
void prepareShaders(Native::SceneWorkPool& pool,size_t count,Work&& prepare) {
    std::array<std::exception_ptr,kShaderBatchSize> failures{};
    if(count>failures.size())throw std::logic_error("Oversized shader batch");
    const bool ready=pool.run(count,1,[&](size_t first,size_t end) {
        for(size_t i=first;i<end;++i) {
            try {prepare(i);}
            catch(...) {failures[i]=std::current_exception();return false;}
        }
        return true;
    });
    if(!ready) {
        for(const auto& failure:failures)if(failure)std::rethrow_exception(failure);
        throw std::runtime_error("World shader preparation failed");
    }
}
// Views are used only for lookup; every inserted key owns all of its bytes.
template<class Cache> typename Cache::mapped_type& cacheEntry(Cache& cache,std::string_view key) {
    if(auto found=cache.find(key);found!=cache.end())return found->second;
    return cache.try_emplace(std::string(key)).first->second;
}
std::array<char,6+8*4+1> shaderKey(const Native::WorldVertexOptions& o,unsigned userClip) {
    std::array<char,6+8*4+1> key{};
    size_t next=0;
    for (auto x:{o.weights,uint32_t(o.positionConversion),uint32_t(o.normal),uint32_t(o.tangents),
                 uint32_t(o.normalizeNormal),uint32_t(o.vertexColor)}) key[next++]=char(x);
    for (unsigned i=0;i<8;++i) {key[next++]=char(o.modes[i]);key[next++]=char(o.coordinates[i]);
        key[next++]=char(o.conversions[i]);key[next++]=char(o.matrices[i]);}
    key[next]=char(userClip);return key;
}
// FNV-1a over owned bytes for smoke-evidence sampling. Inspection-only;
// never called on normal runs.
uint64_t smokeHashBytes(const void* data,size_t size,uint64_t seed=14695981039346656037ull) {
    const auto* bytes=static_cast<const uint8_t*>(data);
    uint64_t hash=seed;
    for(size_t i=0;i<size;++i) {hash^=bytes[i];hash*=1099511628211ull;}
    return hash;
}
void replaceAll(std::string& text,std::string_view from,std::string_view to) {
    size_t pos=0;
    while((pos=text.find(from,pos))!=std::string::npos) {
        text.replace(pos,from.size(),to);
        pos+=to.size();
    }
}
void stripPrecise(std::string& text) {
    replaceAll(text,"precise float4 ","float4 ");
}
}
WorldVertexShaderD3D11::WorldVertexShaderD3D11(ID3D11Device* device,const Native::WorldVertexOptions& o,bool rasterize,
                                           unsigned userClip,bool positionOnly,unsigned materialVaryings):options_(o) {
    if (!device || o.weights>8 || userClip>2 || (!rasterize && userClip) ||
        (positionOnly && (!rasterize || userClip)))
        throw std::invalid_argument("Invalid world vertex options");
    std::vector<std::pair<std::string,std::string>> definitions{
        {"MWCOMP",std::to_string(o.weights)},{"POSITION_TRANS",std::to_string(o.positionConversion)},
        {"USE_NORMAL",std::to_string(o.normal)},{"USE_TANGENTS",std::to_string(o.tangents)},
        {"NORMALIZE_NORMAL",std::to_string(o.normalizeNormal)},{"VERTEX_COLOR",std::to_string(o.vertexColor)}};
    for (unsigned i=0;i<8;++i) {
        const auto s=std::to_string(i);
        definitions.insert(definitions.end(),{{"MODE_"+s,std::to_string(o.modes[i])},{"COORD_"+s,std::to_string(o.coordinates[i])},
            {"CONVERT_"+s,std::to_string(o.conversions[i])},{"MATRIX_"+s,std::to_string(o.matrices[i])}});
    }
    if(userClip)definitions.emplace_back("NATIVE_USER_CLIP_CULL",userClip==2?"1":"0");
    std::vector<D3D_SHADER_MACRO> macros;
    for (const auto& [k,v]:definitions) macros.push_back({k.c_str(),v.c_str()});macros.push_back({nullptr,nullptr});
    // Hash the complete compiled source, including the viewport wrapper.
    std::string source=engineWorldTemplateSource;
    if(rasterize) {
        // Keep _oPos precise for Z-prepass / DepthFunc=EQUAL invariance, while
        // relaxing intermediate registers and attributes for O3 codegen.
        replaceAll(source,"precise float4 R0","float4 R0");
        replaceAll(source,"precise float4 _oPos = 0, _oC0 = 0,","precise float4 _oPos = 0; float4 _oC0 = 0,");
    }
    if(rasterize && userClip)source+=R"(
cbuffer NativeViewport : register(b2) {float4 nativeDepthRange;float4 nativePromptTransform;};
cbuffer NativeUserClip : register(b3) {float4 nativeClipPlanes[6];uint4 nativeClipControl;};
struct NativeRasterOutput {
    float4 position : SV_Position;
    float4 tex[8] : TEXCOORD0;
    float4 color : COLOR0;
#if NATIVE_USER_CLIP_CULL
    float4 distances0 : SV_CullDistance0;
    float2 distances1 : SV_CullDistance1;
#else
    float4 distances0 : SV_ClipDistance0;
    float2 distances1 : SV_ClipDistance1;
#endif
};
NativeRasterOutput rasterMain(VertexInput input) {
    VertexOutput result=vertexMain(input);
    NativeRasterOutput output;
    // The original PA_CL_UCP planes act on the guest shader's clip position,
    // before the native viewport and depth-range conversion.
    float distances[6];
    [unroll] for(uint plane=0;plane<6;++plane)
        distances[plane]=(nativeClipControl.x & (1u<<plane))?dot(result.position,nativeClipPlanes[plane]):1.0;
    output.distances0=float4(distances[0],distances[1],distances[2],distances[3]);
    output.distances1=float2(distances[4],distances[5]);
    if(nativePromptTransform.w != 0)
        result.position.xy=result.position.xy*nativePromptTransform.x+result.position.w*nativePromptTransform.yz;
    result.position.z=nativeDepthRange.x*result.position.w+(nativeDepthRange.y-nativeDepthRange.x)*result.position.z;
    output.position=result.position;
    [unroll] for(uint stage=0;stage<8;++stage)output.tex[stage]=result.tex[stage];
    output.color=result.color;
    return output;
})";
    else if(rasterize)source+=R"(
cbuffer NativeViewport : register(b2) {float4 nativeDepthRange;float4 nativePromptTransform;};
VertexOutput rasterMain(VertexInput input) {
    VertexOutput result=vertexMain(input);
    if(nativePromptTransform.w != 0)
        result.position.xy=result.position.xy*nativePromptTransform.x+result.position.w*nativePromptTransform.yz;
    result.position.z=nativeDepthRange.x*result.position.w+(nativeDepthRange.y-nativeDepthRange.x)*result.position.z;
    return result;
})";
    // Depth-only draws with no fragment inputs need no interpolators. Keep
    // the same rasterMain position arithmetic as their depth-equal color pass.
    if(positionOnly)source+=R"(
float4 depthMain(VertexInput input) : SV_Position {
    return rasterMain(input).position;
})";
    if (materialVaryings) {
        source+="\nVertexOutput materialMain(VertexInput input) {\n"
                "    VertexOutput full=rasterMain(input);\n"
                "    VertexOutput output=(VertexOutput)0;\n"
                "    output.position=full.position;\n";
        for (unsigned stage=0;stage<8;++stage) if (materialVaryings&(1u<<stage))
            source+="    output.tex["+std::to_string(stage)+"]=full.tex["+std::to_string(stage)+"];\n";
        source+="    return output;\n}\n";
    }
    const UINT flags=rasterize?
        (D3DCOMPILE_ENABLE_STRICTNESS|D3DCOMPILE_WARNINGS_ARE_ERRORS|D3DCOMPILE_OPTIMIZATION_LEVEL3):
        (D3DCOMPILE_ENABLE_STRICTNESS|D3DCOMPILE_WARNINGS_ARE_ERRORS|D3DCOMPILE_IEEE_STRICTNESS);
    const char* entry=materialVaryings?"materialMain":positionOnly?"depthMain":rasterize?"rasterMain":"vertexMain";
    const auto cacheKey=ShaderBytecodeCache::key(source,"original_world_VP",entry,"vs_5_0",flags,0,macros.data());
    const auto& cache=ShaderBytecodeCache::defaultCache();
    const bool cached=cacheKey && cache.load(*cacheKey,code_) &&
        SUCCEEDED(device->CreateVertexShader(code_->GetBufferPointer(),code_->GetBufferSize(),nullptr,&shader_));
    if(!cached) {
        Native::StallProfiler::Scope stallCompile(Native::StallProfiler::Section::Rendering,
                                                 "WorldVertexShaderD3D11 shader compile");
        code_.Reset();shader_.Reset();Ptr<ID3DBlob> errors;
        const auto compileStart=std::chrono::steady_clock::now();
        const auto hr=D3DCompile(source.data(),source.size(),"original_world_VP",macros.data(),nullptr,
            entry,"vs_5_0",flags,0,&code_,&errors);
        if (FAILED(hr)) throw std::runtime_error(errors?std::string(static_cast<const char*>(errors->GetBufferPointer()),errors->GetBufferSize()):"World vertex compilation failed");
        compiled_=true;
        compileMs_=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-compileStart).count();
        static std::atomic<unsigned> slowCompiles{};
        if(compileMs_>8.0 && slowCompiles.fetch_add(1,std::memory_order_relaxed)<16)
            std::fprintf(stderr,"[RenderShaderCompile] worldVS miss key=%016llX ms=%.1f weights=%u\n",
                cacheKey.value_or(0),compileMs_,o.weights);
        check(device->CreateVertexShader(code_->GetBufferPointer(),code_->GetBufferSize(),nullptr,&shader_),"world VS");
        if(cacheKey)cache.save(*cacheKey,code_.Get());
    }
    using V=Native::WorldVertex;
    std::vector<D3D11_INPUT_ELEMENT_DESC> elements;
    auto element=[&](const char* semantic,unsigned index,size_t offset) {elements.push_back({semantic,index,DXGI_FORMAT_R32G32B32A32_FLOAT,0,UINT(offset),D3D11_INPUT_PER_VERTEX_DATA,0});};
    element("POSITION",0,offsetof(V,position));element("NORMAL",0,offsetof(V,normal));
    for (unsigned s=0;s<8;++s) element("TEXCOORD",s,offsetof(V,tex)+s*16);
    element("COLOR",0,offsetof(V,color));element("BLENDINDICES",0,offsetof(V,indices));element("BLENDWEIGHT",0,offsetof(V,weights));
    element("BLENDINDICES",1,offsetof(V,indices2));element("BLENDWEIGHT",1,offsetof(V,weights2));
    if (rasterize && packedWorldVerticesEnabled()) {
        Ptr<ID3D11ShaderReflection> reflection;
        D3D11_SHADER_DESC description{};
        check(D3DReflect(code_->GetBufferPointer(),code_->GetBufferSize(),IID_PPV_ARGS(&reflection)),"vertex input reflection");
        check(reflection->GetDesc(&description),"vertex input description");
        UINT requiredBytes=0;
        bool onlySkin=positionOnly && o.weights && packedSkinVerticesEnabled();
        for (UINT i=0;i<description.InputParameters;++i) {
            D3D11_SIGNATURE_PARAMETER_DESC parameter{};
            check(reflection->GetInputParameterDesc(i,&parameter),"vertex input parameter");
            if (!parameter.ReadWriteMask || parameter.SystemValueType!=D3D_NAME_UNDEFINED) continue;
            const auto found=std::find_if(elements.begin(),elements.end(),[&](const auto& element) {
                return _stricmp(element.SemanticName,parameter.SemanticName)==0 && element.SemanticIndex==parameter.SemanticIndex;
            });
            if (found==elements.end()) {requiredBytes=sizeof(V);onlySkin=false;break;}
            if (_stricmp(parameter.SemanticName,"POSITION") && _stricmp(parameter.SemanticName,"BLENDINDICES") &&
                _stricmp(parameter.SemanticName,"BLENDWEIGHT")) onlySkin=false;
            requiredBytes=(std::max)(requiredBytes,found->AlignedByteOffset+kPositionStride);
        }
        if (onlySkin && requiredBytes>kSurfaceStride) {
            auto skin=elements;
            for (auto& element:skin) {
                if (!_stricmp(element.SemanticName,"BLENDINDICES"))
                    element.AlignedByteOffset=(1u+2u*element.SemanticIndex)*kPositionStride;
                else if (!_stricmp(element.SemanticName,"BLENDWEIGHT"))
                    element.AlignedByteOffset=(2u+2u*element.SemanticIndex)*kPositionStride;
                else element.AlignedByteOffset=0;
            }
            check(device->CreateInputLayout(skin.data(),UINT(skin.size()),code_->GetBufferPointer(),code_->GetBufferSize(),&packedSkinLayout_),"packed skinned depth layout");
        } else if (requiredBytes && requiredBytes<=kSurfaceStride) {
            packedStride_=requiredBytes<=kPositionStride?kPositionStride:kSurfaceStride;
            // Some drivers validate declared but unread inputs too. Reference
            // an in-bounds field for descriptors that the shader never reads.
            for (auto& element:elements)
                if (element.AlignedByteOffset>=packedStride_) element.AlignedByteOffset=0;
        }
    }
    check(device->CreateInputLayout(elements.data(),UINT(elements.size()),code_->GetBufferPointer(),code_->GetBufferSize(),&layout_),"world layout");
    D3D11_BUFFER_DESC desc{};desc.ByteWidth=4096;desc.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
    desc.Usage=D3D11_USAGE_DYNAMIC;desc.CPUAccessFlags=D3D11_CPU_ACCESS_WRITE;
    check(device->CreateBuffer(&desc,nullptr,&constants_),"world constants");desc.ByteWidth=144;
    check(device->CreateBuffer(&desc,nullptr,&references_),"world references");
}
bool WorldVertexShaderD3D11::indexBoundsValid(const Native::WorldVertexConstants& c,
                                              const std::array<std::array<float,2>,8>& bounds) const {
    auto valid=[&](float index) {
        const float address=std::floor(index*c.vectors[8][3]);
        return std::isfinite(address) && address>=0 && address<=153 && uint64_t(c.references[0][0])+unsigned(address)+2<256;
    };
    for(unsigned w=0;w<options_.weights;++w)
        if(!valid(bounds[w][0]) || !valid(bounds[w][1]))return false;
    return true;
}
static inline bool equalBytes16(const void* left,const void* right) noexcept {
    const auto a=_mm_loadu_si128(reinterpret_cast<const __m128i*>(left));
    const auto b=_mm_loadu_si128(reinterpret_cast<const __m128i*>(right));
    return _mm_movemask_epi8(_mm_cmpeq_epi8(a,b))==0xFFFF;
}
static inline bool equalBytes32(const void* left,const void* right) noexcept {
    const auto* a=static_cast<const char*>(left);
    const auto* b=static_cast<const char*>(right);
    const __m128i d0=_mm_xor_si128(
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(a)),
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(b)));
    const __m128i d1=_mm_xor_si128(
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(a+16)),
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(b+16)));
    return _mm_movemask_epi8(_mm_cmpeq_epi8(_mm_or_si128(d0,d1),_mm_setzero_si128()))==0xFFFF;
}
static inline bool equalBytes144(const void* left,const void* right) noexcept {
    const auto* a=static_cast<const char*>(left);
    const auto* b=static_cast<const char*>(right);
    __m128i acc=_mm_xor_si128(
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(a)),
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(b)));
    for(unsigned i=16;i<144;i+=16) {
        acc=_mm_or_si128(acc,_mm_xor_si128(
            _mm_loadu_si128(reinterpret_cast<const __m128i*>(a+i)),
            _mm_loadu_si128(reinterpret_cast<const __m128i*>(b+i))));
    }
    return _mm_movemask_epi8(_mm_cmpeq_epi8(acc,_mm_setzero_si128()))==0xFFFF;
}
static inline bool equalVectorsSimd(const Native::EngineVector* left,const Native::EngineVector* right,unsigned count) noexcept {
    const __m128i zero=_mm_setzero_si128();
    unsigned i=0;
    for(;i+4u<=count;i+=4u) {
        const auto d0=_mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(left+i+0)),
                                    _mm_loadu_si128(reinterpret_cast<const __m128i*>(right+i+0)));
        const auto d1=_mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(left+i+1)),
                                    _mm_loadu_si128(reinterpret_cast<const __m128i*>(right+i+1)));
        const auto d2=_mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(left+i+2)),
                                    _mm_loadu_si128(reinterpret_cast<const __m128i*>(right+i+2)));
        const auto d3=_mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(left+i+3)),
                                    _mm_loadu_si128(reinterpret_cast<const __m128i*>(right+i+3)));
        const auto any=_mm_or_si128(_mm_or_si128(d0,d1),_mm_or_si128(d2,d3));
        if(_mm_movemask_epi8(_mm_cmpeq_epi8(any,zero))!=0xFFFF)return false;
    }
    for(;i<count;++i)if(!equalBytes16(left+i,right+i))return false;
    return true;
}
static inline unsigned firstDiffVectorSimd(const Native::EngineVector* left,const Native::EngineVector* right,unsigned count) noexcept {
    unsigned i=0;
    for(;i+4<=count;i+=4) {
        const auto d0=_mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(left+i+0)),
                                    _mm_loadu_si128(reinterpret_cast<const __m128i*>(right+i+0)));
        const auto d1=_mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(left+i+1)),
                                    _mm_loadu_si128(reinterpret_cast<const __m128i*>(right+i+1)));
        const auto d2=_mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(left+i+2)),
                                    _mm_loadu_si128(reinterpret_cast<const __m128i*>(right+i+2)));
        const auto d3=_mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(left+i+3)),
                                    _mm_loadu_si128(reinterpret_cast<const __m128i*>(right+i+3)));
        const auto any=_mm_or_si128(_mm_or_si128(d0,d1),_mm_or_si128(d2,d3));
        if(_mm_movemask_epi8(_mm_cmpeq_epi8(any,_mm_setzero_si128()))!=0xFFFF) {
            if(_mm_movemask_epi8(_mm_cmpeq_epi8(d0,_mm_setzero_si128()))!=0xFFFF)return i;
            if(_mm_movemask_epi8(_mm_cmpeq_epi8(d1,_mm_setzero_si128()))!=0xFFFF)return i+1;
            if(_mm_movemask_epi8(_mm_cmpeq_epi8(d2,_mm_setzero_si128()))!=0xFFFF)return i+2;
            return i+3;
        }
    }
    for(;i<count;++i)if(!equalBytes16(left+i,right+i))return i;
    return count;
}
bool WorldVertexShaderD3D11::bind(ID3D11DeviceContext* context,const Native::WorldVertexConstants& c,std::span<const Native::WorldVertex> vertices,
                               const std::array<std::array<float,2>,8>* indexBounds,bool alreadyBound,
                               ConstantRingBuffer* ring,ConstantRingBuffer::Slice* outDeferredBind) {
    if (!context) return false;
    auto valid=[&](float index) {
        const float address=std::floor(index*c.vectors[8][3]);
        return std::isfinite(address) && address>=0 && address<=153 && uint64_t(c.references[0][0])+unsigned(address)+2<256;
    };
    if(indexBounds) {
        // Multiplication by a fixed scale and floor are monotone (with order
        // reversed for a negative scale). Validate the immutable stream's two
        // extrema instead of rescanning every vertex for every material pass.
        for(unsigned w=0;w<options_.weights;++w)
            if(!valid((*indexBounds)[w][0]) || !valid((*indexBounds)[w][1]))return false;
    } else for(const auto& v:vertices)for(unsigned w=0;w<options_.weights;++w)
        if(!valid(w<4?v.indices[w]:v.indices2[w-4]))return false;
    if(!uploadedConstants_)uploadedConstants_.emplace();
    static_assert(sizeof(c.references)==144);
    const bool referencesChanged=!referencesUploaded_ ||
        !equalBytes144(uploadedConstants_->references.data(),c.references.data());
    const bool countDiagnostics=Native::profileEngineCpu || Native::sampleRendererCpu;
    if(referencesChanged) {
        constantRanges_=worldConstantRanges(options_,c.references);
        uint32_t tailRow=0;
        for(unsigned i=0;i<constantRanges_.count;++i) {
            const auto range=constantRanges_.ranges[i];
            tailRow=(std::max)(tailRow,uint32_t(range.first)+uint32_t(range.count));
        }
        cachedTailRow_=(std::min)(tailRow,256u);
        cachedUploadBytes_=(std::max)(256u,((cachedTailRow_*16u+255u)&~255u));
        cachedSparse_=constantRanges_.rows<256u && cachedTailRow_>32u &&
            uint32_t(constantRanges_.rows)*16u<cachedUploadBytes_ &&
            (constantRanges_.count<=2u || uint32_t(constantRanges_.rows)*2u<cachedTailRow_);
        lastDiffRow_=0xFFFFu;
        if(countDiagnostics)++constantPlansBuilt_;
    }
    const bool unprovenPalette=options_.weights && vertices.empty() && !indexBounds;
    // Compare only a conservative union of shader reads. uploadedConstants_
    // always describes the actual last successful full GPU upload, including
    // unread rows; a later reference change therefore cannot reuse stale data.
    // Raw byte equality retains signed zeros, subnormals and NaN payloads.
    if(vectorsUploaded_ && countDiagnostics) {
        ++constantCompareCalls_;constantCompareReadBytes_+=size_t(unprovenPalette?256:constantRanges_.rows)*sizeof(Native::EngineVector);
    }
    // Rows outside an earlier plan are undefined after a planned upload, so a
    // new plan or a complete-bank comparison then needs a complete upload.
    const bool planned=!unprovenPalette && constantRanges_.rows<256;
    bool needVectorUpload=!vectorsUploaded_ || (!vectorRowsComplete_ && (referencesChanged || !planned));
    if(!needVectorUpload) {
        if(unprovenPalette) {
            needVectorUpload=firstDiffVectorSimd(uploadedConstants_->vectors.data(),c.vectors.data(),256)<256;
        } else if(lastDiffRow_<256u &&
                  !equalBytes16(&uploadedConstants_->vectors[lastDiffRow_],&c.vectors[lastDiffRow_])) {
            needVectorUpload=true;
        } else {
            for(unsigned i=0;i<constantRanges_.count;++i) {
                const auto range=constantRanges_.ranges[i];
                const unsigned diff=firstDiffVectorSimd(uploadedConstants_->vectors.data()+range.first,
                                                        c.vectors.data()+range.first,range.count);
                if(diff<range.count) {
                    lastDiffRow_=uint16_t(range.first+diff);
                    needVectorUpload=true;
                    break;
                }
            }
        }
    }
    if(ring && ring->enabled()) {
        const bool wroteSlice=needVectorUpload || !ringSlice_.valid(ring->generation());
        if(wroteSlice) {
            const uint32_t uploadBytes=unprovenPalette?4096u:cachedUploadBytes_;
            const bool sparse=!unprovenPalette && cachedSparse_;
            ringSlice_=sparse?ring->writeRanges(c.vectors.data(),uploadBytes,constantRanges_):
                              ring->write(c.vectors.data(),uploadBytes);
            ++worldConstantUpdates;
            if(needVectorUpload) {
                if(uploadBytes>=sizeof(c.vectors) && (!planned || constantRanges_.rows==256)) {
                    uploadedConstants_->vectors=c.vectors;
                    vectorRowsComplete_=true;
                } else if(planned) {
                    for(unsigned i=0;i<constantRanges_.count;++i) {
                        const auto range=constantRanges_.ranges[i];
                        std::memcpy(uploadedConstants_->vectors.data()+range.first,c.vectors.data()+range.first,
                                    size_t(range.count)*sizeof(Native::EngineVector));
                    }
                    vectorRowsComplete_=false;
                } else {
                    std::memcpy(uploadedConstants_->vectors.data(),c.vectors.data(),uploadBytes);
                    vectorRowsComplete_=false;
                }
            }
            vectorsUploaded_=true;++constantUploadCount_;
        }
        if(referencesChanged) {
            updateConstants(context,references_.Get(),c.references.data(),sizeof(c.references));
            uploadedConstants_->references=c.references;
            referencesUploaded_=true;
            if(countDiagnostics)++referenceUploadCount_;
        }
        if(!alreadyBound) {
            ID3D11Buffer* refBuffer=references_.Get();
            context->VSSetConstantBuffers(1,1,&refBuffer);
            context->IASetInputLayout(layout_.Get());context->VSSetShader(shader_.Get(),nullptr,0);
        }
        if(outDeferredBind) {
            *outDeferredBind=(!alreadyBound || wroteSlice)?ringSlice_:ConstantRingBuffer::Slice{};
        } else if(!alreadyBound || wroteSlice) {
            ring->bindVS(0,ringSlice_);
        }
        return true;
    }
    if(needVectorUpload) {
        if(planned && vectorsUploaded_ && !referencesChanged) {
            // Same plan: the GPU rows the shader reads match the mirror's.
            updateConstantRows(context,constants_.Get(),c.vectors.data(),constantRanges_);
            for(unsigned i=0;i<constantRanges_.count;++i) {
                const auto range=constantRanges_.ranges[i];
                std::memcpy(uploadedConstants_->vectors.data()+range.first,c.vectors.data()+range.first,
                            size_t(range.count)*sizeof(Native::EngineVector));
            }
            vectorRowsComplete_=false;
        } else {
            updateConstants(context,constants_.Get(),c.vectors.data(),sizeof(c.vectors));
            uploadedConstants_->vectors=c.vectors;
            vectorRowsComplete_=true;
        }
        vectorsUploaded_=true;++constantUploadCount_;
    }
    if(referencesChanged) {
        updateConstants(context,references_.Get(),c.references.data(),sizeof(c.references));
        uploadedConstants_->references=c.references;
        referencesUploaded_=true;
        if(countDiagnostics)++referenceUploadCount_;
    }
    if(!alreadyBound) {
        ID3D11Buffer* buffers[]{constants_.Get(),references_.Get()};context->VSSetConstantBuffers(0,2,buffers);
        context->IASetInputLayout(layout_.Get());context->VSSetShader(shader_.Get(),nullptr,0);
    }
    return true;
}
namespace {
// A UNORM8 fetch can return either byte / 255 or byte * float(1/255).
// Compare both representations as the same code without rounding computed
// alpha, altering the output color, or clamping a 16-bit guest reference.
constexpr char alphaTestSource[]=R"(
bool passesAlphaTest(float alpha,uint comparison,float reference) {
    if(reference<1.0 && alpha==round(reference*255.0)*(1.0/255.0))alpha=reference;
    return comparison==8 ||
        (comparison==2 && alpha<reference) ||
        (comparison==3 && alpha==reference) ||
        (comparison==4 && alpha<=reference) ||
        (comparison==5 && alpha>reference) ||
        (comparison==6 && alpha!=reference) ||
        (comparison==7 && alpha>=reference);
}
)";
// Screen-space depth fog (renderer/engine/screen_fog.h). The original fog
// draws test depth EQUAL, so only a pixel still holding its prepass depth is
// eligible; the original stencil test and increment stay in the output merger.
constexpr char screenFogPixelSource[]=R"(
#undef pixelMain
cbuffer NativeAlphaTest : register(b2) {uint alphaFunction;float alphaReference;uint2 alphaPadding;};
cbuffer NativeScreenFog : register(b6) {float4 fogRows[9];float4 fogControl;};
#if SCREEN_FOG_MULTISAMPLE
Texture2DMS<float> fogStoredDepth : register(t14);
Texture2DMS<float> fogPrepassDepth : register(t15);
float4 pixelMain(float4 position : SV_Position, uint sampleIndex : SV_SampleIndex) : SV_Target {
    int2 pixel=int2(position.xy);
    float depth=fogStoredDepth.Load(pixel,sampleIndex);
    float prepass=fogPrepassDepth.Load(pixel,sampleIndex);
    uint width,height,samples;
    fogStoredDepth.GetDimensions(width,height,samples);
    float2 at=float2(pixel)+0.5+screenFogSamplePosition(samples,sampleIndex);
#else
Texture2D<float> fogStoredDepth : register(t14);
Texture2D<float> fogPrepassDepth : register(t15);
float4 pixelMain(float4 position : SV_Position) : SV_Target {
    int3 pixel=int3(int2(position.xy),0);
    float depth=fogStoredDepth.Load(pixel);
    float prepass=fogPrepassDepth.Load(pixel);
    float2 at=position.xy;
#endif
    // fogControl.y: DARK_SCREEN_FOG_DEBUG=1 paints the pass's decisions
    // instead: red = cleared depth, green = depth changed since the prepass,
    // blue = the fog amount of an eligible pixel.
    if(fogControl.y!=0 && depth==fogControl.x)return float4(1,0,0,1);
    if(fogControl.y!=0 && depth!=prepass)return float4(0,1,0,1);
    if(depth==fogControl.x || depth!=prepass)discard;
    float4 v=float4(at,depth,1);
    float w=dot(fogRows[8],v);
    Fragment input=(Fragment)0;
    input.position=position;
    input.tex[0]=float4(dot(fogRows[0],v),dot(fogRows[1],v),dot(fogRows[2],v),dot(fogRows[3],v))/w;
    input.tex[1]=float4(dot(fogRows[4],v),dot(fogRows[5],v),dot(fogRows[6],v),dot(fogRows[7],v))/w;
    float4 color=originalPixelMain(input);
    if(fogControl.y!=0)return float4(0,0,color.a,1);
    if(!passesAlphaTest(color.a,alphaFunction,alphaReference))discard;
    return color;
}
)";
}
namespace {
std::string screenFogShaderSource(const char* original,bool multisample) {
    std::string source=multisample?"#define SCREEN_FOG_MULTISAMPLE 1\n":"#define SCREEN_FOG_MULTISAMPLE 0\n";
    source+=screenFogSamplePositionSource;
    source+="#define pixelMain originalPixelMain\n";source+=original;source+=alphaTestSource;source+=screenFogPixelSource;
    stripPrecise(source);
    return source;
}
}
void WorldRendererD3D11::validateScreenFogShaderCompiler() {
    // Deliberately bypass the bytecode cache and do not create a D3D device.
    // A Windows-warmed cache can hide missing Wine/Proton compiler features.
    wchar_t compilerPath[32768]{};
    if(const auto compiler=GetModuleHandleW(L"d3dcompiler_47.dll");
       compiler && GetModuleFileNameW(compiler,compilerPath,DWORD(std::size(compilerPath))))
        std::fprintf(stderr,"[ShaderCompiler] module=%ls\n",compilerPath);
    unsigned compiled=0;
    for(const auto& source:worldFragmentSources) {
        if(std::string_view(source.name)!="XREngine_DepthFog")continue;
        for(unsigned multisample=0;multisample<2;++multisample) {
            const auto text=screenFogShaderSource(source.source,multisample!=0);
            const auto* name=multisample?"XREngine_DepthFog.screen.multisample":"XREngine_DepthFog.screen";
            Ptr<ID3DBlob> code,errors;
            constexpr UINT flags=D3DCOMPILE_ENABLE_STRICTNESS|D3DCOMPILE_WARNINGS_ARE_ERRORS|D3DCOMPILE_OPTIMIZATION_LEVEL3;
            const auto result=D3DCompile(text.data(),text.size(),name,nullptr,nullptr,"pixelMain","ps_5_0",flags,0,&code,&errors);
            if(FAILED(result)) {
                std::fprintf(stderr,"[ShaderCompiler] FAILED program=%s flags=%u\n",name,source.flags);
                throw std::runtime_error(errors?std::string(static_cast<const char*>(errors->GetBufferPointer()),errors->GetBufferSize()):"Screen fog shader compiler preflight failed");
            }
            if(!code || !code->GetBufferSize())throw std::runtime_error("Screen fog compiler returned no bytecode");
            ++compiled;
        }
    }
    if(!compiled)throw std::runtime_error("No screen fog shader variants were checked");
    std::printf("ScreenFogShaderCompilerContract passed: %u variants, single-sample and MSAA; bytecode cache bypassed.\n",compiled);
}
GpuPassBucket WorldRendererD3D11::classifyFragment(std::string_view n) noexcept {
    if(n=="XREngine_ShadowProj")return GpuPassBucket::ShadowProj;
    if(n=="XRShader_FP20_NDSP")return GpuPassBucket::Ndsp;
    if(n=="XRShader_FP20_NDS")return GpuPassBucket::Nds;
    if(n=="XRShader_FP20_NDSEATP")return GpuPassBucket::Ndseatp;
    if(n=="XRShader_FP20_LF" || n=="XRShader_FP20_LFM")return GpuPassBucket::LfLfm;
    if(n=="XRUtil_RenderSurface")return GpuPassBucket::RenderSurface;
    if(n=="XREngine_DepthFog")return GpuPassBucket::DepthFog;
    if(n.starts_with("XRShader_FP20_Decal") || n.starts_with("XRShader_Decal"))return GpuPassBucket::Decal;
    if(n=="XRUtil_ShrinkTexture8" || n=="XREngine_GaussClamped" || n=="XREngine_GaussClampedHurt" ||
       n=="XREngine_RadialBlur" || n=="XREngine_RadialBlurHurt" || n=="XREngine_RadialBlurInvert" ||
       n=="XREngine_MulFilter" || n=="XREngine_CCFuser")return GpuPassBucket::BloomBlur;
    if(n=="XREngine_Final5" || n=="XREngine_Final4")return GpuPassBucket::Final5;
    if(n.starts_with("VBOp_FP20_") || n=="VBOp_Fresnel" || n=="VBOp_GenEnv2")return GpuPassBucket::Water;
    if(n.starts_with("MRenderXenon_Attrib_TexEnvMode") || n=="TexEnvProj1")return GpuPassBucket::TexEnv;
    return GpuPassBucket::OtherWorld;
}
WorldRendererD3D11::WorldRendererD3D11(ID3D11Device* d,ID3D11DeviceContext* c,uint32_t scale,
                                   const std::function<void()>& startup,unsigned shaderWorkers)
    :device_(d),context_(c),scale_(scale),transientBuffers_(d,c),
     constantRing_(d,c,16u*1024u*1024u),
     vbRing_(d,c,D3D11_BIND_VERTEX_BUFFER,8u*1024u*1024u),
     ibRing_(d,c,D3D11_BIND_INDEX_BUFFER,2u*1024u*1024u),
     batchIbRing_(d,c,8u*1024u*1024u),
     geomFast_(kGeomFastSize),
     idxFast_(kIdxFastSize),
     imageFast_(kImageFastSize),
     instanceId_([]{static std::atomic<uint64_t> next{0};return next.fetch_add(1,std::memory_order_relaxed)+1;}()) {
    vbArena_.init(D3D11_BIND_VERTEX_BUFFER,32u*1024u*1024u,sizeof(Native::WorldVertex),4u*1024u*1024u);
    ibArena_.init(D3D11_BIND_INDEX_BUFFER,8u*1024u*1024u,sizeof(uint16_t),2u*1024u*1024u);
    batchIbArena_.init(D3D11_BIND_INDEX_BUFFER,8u*1024u*1024u,sizeof(uint32_t),65536u*sizeof(uint32_t),96u*1024u*1024u);
    gpuPassProfiler_.init(d,c);
    pendingBatch_.reserve(64);
    runCacheBuckets_.resize(kRunCacheBuckets);
    runKeyPool_.reserve(65536);
    runCallPool_.reserve(16384);
    runCallsScratch_.reserve(16);
    rebaseScratch_.reserve(4096);
    if (startup) startup();
    std::fprintf(stderr,"[RenderRings] cbOffset=%u vbRing=%u ibRing=%u batchIb=%u\n",
        unsigned(constantRing_.enabled()),unsigned(vbRing_.enabled()),unsigned(ibRing_.enabled()),
        unsigned(batchIbRing_.enabled()));
    const char* reflectionProbe=std::getenv("DARK_REFLECTION_PROBE");
    reflectionProbe_=reflectionProbe && std::strcmp(reflectionProbe,"1")==0;
    if(reflectionProbe_)
        std::fprintf(stderr,"[ReflectionProbe] enabled (diagnostic only; explicit inspections capture at most4 water draws and share a128MiB GPU budget)\n");
    const char* otherWorldProbe=std::getenv("DARK_OW_PROBE");
    const char* otherWorldBypass=std::getenv("DARK_OW_BYPASS");
    otherWorldProbe_=otherWorldProbe && std::strcmp(otherWorldProbe,"1")==0;
    otherWorldBypass_=otherWorldBypass && std::strcmp(otherWorldBypass,"1")==0;
    if(otherWorldProbe_ || otherWorldBypass_)
        std::fprintf(stderr,"[OtherWorldProbe] capture=%u bypass=%u (diagnostic only; explicit inspections capture at most128MiB)\n",
            unsigned(otherWorldProbe_),unsigned(otherWorldBypass_));
    if(scale<1 || scale>3)throw std::invalid_argument("World render scale must be between one and three");
    Ptr<IDXGIDevice> dxgi;Ptr<IDXGIAdapter> adapter;DXGI_ADAPTER_DESC desc{};
    const auto dxgiStatus=device_.As(&dxgi);
    const auto adapterStatus=SUCCEEDED(dxgiStatus)?dxgi->GetAdapter(&adapter):dxgiStatus;
    const auto descriptionStatus=SUCCEEDED(adapterStatus)?adapter->GetDesc(&desc):adapterStatus;
    D3D11_FEATURE_DATA_D3D11_OPTIONS2 options2{};
    const auto options2Status=device_->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS2,&options2,sizeof(options2));
    imageDedicatedBytes_=SUCCEEDED(descriptionStatus)?uint64_t(desc.DedicatedVideoMemory):0;
    imageSharedBytes_=SUCCEEDED(descriptionStatus)?uint64_t(desc.SharedSystemMemory):0;
    imageUnifiedMemory_=SUCCEEDED(options2Status) && options2.UnifiedMemoryArchitecture!=FALSE;
    imageHardwareBudget_=TextureBudgetPolicy::hardwareCap(imageDedicatedBytes_,imageSharedBytes_,imageUnifiedMemory_);
    MEMORYSTATUSEX memory{};memory.dwLength=sizeof(memory);
    const bool memorySuccess=GlobalMemoryStatusEx(&memory)!=0;
    const auto memoryError=memorySuccess?0ul:GetLastError();
    imageBudget_=TextureBudgetPolicy::initialBudget(imageHardwareBudget_,memorySuccess,memory.ullAvailPhys);
    nextImageBudgetSample_=GetTickCount64()+TextureBudgetPolicy::refreshIntervalMs;
    std::fprintf(stderr,"[TextureBudget] phase=initial adapterAs=%08X adapterGet=%08X adapterDesc=%08X adapter=%ls dedicatedBytes=%llu sharedBytes=%llu uma=%u memorySuccess=%u memoryError=%lu totalPhys=%llu availPhys=%llu memoryLoad=%lu hardwareCapMiB=%zu hostCapMiB=%zu selectedMiB=%zu\n",
        unsigned(dxgiStatus),unsigned(adapterStatus),unsigned(descriptionStatus),desc.Description,
        static_cast<unsigned long long>(imageDedicatedBytes_),static_cast<unsigned long long>(imageSharedBytes_),
        unsigned(imageUnifiedMemory_),unsigned(memorySuccess),memoryError,
        memory.ullTotalPhys,memory.ullAvailPhys,memory.dwMemoryLoad,imageHardwareBudget_/TextureBudgetPolicy::MiB,
        memorySuccess?TextureBudgetPolicy::hostCap(memory.ullAvailPhys)/TextureBudgetPolicy::MiB:0,
        imageBudget_/TextureBudgetPolicy::MiB);
    // The original cache enumerates actual engine programs, rather than the
    // template's combinatorial option space. Prepare their native raster
    // forms before the guest starts, just like the fragment programs below.
    // Keep the same shader objects for the first draw: no compile, cache I/O
    // or device shader/layout/buffer creation is needed on that display frame.
    Native::StartupTrace::mark("world-vertex-prewarm.begin");
    const bool traceStartup = Native::StartupTrace::enabled();
    unsigned startupDescriptors = 0;
    const auto verticesStart=std::chrono::steady_clock::now();
    shaders_.reserve(engineWorldVertexDescriptorKeys.size()*4);
    if (startup) startup();
    // Each variant owns its shaders, input layout and constant buffers. The
    // immediate context and shader map stay on the display thread. Limit each
    // batch to one job per participant so the window stays responsive.
    DWORD_PTR allowed=0, system=0;
    const unsigned cores=GetProcessAffinityMask(GetCurrentProcess(),&allowed,&system)?
        std::popcount(allowed):1u;
    const bool serial=(d->GetCreationFlags()&D3D11_CREATE_DEVICE_SINGLETHREADED)!=0;
    Native::SceneWorkPool pool(serial || cores<=2 ? 0u : (std::min)({cores-2,shaderWorkers,kShaderBatchSize-1}));
    const unsigned batch=pool.workers()+1;
    std::fprintf(stderr,"[RenderShaderCache] startupWorkers=%u cores=%u singleThreaded=%u\n",
        pool.workers(),cores,unsigned(serial));
    const auto variants=materialVerticesEnabled()?6u:4u;
    for(const auto& descriptorKey:engineWorldVertexDescriptorKeys) {
        std::array<uint8_t,80> descriptorBytes{};
        std::copy(descriptorKey.begin(),descriptorKey.end(),descriptorBytes.begin());
        const auto options=Native::worldVertexOptions(Native::decodeEngineVertexDescriptor(descriptorBytes));
        struct VertexJob {
            unsigned variant;
            std::unique_ptr<WorldVertexShaderD3D11>* slot;
            std::unique_ptr<WorldVertexShaderD3D11> shader;
        };
        for(unsigned start=0;start<variants;start+=batch) {
            std::array<VertexJob,kShaderBatchSize> jobs{};
            unsigned count=0;
            for(unsigned variant=start;variant<(std::min)(variants,start+batch);++variant) {
                const auto key=shaderKey(options,variant);
                auto& slot=cacheEntry(shaders_,std::string_view(key.data(),key.size()));
                if(!slot)jobs[count++]={variant,&slot,{}};
            }
            if(!count)continue;
            prepareShaders(pool,count,[&](size_t i) {
                const auto variant=jobs[i].variant;
                jobs[i].shader=std::make_unique<WorldVertexShaderD3D11>(
                    d,options,true,variant<3?variant:0u,variant==3,materialMask(variant));
            });
            for(unsigned i=0;i<count;++i) {
                vertexShaderCompileCount_+=jobs[i].shader->compiled();
                *jobs[i].slot=std::move(jobs[i].shader);
            }
            if(startup)startup();
        }
        if (traceStartup && ++startupDescriptors % 32 == 0)
            Native::StartupTrace::mark("world-vertex-prewarm.progress","32-descriptors",true);
    }
    Native::StartupTrace::mark("world-vertex-prewarm.end");
    std::fprintf(stderr,"[RenderShaderCache] worldVS=%zu hits=%llu misses=%llu initMs=%.2f compiler=%016llX\n",
        shaders_.size(),uint64_t(shaders_.size())-vertexShaderCompileCount_,vertexShaderCompileCount_,
        millisBetween(verticesStart,std::chrono::steady_clock::now()),ShaderBytecodeCache::compilerIdentity().value_or(0));
    Native::StartupTrace::mark("world-fragment-prewarm.begin");
    std::atomic<unsigned> fragmentCacheHits{0},fragmentCacheMisses{0};
    const auto fragmentsStart=std::chrono::steady_clock::now();
    auto compile=[&](const char* source,const char* name,Ptr<ID3D11PixelShader>& shader,bool trace=true) {
        // Preparations may overlap. Only the batch end proves completion.
        if(trace)Native::StartupTrace::mark("world-fragment-prepare.begin",name,true);
        Native::StallProfiler::Scope stallCompile(Native::StallProfiler::Section::Rendering,
                                                 "WorldRendererD3D11 fragment compile");
        Ptr<ID3DBlob> code,errors;
        constexpr UINT flags=D3DCOMPILE_ENABLE_STRICTNESS|D3DCOMPILE_WARNINGS_ARE_ERRORS|D3DCOMPILE_OPTIMIZATION_LEVEL3;
        const std::string_view sourceView(source);
        const auto cacheKey=ShaderBytecodeCache::key(sourceView,name,"pixelMain","ps_5_0",flags,0);
        const auto& cache=ShaderBytecodeCache::defaultCache();
        if(cacheKey && cache.load(*cacheKey,code) &&
           SUCCEEDED(d->CreatePixelShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&shader))) {
            ++fragmentCacheHits;return code;
        }
        code.Reset();shader.Reset();++fragmentCacheMisses;
        const auto hr=D3DCompile(source,sourceView.size(),name,nullptr,nullptr,"pixelMain","ps_5_0",flags,0,&code,&errors);
        if (FAILED(hr)) throw std::runtime_error(errors?std::string(static_cast<const char*>(errors->GetBufferPointer()),errors->GetBufferSize()):"Fragment compile failed");
        check(d->CreatePixelShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&shader),name);
        if(cacheKey)cache.save(*cacheKey,code.Get());
        return code;
    };
    const char* detailSetting=std::getenv("DARK_LOW_SURFACE_DETAIL");
    lowSurfaceDetail_=detailSetting && std::string_view(detailSetting)=="1";
    if (lowSurfaceDetail_) std::fputs("[SurfaceDetail] geometric normals, diffuse lighting, four shadow comparisons, linear material filtering\n",stderr);
    // The compiler and free-threaded D3D device may prepare independent
    // resources concurrently. Mutable containers and the immediate context
    // are owned exclusively by the display thread.
    struct PreparedFragment {
        FragmentProgram program;
        std::array<Ptr<ID3D11PixelShader>,2> fog;
    };
    auto prepareFragment=[&](const auto& source,PreparedFragment& result) {
        auto& program=result.program;
        // 82247FE8 maps attribute97 through82066AFC and normalizes the
        // 16-bit reference at98 by1/255. Preserve the original fragment,
        // then perform the fixed-function alpha comparison before blending.
        std::string nativeSource="#define pixelMain originalPixelMain\n";
        nativeSource+=source.source;
        stripPrecise(nativeSource);
        const std::string_view programName(source.name);
        const bool diffuseMaterial=lowSurfaceDetail_ &&
            (programName=="XRShader_FP20_LFM" || programName=="XRShader_FP20_LF" ||
             programName=="XRShader_FP20_NDS" || programName=="XRShader_FP20_NDSP" ||
             programName=="XRShader_FP20_NDSEATP");
        if (diffuseMaterial) {
            // A flat tangent-space normal keeps geometric lighting and the
            // directional lightmap. Leave diffuse color, alpha, and local
            // light attenuation in the original program.
            replaceAll(nativeSource,"texture2.Sample(sampler2, (MappingTexCoord).xy) * sampleScale[2]","float4(0.5,0.5,0.5,0.5)");
            replaceAll(nativeSource,"texture1.Sample(sampler1, (MappingTexCoord).xy) * sampleScale[1]","float4(0,0,0,1)");
        }
        if(std::string_view(source.name)=="XREngine_ShadowProj") {
            const std::string_view startPat="    float2 pixel = position.xy / env[9].xy - 0.5;";
            const std::string_view endPat="    coverage = saturate(total / 9.0);";
            const size_t sPos=nativeSource.find(startPat);
            const size_t ePos=sPos==std::string::npos?std::string::npos:nativeSource.find(endPat,sPos);
            if(ePos!=std::string::npos) {
                constexpr std::string_view gather4Tap=R"(    float2 pixel = position.xy / env[9].xy - 0.5;
    float2 base = floor(pixel);
    float2 fraction = frac(pixel);
    float4 weightX = float4(1 - fraction.x, 1, 1, fraction.x);
    float4 weightY = float4(1 - fraction.y, 1, 1, fraction.y);
    float2 invSize = env[9].xy;
    float refDepth = position.z;
    float scale0 = sampleScale[0].x;
    float4 g00 = texture0.GatherRed(sampler0, (base + float2(0.0, 0.0)) * invSize) * scale0;
    float4 g10 = texture0.GatherRed(sampler0, (base + float2(2.0, 0.0)) * invSize) * scale0;
    float4 g01 = texture0.GatherRed(sampler0, (base + float2(0.0, 2.0)) * invSize) * scale0;
    float4 g11 = texture0.GatherRed(sampler0, (base + float2(2.0, 2.0)) * invSize) * scale0;
    float4 w00 = float4(weightX.x * weightY.y, weightX.y * weightY.y, weightX.y * weightY.x, weightX.x * weightY.x);
    float4 w10 = float4(weightX.z * weightY.y, weightX.w * weightY.y, weightX.w * weightY.x, weightX.z * weightY.x);
    float4 w01 = float4(weightX.x * weightY.w, weightX.y * weightY.w, weightX.y * weightY.z, weightX.x * weightY.z);
    float4 w11 = float4(weightX.z * weightY.w, weightX.w * weightY.w, weightX.w * weightY.z, weightX.z * weightY.z);
    float total = dot(step(refDepth, g00), w00) + dot(step(refDepth, g10), w10) +
                  dot(step(refDepth, g01), w01) + dot(step(refDepth, g11), w11);
    coverage = saturate(total / 9.0);)";
                constexpr std::string_view compactShadow=R"(    float4 depths = texture0.GatherRed(sampler0, position.xy) * sampleScale[0].x;
    coverage = dot(step(position.z, depths), float4(0.25,0.25,0.25,0.25));)";
                nativeSource.replace(sPos,(ePos+endPat.size())-sPos,lowSurfaceDetail_?compactShadow:gather4Tap);
            }
        }
        if(std::string_view(source.name)=="MRenderXenon_Attrib_TexEnvMode01")nativeSource+=R"(
// A proven snapped blur contains constant physical blocks. Interpolate the
// neighboring logical values with one bilinear fetch across their boundary.
// Ordinary copies keep their original coordinates and sampler unchanged.
cbuffer NativeBlurCopy : register(b3) {
    float blurCopyInverseScale;uint blurCopyMask;uint2 blurCopySize;
};
float4 blurCopyPixelMain(Fragment input) {
    if(blurCopyMask & 1u) {
        float2 p=input.tex[0].xy*float2(blurCopySize)-0.5;
        input.tex[0].xy=(floor(p)+1.0+(frac(p)-0.5)*blurCopyInverseScale)/float2(blurCopySize);
    }
    return originalPixelMain(input);
}
#define originalPixelMain blurCopyPixelMain
)";
        const bool shrink=programName=="XRUtil_ShrinkTexture8";
        const bool logicalBloom=shrink || programName=="XREngine_GaussClamped";
        if(shrink)nativeSource+=R"(
#define SHRINK_TEXTURE8 1
float4 preciseShrink8(float2 center) {
    // Some backends round filtered RGBA8 taps back to eight bits. At 1x
    // interpolate the four clamped neighbors in float, without allocating a
    // full-size floating-point copy of the scene.
    uint w,h;
    texture0.GetDimensions(w,h);
    int2 limit=int2(w,h)-1;
    float4 sum=0;
    [loop] for(int y=-3;y<=3;y+=2)
    [loop] for(int x=-3;x<=3;x+=2) {
        float2 uv=center+float2(x,y)*env[0].xy;
        float2 p=clamp(uv*float2(w,h)-0.5,0.0,float2(limit));
        int2 lo=int2(p);
        int2 hi=min(lo+1,limit);
        float2 f=frac(p);
        float4 a=lerp(texture0.Load(int3(lo,0)),texture0.Load(int3(hi.x,lo.y,0)),f.x);
        float4 b=lerp(texture0.Load(int3(lo.x,hi.y,0)),texture0.Load(int3(hi,0)),f.x);
        sum+=lerp(a,b,f.y)*sampleScale[0];
    }
    return sum*0.0625;
}
)";
        if(logicalBloom)nativeSource+=R"(
cbuffer NativeBloom : register(b4) {float bloomRenderScale;uint bloomSnap;uint bloomClamp;uint bloomPreciseShrink;};
float4 bloomPixelMain(Fragment input) {
    // Evaluate the original filter once per guest output texel. Its taps and
    // atlas clamps retain their original pitch even at 1440p and 4K.
    float4 dx=ddx(input.tex[0]),dy=ddy(input.tex[0]);
    if(bloomSnap) {
        float2 offset=(floor(input.position.xy/bloomRenderScale)+0.5)*bloomRenderScale-input.position.xy;
        input.tex[0]+=dx*offset.x+dy*offset.y;
    }
    // The original center fetch is not covered by the offset-tap clamps.
    if(bloomClamp)input.tex[0].xy=clamp(input.tex[0].xy,env[3].xy,env[4].xy);
#ifdef SHRINK_TEXTURE8
    float4 result=0;
    [branch] if(bloomPreciseShrink)result=preciseShrink8(input.tex[0].xy);
    else result=originalPixelMain(input);
    return result;
#else
    return originalPixelMain(input);
#endif
}
#define originalPixelMain bloomPixelMain
)";
        if(programName=="XRUtil_RenderSurface" && source.flags==8) {
            nativeSource+=alphaTestSource;
            nativeSource+=R"(
#undef pixelMain
cbuffer NativeAlphaTest : register(b2) {uint alphaFunction;float alphaReference;uint eyeFade;float eyeProjection;float4 eyeRay;};
float4 pixelMain(Fragment input) : SV_Target {
    float angleGain=1;
    if(eyeFade & 2u) {
        // Reciprocal perspective depth is an affine plane in screen space.
        // Reconstruct its camera normal before any alpha discard.
        float q=input.position.z+eyeProjection-1.0;
        float2 ray=input.position.xy*eyeRay.xy+eyeRay.zw;
        float2 slope=float2(ddx(input.position.z),ddy(input.position.z))/eyeRay.xy;
        float3 normal=float3(slope,q-dot(slope,ray));
        float lengthSquared=dot(normal,normal)*(1.0+dot(ray,ray));
        // Wine's built-in compiler lacks isfinite; test the IEEE exponent.
        if((asuint(lengthSquared)&0x7f800000u)!=0x7f800000u && lengthSquared>0) {
            float facing=abs(q)*rsqrt(lengthSquared);
            if((asuint(facing)&0x7f800000u)!=0x7f800000u)angleGain=smoothstep(0.5,0.75,facing);
        }
        // Farther eye volumes retain their original glow at every angle.
        float nearDistance=eyeProjection/max(q,1e-6);
        angleGain=lerp(angleGain,1.0,smoothstep(1.5,2.5,nearDistance));
    }
    float4 color=originalPixelMain(input);
    if(!passesAlphaTest(color.a,alphaFunction,alphaReference))discard;
    if(eyeFade & 1u) {
        // Fade only the eye's layered light volume within one near-plane
        // distance of the camera. Opaque head pixels and authored alpha stay.
        float margin=saturate(eyeProjection/max(input.position.z+eyeProjection-1.0,1e-6)-1.0);
        color.rgb*=margin*margin*(3.0-2.0*margin)*angleGain;
    }
    return color;
}
)";
        } else {
            std::string opaqueSource=nativeSource+R"(
#undef pixelMain
float4 pixelMain(Fragment input) : SV_Target {
    return originalPixelMain(input);
}
)";
            compile(opaqueSource.c_str(),(std::string(source.name)+".opaque").c_str(),program.opaqueShader,false);
            const std::string_view progName(source.name);
            if(diffuseMaterial && source.flags==0 && (progName=="XRShader_FP20_NDS" || progName=="XRShader_FP20_NDSP")) {
                // On the additive RGB path a flat tangent normal reduces the
                // diffuse dot product to the light direction's X component.
                // Reject fully dark pixels before reading either texture.
                const char* range=std::getenv("DARK_NEAR_LIGHTS");
                char* end=nullptr;
                const unsigned long configured=range?std::strtoul(range,&end,10):0;
                const unsigned lightRange=!end || *end?0u:configured==1?400u:
                    configured>=128 && configured<=2000?unsigned(configured):0u;
                program.distanceLimitedLight=lightRange!=0;
                std::string fast="#define LIGHT_RANGE "+std::to_string(lightRange)+"\n";
                fast+=R"(
cbuffer FragmentConstants : register(b0) { float4 env[256]; }
Texture2D<float4> diffuseImage : register(t0);
SamplerState diffuseSampler : register(s0);
TextureCube<float4> projectionImage : register(t4);
SamplerState projectionSampler : register(s4);
struct Fragment { float4 position : SV_Position; float4 tex[8] : TEXCOORD0; float4 color : COLOR0; };
float4 pixelMain(Fragment input) : SV_Target {
    float2 uv=input.tex[0].xy;
    float2 ux=ddx(uv), uy=ddy(uv);
    float3 projection=input.tex[7].xyz;
    float3 px=ddx(projection), py=ddy(projection);
    float3 delta=env[0].xyz-input.tex[1].xyz;
    float atten=1.0-saturate(dot(delta,delta)*env[1].z);
    float3 tangentLight=input.tex[3].xyz;
    float facing=saturate(tangentLight.x*rsqrt(max(dot(tangentLight,tangentLight),1e-20)));
    // The original facing mask is saturated to one whenever the flat-normal
    // Lambert term is positive, and contributes nothing otherwise.
    float strength=atten*atten*facing;
#if LIGHT_RANGE
    float viewDistance=rcp(max(input.position.w,1e-8));
    strength*=saturate(2.0-2.0*viewDistance/float(LIGHT_RANGE));
#endif
    [branch] if (!(strength>0.0)) discard;
    float3 light=env[2].xyz*strength;
)";
                if(progName=="XRShader_FP20_NDSP")
                    fast+="    light*=projectionImage.SampleGrad(projectionSampler,projection,px,py).rgb;\n";
                fast+="    return float4(diffuseImage.SampleGrad(diffuseSampler,uv,ux,uy).rgb*light,0.0);\n}\n";
                compile(fast.c_str(),(std::string(source.name)+".diffuse.fastunit").c_str(),program.fastUnitShader,false);
                program.fastUnitRequiresAdditiveRgb=true;
            } else if(!diffuseMaterial && progName=="XRShader_FP20_NDSP" && source.flags==0) {
                static constexpr char ndspFastSource[]=R"(
cbuffer FragmentConstants : register(b0) { float4 env[256]; }
Texture2D<float4> texture0 : register(t0);
SamplerState sampler0 : register(s0);
Texture2D<float4> texture1 : register(t1);
SamplerState sampler1 : register(s1);
Texture2D<float4> texture2 : register(t2);
SamplerState sampler2 : register(s2);
TextureCube<float4> texture4 : register(t4);
SamplerState sampler4 : register(s4);
struct Fragment { float4 position : SV_Position; float4 tex[8] : TEXCOORD0; float4 color : COLOR0; };
float4 pixelMain(Fragment input) : SV_Target {
    float2 uv = input.tex[0].xy;
    float2 dUVx = ddx(uv), dUVy = ddy(uv);
    float3 puv = input.tex[7].xyz;
    float3 dPx = ddx(puv), dPy = ddy(puv);
    float3 lightVec = env[0].xyz - input.tex[1].xyz;
    float atten = 1.0 - saturate(dot(lightVec, lightVec) * env[1].z);
    float3 ipTslv = input.tex[3].xyz;
    float3 tslv = ipTslv * rsqrt(abs(dot(ipTslv, ipTslv)));
    float facing = saturate((0.25 + tslv.x) * 4.0);
    float attenMask = (atten * atten) * facing;
    [branch] if (!(attenMask > 0.0)) discard;
    float3 diffuseTexel = texture0.SampleGrad(sampler0, uv, dUVx, dUVy).xyz;
    float3 specularTexel = texture1.SampleGrad(sampler1, uv, dUVx, dUVy).xyz;
    float4 normalRaw = texture2.SampleGrad(sampler2, uv, dUVx, dUVy) * 2.0 - 1.0;
    float3 projTexel = texture4.SampleGrad(sampler4, puv, dPx, dPy).xyz;
    float3 n = float3(0.0, normalRaw.w, normalRaw.y);
    n.x = sqrt(abs(1.0 - dot(n, n)));
    float3 ipTsev = input.tex[4].xyz;
    float3 tsev = ipTsev * rsqrt(abs(dot(ipTsev, ipTsev)));
    float3 refl = n * (2.0 * dot(n, tsev)) - tsev;
    float3 diff = saturate(dot(n, tslv)) * (env[2].xyz * diffuseTexel);
    float specPow = pow(abs(saturate(dot(tslv, refl))), env[3].w);
    float3 spec = specPow * specularTexel;
    float3 col = (env[3].xyz * spec + diff) * attenMask * projTexel;
    return float4(col, 0.0);
}
)";
                compile(ndspFastSource,"XRShader_FP20_NDSP.fastunit",program.fastUnitShader,false);
                program.fastUnitRequiresAdditiveRgb=true;
            } else if(!diffuseMaterial && progName=="XRShader_FP20_NDS" && source.flags==0) {
                static constexpr char ndsFastSource[]=R"(
cbuffer FragmentConstants : register(b0) { float4 env[256]; }
Texture2D<float4> texture0 : register(t0);
SamplerState sampler0 : register(s0);
Texture2D<float4> texture1 : register(t1);
SamplerState sampler1 : register(s1);
Texture2D<float4> texture2 : register(t2);
SamplerState sampler2 : register(s2);
struct Fragment { float4 position : SV_Position; float4 tex[8] : TEXCOORD0; float4 color : COLOR0; };
float4 pixelMain(Fragment input) : SV_Target {
    float2 uv = input.tex[0].xy;
    float2 dUVx = ddx(uv), dUVy = ddy(uv);
    float3 lightVec = env[0].xyz - input.tex[1].xyz;
    float atten = 1.0 - saturate(dot(lightVec, lightVec) * env[1].z);
    float3 ipTslv = input.tex[3].xyz;
    float3 tslv = ipTslv * rsqrt(abs(dot(ipTslv, ipTslv)));
    float facing = saturate((0.25 + tslv.x) * 4.0);
    float attenMask = (atten * atten) * facing;
    [branch] if (!(attenMask > 0.0)) discard;
    float3 diffuseTexel = texture0.SampleGrad(sampler0, uv, dUVx, dUVy).xyz;
    float3 specularTexel = texture1.SampleGrad(sampler1, uv, dUVx, dUVy).xyz;
    float4 normalRaw = texture2.SampleGrad(sampler2, uv, dUVx, dUVy) * 2.0 - 1.0;
    float3 n = float3(0.0, normalRaw.w, normalRaw.y);
    n.x = sqrt(abs(1.0 - dot(n, n)));
    float3 ipTsev = input.tex[4].xyz;
    float3 tsev = ipTsev * rsqrt(abs(dot(ipTsev, ipTsev)));
    float3 refl = n * (2.0 * dot(n, tsev)) - tsev;
    float3 diff = saturate(dot(n, tslv)) * (env[2].xyz * diffuseTexel);
    float specPow = pow(abs(saturate(dot(tslv, refl))), env[3].w);
    float3 spec = specPow * specularTexel;
    float3 col = (env[3].xyz * spec + diff) * attenMask;
    return float4(col, 0.0);
}
)";
                compile(ndsFastSource,"XRShader_FP20_NDS.fastunit",program.fastUnitShader,false);
                program.fastUnitRequiresAdditiveRgb=true;
            } else if((progName=="XRShader_FP20_LFM" && source.flags==0) ||
                      (progName=="XRShader_FP20_LF" && source.flags<=1) ||
                      (progName=="XRShader_FP20_NDSEATP" && source.flags<=7)) {
                std::string unitSource=opaqueSource;
                for(unsigned s=0;s<16;++s) {
                    if(!(source.textures&(1u<<s)))continue;
                    replaceAll(unitSource," * sampleScale["+std::to_string(s)+"]","");
                }
                const std::string unitName=std::string(source.name)+".fastunit";
                compile(unitSource.c_str(),unitName.c_str(),program.fastUnitShader,false);
            }
            nativeSource+=alphaTestSource;
            nativeSource+=R"(
#undef pixelMain
cbuffer NativeAlphaTest : register(b2) {uint alphaFunction;float alphaReference;uint2 alphaPadding;};
float4 pixelMain(Fragment input) : SV_Target {
    float4 color=originalPixelMain(input);
    if(!passesAlphaTest(color.a,alphaFunction,alphaReference))discard;
    return color;
}
)";
        }
        auto computeFragmentBlocks=[&](std::string_view src) -> unsigned {
            const size_t body=src.find("pixelMain");
            if(body==std::string_view::npos)return 16u;
            int maxIndex=-1;
            auto isIdent=[](char ch){return (ch>='a'&&ch<='z')||(ch>='A'&&ch<='Z')||(ch>='0'&&ch<='9')||ch=='_';};
            auto isDigit=[](char ch){return ch>='0'&&ch<='9';};
            for(size_t pos=body;(pos=src.find("env[",pos))!=std::string_view::npos;pos+=4) {
                if(pos>0 && isIdent(src[pos-1]))continue;
                size_t end=pos+4;
                if(end>=src.size() || !isDigit(src[end]))return 16u;
                unsigned idx=0;
                while(end<src.size() && isDigit(src[end])) {idx=idx*10u+unsigned(src[end]-'0');++end;}
                while(end<src.size() && (src[end]==' '||src[end]=='\t'))++end;
                if(end>=src.size() || src[end]!=']')return 16u;
                maxIndex=(std::max)(maxIndex,int(idx));
            }
            if(logicalBloom)maxIndex=(std::max)(maxIndex,4);
            if(maxIndex<0)return 0u;
            const unsigned blocks=(unsigned(maxIndex)/16u)+1u;
            return blocks<=4u?blocks:16u;
        };
        program.fragmentConstantBlocks=computeFragmentBlocks(source.source);
        {
            const std::string_view n(source.name);
            const unsigned fl=source.flags;
            uint16_t feat=0;
            if(n=="XREngine_ShadowProj" && fl==8)feat|=kFeatShadowProj8;
            if(logicalBloom)feat|=kFeatBloomFilter;
            if(n=="XREngine_GaussClamped")feat|=kFeatGaussClamped;
            if(n=="XREngine_Final5")feat|=kFeatFinal5;
            if(n=="XREngine_CCFuser" && (fl==0 || fl==1 || fl==2))feat|=kFeatCCFuserSpatial;
            if(n=="XREngine_RadialBlurInvert")feat|=kFeatRadialBlur;
            if(n.starts_with("XRShader_FP20_") || n.starts_with("XRShader_Decal") ||
               n.starts_with("VBOp_FP20_") || n=="XRUtil_RenderSurface" || n=="TexEnvProj1")
                feat|=kFeatSurfaceFiltering;
            if(n=="MRenderXenon_Attrib_TexEnvMode01") {
                feat|=kFeatTexEnv01Any;
                if(fl==0)feat|=kFeatTexEnv01Flags0;
            }
            if(n=="XRUtil_RenderSurface" && fl==0)feat|=kFeatDarknessArm;
            if(n=="XRUtil_RenderSurface" && fl==8)feat|=kFeatEyeGlow;
            program.features=feat;
            program.bucket=classifyFragment(n);
            const std::string_view hlslView(source.source);
            program.hasShaderDiscard=
                hlslView.find("clip(")!=std::string_view::npos ||
                hlslView.find("discard")!=std::string_view::npos ||
                hlslView.find("SV_Depth")!=std::string_view::npos;
            if(n=="XREngine_CCFuser" && fl==2)program.colorLookupSlotMask=1u<<1;
            else if(n=="XREngine_Final5" && (fl&4))program.colorLookupSlotMask=1u<<2;
        }
        const auto binary=compile(nativeSource.c_str(),source.name,program.shader);
        Ptr<ID3D11ShaderReflection> reflection;
        check(D3DReflect(binary->GetBufferPointer(),binary->GetBufferSize(),IID_PPV_ARGS(&reflection)),"fragment reflection");
        D3D11_SHADER_DESC description{};check(reflection->GetDesc(&description),"fragment description");
        if (diffuseMaterial && materialVerticesEnabled() &&
            (programName=="XRShader_FP20_LFM" || programName=="XRShader_FP20_LF")) {
            const unsigned variant=programName=="XRShader_FP20_LFM"?4u:5u;
            unsigned inputs=0;
            for (UINT i=0;i<description.InputParameters;++i) {
                D3D11_SIGNATURE_PARAMETER_DESC p{};
                check(reflection->GetInputParameterDesc(i,&p),"fragment input");
                if (!p.ReadWriteMask || p.SystemValueType==D3D_NAME_POSITION) continue;
                inputs|=_stricmp(p.SemanticName,"TEXCOORD")==0 && p.SemanticIndex<8 ?
                    1u<<p.SemanticIndex:0x100u;
            }
            if (!(inputs&~materialMask(variant))) {
                program.rasterVariant=variant;
                std::fprintf(stderr,"[MaterialVertex] %s/%u consumed varyings=0x%X\n",source.name,source.flags,inputs);
            }
        }
        // Original sources issue optional fetches before their conditionals.
        // Require only resources surviving compilation into this permutation.
        for(unsigned i=0;i<description.BoundResources;++i) {
            D3D11_SHADER_INPUT_BIND_DESC binding{};check(reflection->GetResourceBindingDesc(i,&binding),"fragment resource");
            if(binding.Type!=D3D_SIT_TEXTURE)continue;
            if(binding.BindPoint>=16 || binding.BindCount!=1 ||
               (binding.Dimension!=D3D_SRV_DIMENSION_TEXTURE2D && binding.Dimension!=D3D_SRV_DIMENSION_TEXTURECUBE))
                throw std::runtime_error("Unsupported compiled original texture binding");
            const unsigned mask=1u<<binding.BindPoint;
            if(!(source.textures&mask) || bool(source.cubes&mask)!=(binding.Dimension==D3D_SRV_DIMENSION_TEXTURECUBE))
                throw std::runtime_error("Compiled texture binding differs from original source");
            program.textures|=mask;
            if(binding.Dimension==D3D_SRV_DIMENSION_TEXTURECUBE)program.cubes|=mask;
        }
        const auto captureMask=Native::worldFragmentTextureMask(source.name,source.flags);
        if(captureMask!=source.textures || (program.textures&~captureMask))
            throw std::runtime_error("Native capture omits a compiled original texture binding");
        if(std::string_view(source.name)=="XREngine_DepthFog" && source.flags<screenFogPixel_.size()) {
            // Screen-space depth fog: the same original fragment, fed from
            // the stored depth instead of interpolated vertex outputs.
            for(unsigned multisample=0;multisample<2;++multisample) {
                const auto fogSource=screenFogShaderSource(source.source,multisample!=0);
                compile(fogSource.c_str(),multisample?"XREngine_DepthFog.screen.multisample":"XREngine_DepthFog.screen",
                    result.fog[multisample],false);
            }
        }
    };
    for(size_t offset=0;offset<std::size(worldFragmentSources);offset+=batch) {
        const auto count=(std::min)(size_t(batch),std::size(worldFragmentSources)-offset);
        std::array<PreparedFragment,kShaderBatchSize> prepared{};
        prepareShaders(pool,count,[&](size_t i) {
            prepareFragment(worldFragmentSources[offset+i],prepared[i]);
        });
        for(size_t i=0;i<count;++i) {
            const auto& source=worldFragmentSources[offset+i];
            auto& result=prepared[i];
            fragments_.emplace(std::string(source.name)+":"+std::to_string(source.flags),std::move(result.program));
            if(result.fog[0])screenFogPixel_[source.flags]=std::move(result.fog);
        }
        if(startup)startup();
    }
    Native::StartupTrace::mark("world-fragment-prewarm.end");
    std::fprintf(stderr,"[RenderShaderCache] startupBatches=%llu assisted=%llu\n",pool.batches(),pool.assistedChunks());
    std::fprintf(stderr,"[RenderShaderCache] fragments=%zu hits=%u misses=%u initMs=%.2f compiler=%016llX\n",
        std::size(worldFragmentSources),fragmentCacheHits.load(),fragmentCacheMisses.load(),
        millisBetween(fragmentsStart,std::chrono::steady_clock::now()),ShaderBytecodeCache::compilerIdentity().value_or(0));
    constexpr char transferSource[]=R"(
cbuffer Transfer : register(b0) {float4 area;float4 originScale;};
float4 vertexMain(uint id:SV_VertexID):SV_Position {
    return float4(id==2?3:-1,id==1?3:-1,0,1);
}
Texture2D<float4> sourceImage:register(t0);
float4 pixelMain(float4 p:SV_Position):SV_Target {
    return sourceImage.Load(int3(int2(p.xy-originScale.xy+area.xy),0))*originScale.z;
})";
    Ptr<ID3DBlob> code,errors;
    check(D3DCompile(transferSource,sizeof(transferSource)-1,"engine_resolve_copy",nullptr,nullptr,"vertexMain","vs_5_0",
        D3DCOMPILE_ENABLE_STRICTNESS|D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&code,&errors),"resolve VS compilation");
    check(d->CreateVertexShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&transferVertex_),"resolve VS");
    compile(transferSource,"engine_resolve_copy",transferPixel_);
    if (startup) startup();
    constexpr char logicalSource[]=R"(
cbuffer Transfer : register(b0) {float4 area;float4 originScale;};
Texture2D<float4> sourceImage:register(t0);
float4 pixelMain(float4 p:SV_Position):SV_Target {
    uint scale=(uint)originScale.w;
    int2 base=int2(p.xy)*scale;
    if (scale == 2) {
        float4 sum=sourceImage.Load(int3(base,0));
        sum+=sourceImage.Load(int3(base+int2(1,0),0));
        sum+=sourceImage.Load(int3(base+int2(0,1),0));
        sum+=sourceImage.Load(int3(base+int2(1,1),0));
        return sum*0.25;
    }
    float4 total=0;
    [loop] for(uint y=0;y<scale;++y)
        [loop] for(uint x=0;x<scale;++x)
            total+=sourceImage.Load(int3(base+int2(x,y),0));
    return total/(scale*scale);
})";
    compile(logicalSource,"engine_bloom_logical",logicalPixel_);
    constexpr char occlusionNullSource[]="void pixelMain() {}";
    compile(occlusionNullSource,"engine_occlusion_null",occlusionNullPixel_,false);
    if (startup) startup();
    D3D11_DEPTH_STENCIL_DESC depth{};depth.DepthFunc=D3D11_COMPARISON_ALWAYS;
    check(d->CreateDepthStencilState(&depth,&transferDepth_),"resolve depth state");
    D3D11_RASTERIZER_DESC raster{};raster.FillMode=D3D11_FILL_SOLID;raster.CullMode=D3D11_CULL_NONE;raster.DepthClipEnable=TRUE;
    check(d->CreateRasterizerState(&raster,&transferRaster_),"resolve raster state");
    D3D11_BUFFER_DESC buffer{};buffer.ByteWidth=4096;buffer.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
    buffer.Usage=D3D11_USAGE_DYNAMIC;buffer.CPUAccessFlags=D3D11_CPU_ACCESS_WRITE;
    check(d->CreateBuffer(&buffer,nullptr,&fragmentConstants_),"fragment constants");
    buffer.ByteWidth=256;check(d->CreateBuffer(&buffer,nullptr,&textureScales_),"texture scales");
    buffer.ByteWidth=32;check(d->CreateBuffer(&buffer,nullptr,&viewportConstants_),"viewport constants");
    buffer.ByteWidth=32;
    check(d->CreateBuffer(&buffer,nullptr,&alphaTestConstants_),"alpha test constants");
    buffer.ByteWidth=16;
    check(d->CreateBuffer(&buffer,nullptr,&colorLookupConstants_),"color lookup constants");
    check(d->CreateBuffer(&buffer,nullptr,&bloomConstants_),"bloom constants");
    check(d->CreateBuffer(&buffer,nullptr,&shadowConstants_),"shadow constants");
    buffer.ByteWidth=32;check(d->CreateBuffer(&buffer,nullptr,&transferConstants_),"resolve constants");
    D3D11_SAMPLER_DESC sampler{};sampler.Filter=D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU=sampler.AddressV=sampler.AddressW=D3D11_TEXTURE_ADDRESS_WRAP;sampler.MaxLOD=D3D11_FLOAT32_MAX;
    check(d->CreateSamplerState(&sampler,&wrapSampler_),"world wrap sampler");
    sampler.AddressU=sampler.AddressV=sampler.AddressW=D3D11_TEXTURE_ADDRESS_CLAMP;
    check(d->CreateSamplerState(&sampler,&cubeSampler_),"world cube sampler");
    if (startup) startup();
}
void WorldRendererD3D11::requireResizeBoundary() const {
    if(activeHistogram_.source || inspectFrame_ || captureFrame_)
        throw std::logic_error("Cannot change render scale during a world query or frame inspection");
}
WorldRendererD3D11::Ptr<ID3D11Texture2D> WorldRendererD3D11::resizedTexture(
        ID3D11Texture2D* source,uint32_t width,uint32_t height) {
    if(!source || !width || !height || width>D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
       height>D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        throw std::invalid_argument("Invalid resized texture extent");
    D3D11_TEXTURE2D_DESC desc{};source->GetDesc(&desc);
    if(desc.MipLevels!=1 || (desc.ArraySize!=1 && desc.ArraySize!=6) || desc.SampleDesc.Count!=1)
        throw std::invalid_argument("Unsupported retained texture layout during resize");
    unsigned pixelBytes=0;
    switch(desc.Format) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R32_FLOAT:case DXGI_FORMAT_R24G8_TYPELESS:pixelBytes=4;break;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:case DXGI_FORMAT_R16G16B16A16_UNORM:pixelBytes=8;break;
        default:throw std::invalid_argument("Unsupported retained texture format during resize");
    }
    const size_t rowBytes=size_t(width)*pixelBytes,faceBytes=rowBytes*height;
    if(faceBytes>SIZE_MAX/desc.ArraySize || rowBytes>UINT_MAX || faceBytes>UINT_MAX)
        throw std::overflow_error("Resized texture exceeds upload dimensions");
    // A rare explicit resolution change may wait for readback. Copy packed
    // texels instead of filtering float values so every depth/stencil bit,
    // FP16 value and repeated color-table block survives the migration.
    std::vector<uint8_t> pixels(faceBytes*desc.ArraySize);
    auto stagingDesc=desc;stagingDesc.Usage=D3D11_USAGE_STAGING;stagingDesc.BindFlags=0;
    stagingDesc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;stagingDesc.MiscFlags=0;
    Ptr<ID3D11Texture2D> staging;
    check(device_->CreateTexture2D(&stagingDesc,nullptr,&staging),"resize texture readback");
    context_->CopyResource(staging.Get(),source);
    std::array<D3D11_SUBRESOURCE_DATA,6> initial{};
    for(unsigned face=0;face<desc.ArraySize;++face) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        check(stallProfileMap(context_.Get(),staging.Get(),face,D3D11_MAP_READ,0,&mapped,
                             "world resized texture Map"),"resize texture map");
        auto* output=pixels.data()+faceBytes*face;
        for(uint32_t y=0;y<height;++y) {
            const auto sourceY=uint32_t(((uint64_t(y)*2+1)*desc.Height)/(uint64_t(height)*2));
            const auto* input=static_cast<const uint8_t*>(mapped.pData)+size_t(sourceY)*mapped.RowPitch;
            for(uint32_t x=0;x<width;++x) {
                const auto sourceX=uint32_t(((uint64_t(x)*2+1)*desc.Width)/(uint64_t(width)*2));
                std::memcpy(output+size_t(y)*rowBytes+size_t(x)*pixelBytes,input+size_t(sourceX)*pixelBytes,pixelBytes);
            }
        }
        context_->Unmap(staging.Get(),face);
        initial[face]={output,UINT(rowBytes),UINT(faceBytes)};
    }
    desc.Width=width;desc.Height=height;
    Ptr<ID3D11Texture2D> result;
    check(device_->CreateTexture2D(&desc,initial.data(),&result),"resized retained texture");
    return result;
}
WorldRendererD3D11::Surface WorldRendererD3D11::resizedSurface(Surface& source,uint32_t scale) {
    if(!source.texture)return source;
    synchronizeSurface(source,true);
    if(source.width>D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION/scale ||
       source.height>D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION/scale)
        throw std::invalid_argument("Scaled retained surface exceeds GPU dimensions");
    Surface result;result.width=source.width;result.height=source.height;
    // The next partial resolve must reuse the migrated allocation.
    result.format=source.format;result.arraySize=source.arraySize;
    result.texture=resizedTexture(source.texture.Get(),source.width*scale,source.height*scale);
    if(source.view) {
        D3D11_SHADER_RESOURCE_VIEW_DESC desc{};source.view->GetDesc(&desc);
        check(device_->CreateShaderResourceView(result.texture.Get(),&desc,&result.view),"resized surface read view");
    }
    if(source.color) {
        check(device_->CreateRenderTargetView(result.texture.Get(),nullptr,&result.color),"resized surface color view");
    }
    if(source.depth) {
        D3D11_DEPTH_STENCIL_VIEW_DESC desc{};source.depth->GetDesc(&desc);
        desc.ViewDimension=D3D11_DSV_DIMENSION_TEXTURE2D;
        check(device_->CreateDepthStencilView(result.texture.Get(),&desc,&result.depth),"resized surface depth view");
        result.singleDepth=result.depth;
        D3D11_SHADER_RESOURCE_VIEW_DESC stencil{};stencil.Format=DXGI_FORMAT_X24_TYPELESS_G8_UINT;
        stencil.ViewDimension=D3D11_SRV_DIMENSION_TEXTURE2D;stencil.Texture2D.MipLevels=1;
        check(device_->CreateShaderResourceView(result.texture.Get(),&stencil,&result.stencilView),"resized stencil view");
    }
    for(unsigned face=0;face<source.faces.size();++face)if(source.faces[face]) {
        D3D11_RENDER_TARGET_VIEW_DESC desc{};source.faces[face]->GetDesc(&desc);
        check(device_->CreateRenderTargetView(result.texture.Get(),&desc,&result.faces[face]),"resized surface cube face");
    }
    if(source.multisample)attachMultisample(result,sampleCount_,true);
    return result;
}
void WorldRendererD3D11::synchronizeSurface(Surface& source,bool stencil) {
    if(!source.multisample || (!source.resolveDirty && (!stencil || !source.stencilDirty)))return;
    if(source.depth) {
        if(!msaaDepthTransfer_)msaaDepthTransfer_=std::make_unique<MsaaDepthTransferD3D11>(device_.Get(),context_.Get());
        const bool paused=pauseHistogram();
        try {
            msaaDepthTransfer_->copy(source.multisampleDepthView.Get(),source.multisampleStencilView.Get(),true,
                source.singleDepth.Get(),source.width*scale_,source.height*scale_,stencil);
        } catch(...) {if(paused)resumeHistogram();throw;}
        if(paused)resumeHistogram();
        if(stencil)source.stencilDirty=false;
    } else {
        context_->ResolveSubresource(source.texture.Get(),0,source.multisample.Get(),0,DXGI_FORMAT_R16G16B16A16_FLOAT);
    }
    source.resolveDirty=false;
}
void WorldRendererD3D11::attachMultisample(Surface& surface,unsigned samples,bool retained) {
    if(samples==1)return;
    const bool depth=bool(surface.depth);
    D3D11_TEXTURE2D_DESC desc{};surface.texture->GetDesc(&desc);
    desc.SampleDesc.Count=samples;desc.SampleDesc.Quality=D3D11_STANDARD_MULTISAMPLE_PATTERN;
    check(device_->CreateTexture2D(&desc,nullptr,&surface.multisample),"multisample world surface");
    if(depth) {
        surface.singleDepth=surface.depth;
        D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};dsv.Format=DXGI_FORMAT_D24_UNORM_S8_UINT;
        dsv.ViewDimension=D3D11_DSV_DIMENSION_TEXTURE2DMS;
        check(device_->CreateDepthStencilView(surface.multisample.Get(),&dsv,&surface.depth),"multisample depth view");
        D3D11_SHADER_RESOURCE_VIEW_DESC view{};view.ViewDimension=D3D11_SRV_DIMENSION_TEXTURE2DMS;
        view.Format=DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        check(device_->CreateShaderResourceView(surface.multisample.Get(),&view,&surface.multisampleDepthView),"multisample depth read view");
        view.Format=DXGI_FORMAT_X24_TYPELESS_G8_UINT;
        check(device_->CreateShaderResourceView(surface.multisample.Get(),&view,&surface.multisampleStencilView),"multisample stencil read view");
        if(retained) {
            if(!msaaDepthTransfer_)msaaDepthTransfer_=std::make_unique<MsaaDepthTransferD3D11>(device_.Get(),context_.Get());
            const bool paused=pauseHistogram();
            try {msaaDepthTransfer_->copy(surface.view.Get(),surface.stencilView.Get(),false,surface.depth.Get(),desc.Width,desc.Height,true);}
            catch(...) {if(paused)resumeHistogram();throw;}
            if(paused)resumeHistogram();
        } else context_->ClearDepthStencilView(surface.depth.Get(),D3D11_CLEAR_DEPTH|D3D11_CLEAR_STENCIL,0,0);
    } else {
        check(device_->CreateRenderTargetView(surface.multisample.Get(),nullptr,&surface.color),"multisample color view");
        if(retained) {
            if(!msaaDepthTransfer_)msaaDepthTransfer_=std::make_unique<MsaaDepthTransferD3D11>(device_.Get(),context_.Get());
            const bool paused=pauseHistogram();
            try {msaaDepthTransfer_->copyColor(surface.view.Get(),surface.color.Get(),desc.Width,desc.Height);}
            catch(...) {if(paused)resumeHistogram();throw;}
            if(paused)resumeHistogram();
        } else {const float zero[4]{};context_->ClearRenderTargetView(surface.color.Get(),zero);}
    }
    surface.resolveDirty=surface.stencilDirty=false;
    surface.cleanColor=surface.cleanDepth=surface.cleanStencil=false;
}
bool WorldRendererD3D11::setSampleCount(unsigned requested) {
    if(requested!=1 && requested!=2 && requested!=4 && requested!=8)throw std::invalid_argument("Invalid MSAA sample count");
    if(requested==requestedSampleCount_)return false;
    unsigned supported=requested;
    while(supported>1) {
        UINT color=0,depth=0;
        if(SUCCEEDED(device_->CheckMultisampleQualityLevels(DXGI_FORMAT_R16G16B16A16_FLOAT,supported,&color)) &&
           SUCCEEDED(device_->CheckMultisampleQualityLevels(DXGI_FORMAT_D24_UNORM_S8_UINT,supported,&depth)) && color && depth)break;
        supported/=2;
    }
    if(supported==sampleCount_) {requestedSampleCount_=requested;return false;}
    requireResizeBoundary();
    context_->ClearState();invalidateBindings();pixelBuffersBound_=false;
    decltype(surfaces_) replacement;replacement.reserve(surfaces_.size());
    for(auto& [key,old]:surfaces_) {
        synchronizeSurface(old,true);
        Surface next=old;next.multisample.Reset();next.multisampleDepthView.Reset();next.multisampleStencilView.Reset();
        if(next.depth)next.depth=next.singleDepth;
        else check(device_->CreateRenderTargetView(next.texture.Get(),nullptr,&next.color),"single-sample world color view");
        if(supported>1)attachMultisample(next,supported,true);
        replacement.emplace(key,std::move(next));
    }
    surfaces_.swap(replacement);surfaceMemo_={};sampleCount_=supported;requestedSampleCount_=requested;
    context_->ClearState();invalidateBindings();pixelBuffersBound_=false;
    std::fprintf(stderr,"[Antialiasing] requestedSamples=%u activeSamples=%u retainedSurfaces=%zu\n",requested,supported,surfaces_.size());
    return true;
}
bool WorldRendererD3D11::setRenderScale(uint32_t scale) {
    Native::StallProfiler::Scope stallRender(Native::StallProfiler::Section::Rendering, "WorldRendererD3D11::setRenderScale");
    if(scale<1 || scale>3)throw std::invalid_argument("World render scale must be between one and three");
    requireResizeBoundary();
    if(scale==scale_)return false;
    context_->ClearState();invalidateBindings();pixelBuffersBound_=false;
    // Build both replacement maps before committing any owner or scale. The
    // old maps retain every texture/view if allocation, readback or upload fails.
    decltype(surfaces_) surfaces;decltype(resolved_) resolved;
    surfaces.reserve(surfaces_.size());resolved.reserve(resolved_.size());
    for(auto& [key,surface]:surfaces_)surfaces.emplace(key,resizedSurface(surface,scale));
    for(auto& [key,surface]:resolved_)resolved.emplace(key,resizedSurface(surface,scale));
    surfaces_.swap(surfaces);resolved_.swap(resolved);surfaceMemo_={};scale_=scale;
    boundColor_=nullptr;boundDepth_=nullptr;boundViews_.fill(nullptr);
    return true;
}
void WorldRendererD3D11::configureTextureMods(const TextureMods::Config& config) {
    if(textureMods_)throw std::logic_error("Texture packs are fixed for this run");
    auto bounded=config;
    bounded.gpuBytes=(std::min)(bounded.gpuBytes,imageBudget_/4);
    textureMods_=TextureMods::makeWorker(device_.Get(),bounded);
    if(textureMods_)std::fprintf(stderr,"[TextureMods] enabled pack=%ls dump=%ls cacheMiB=%zu\n",
        bounded.packDirectory.c_str(),bounded.dumpDirectory.c_str(),bounded.gpuBytes/(1024*1024));
}
void WorldRendererD3D11::stopTextureMods() noexcept {
    if(textureMods_ && !textureModsStopped_) {
        textureMods_->stop(); textureModsStopped_=true;
        std::fputs("[TextureMods] worker stopped and joined.\n",stderr);
    }
}
size_t WorldRendererD3D11::preloadImage(const std::shared_ptr<const ColorImage>& source) {
    Native::StallProfiler::Scope stallRender(Native::StallProfiler::Section::Rendering, "WorldRendererD3D11::preloadImage");
    if(!source || !source->authoredMips || source->firstMip || !source->worldValid())return 0;
    const auto* entry = cachedImage(source, true);
    return entry ? entry->bytes : 0;
}
void WorldRendererD3D11::recordFastImageHit(Image& entry) noexcept {
    // Record reuse before an incoming scan can fill the cache. Below the
    // pressure threshold, the first hit per frame is sufficient.
    if(entry.reuse.last!=orphanSweep_ || !entry.used || imageBytes_*4>=imageBudget_*3)
        entry.hit(++resourceUse_,orphanSweep_);
}
ID3D11ShaderResourceView* WorldRendererD3D11::image(const std::shared_ptr<const ColorImage>& source) {
    const auto* entry=cachedImage(source);
    return entry?entry->view.Get():nullptr;
}
static HRESULT createWorldTextureView(ID3D11Device* device,ID3D11Texture2D* texture,
                                      const D3D11_TEXTURE2D_DESC& desc,ID3D11ShaderResourceView** view) noexcept {
    if(!(desc.MiscFlags&D3D11_RESOURCE_MISC_TEXTURECUBE))
        return device->CreateShaderResourceView(texture,nullptr,view);
    // DXVK may infer a 2D array from a six-slice texture. The projected
    // lighting shaders sample a TextureCube, including all authored levels.
    D3D11_SHADER_RESOURCE_VIEW_DESC cube{};
    cube.Format=desc.Format;
    cube.ViewDimension=D3D11_SRV_DIMENSION_TEXTURECUBE;
    cube.TextureCube.MipLevels=desc.MipLevels;
    return device->CreateShaderResourceView(texture,&cube,view);
}
static bool uploadNativeBlocks(ID3D11Device* device,D3D11_TEXTURE2D_DESC desc,const OriginalBCTexture& bc,
                               ID3D11ShaderResourceView** view) noexcept {
    desc.Usage=D3D11_USAGE_IMMUTABLE;
    desc.Format=bc.format==OriginalBCFormat::bc1?DXGI_FORMAT_BC1_UNORM:DXGI_FORMAT_BC3_UNORM;
    // A validated chain has at most twelve levels and six cube faces.
    std::array<D3D11_SUBRESOURCE_DATA,12*6> data;
    if(size_t(desc.MipLevels)*desc.ArraySize>data.size())return false;
    for(unsigned mip=0;mip<desc.MipLevels;++mip) {
        const unsigned row=(((std::max)(1u,bc.width>>mip)+3)/4)*bc.blockBytes();
        const unsigned faceBytes=unsigned(bc.levelFaceBytes(mip));
        for(unsigned face=0;face<desc.ArraySize;++face)
            data[D3D11CalcSubresource(mip,face,desc.MipLevels)]={
                bc.levels[mip].data()+size_t(face)*faceBytes,row,faceBytes};
    }
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    return SUCCEEDED(device->CreateTexture2D(&desc,data.data(),&texture)) &&
           SUCCEEDED(createWorldTextureView(device,texture.Get(),desc,view));
}
WorldRendererD3D11::Image* WorldRendererD3D11::cachedImage(const std::shared_ptr<const ColorImage>& source,bool speculative) {
    if (!source)return nullptr;
    // A cached entry retains its immutable source image, validated on upload.
    if (auto it=images_.find(source.get());it!=images_.end()) {
        if(!speculative) {
            it->second.hit(++resourceUse_,orphanSweep_);
            imageFast_[fastPtrHash(source.get(),kImageFastShift)]={
                source.get(),&it->second,it->second.view.Get(),
                uint8_t(source->faces),uint8_t(source->firstMip),uint8_t(source->promptOrigin)
            };
        }
        return &it->second;
    }
    if (!source->worldValid())return nullptr;
    const unsigned levels=std::bit_width((std::max)(source->width,source->height));
    const auto imageStart=std::chrono::steady_clock::now();
    Native::StallProfiler::Scope stallUpload(Native::StallProfiler::Section::Rendering,
                                            "WorldRendererD3D11 image upload");
    D3D11_TEXTURE2D_DESC desc{};desc.Width=source->width;desc.Height=source->height;
    desc.MipLevels=source->authoredMips?unsigned(source->mips.size()+1):levels;desc.ArraySize=source->faces;
    desc.SampleDesc.Count=1;desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;desc.Usage=D3D11_USAGE_DEFAULT;
    desc.BindFlags=D3D11_BIND_SHADER_RESOURCE;
    if(!source->authoredMips) {desc.BindFlags|=D3D11_BIND_RENDER_TARGET;desc.MiscFlags=D3D11_RESOURCE_MISC_GENERATE_MIPS;}
    if (source->faces==6) desc.MiscFlags|=D3D11_RESOURCE_MISC_TEXTURECUBE;
    // Preloading uses only spare cache capacity. Keep speculative entries cold
    // until a draw uses them, so ordinary LRU eviction prefers unused images.
    // A draw's reference may own nothing; the cache entry must (unowned_reference.h).
    Image result;result.source=ownerOf(source);result.used=speculative?0:++resourceUse_;
    if(!speculative && imageDemandHistory_.repeated(orphanSweep_,reinterpret_cast<uintptr_t>(source.get())))
        result.reuse.hit(orphanSweep_);
    for(unsigned mip=0;mip<desc.MipLevels;++mip)
        result.bytes+=size_t((std::max)(1u,source->width>>mip))*(std::max)(1u,source->height>>mip)*source->faces*4;
    const auto rgbaBytes=result.bytes;
    const auto* bc=source->nativeBlocks();
    if(bc)result.bytes=bc->bytes();
    if(source->generatedSubtitleFont && result.bytes>imageBudget_)return nullptr;
    if(speculative && (imageBytes_>imageBudget_ || result.bytes>imageBudget_-imageBytes_))return nullptr;
    auto makeRoom=[&] {
        while(!images_.empty() && imageBytes_+result.bytes>imageBudget_) {
            // A draw in progress may already have chosen this view for an earlier slot.
            // Reserve its lifetime before taking a victim out of the index.
            if(drawDepth_)retiredViews_.emplace_back();
            const auto oldest=imageVictims_.oldest(images_,orphanSweep_,true);
            if(drawDepth_)retiredViews_.back()=std::move(oldest->second.view);
            imageMemo_.fill({});
            if(auto& e=imageFast_[fastPtrHash(oldest->first,kImageFastShift)];e.key==oldest->first)e={};
            if(oldest->second.source && oldest->second.source->gpuImgLink.owner==instanceId_) {
                oldest->second.source->gpuImgLink.owner=0;oldest->second.source->gpuImgLink.entry=nullptr;
            }
            imageBytes_-=oldest->second.bytes;images_.erase(oldest);
        }
    };
    if(!source->generatedSubtitleFont)makeRoom();
    if(bc) {
        if(uploadNativeBlocks(device_.Get(),desc,*bc,result.view.GetAddressOf())) {
            ++bcUploads_;bcUploadBytes_+=result.bytes;bcExpandedBytes_+=rgbaBytes;
        } else {
            // Unsupported format or allocation failure. Retry the unchanged
            // decoded source only after rechecking the larger residency cost.
            ++bcFallbacks_;
            result.view.Reset();
            result.bytes=rgbaBytes;
            if(speculative && (imageBytes_>imageBudget_ || result.bytes>imageBudget_-imageBytes_))return nullptr;
            makeRoom();
        }
    }
    // A driver can decline an immutable BC image. Restore the exact RGBA
    // bytes without a guest-memory read or a new generation in the cache.
    ColorImage fallback;
    const auto* rgba=source.get();
    if(!result.view && source->blocksOnly) {
        if(!Native::expandWorldImage(*source,fallback))return nullptr;
        rgba=&fallback;
    }
    Ptr<ID3D11Texture2D> texture;
    if(!result.view && source->authoredMips && source->firstMip==0) {
        // Owned authored levels are complete and never written after upload.
        // Initialize every face/mip at creation to avoid separate immediate-
        // context transfers (and their driver synchronization) per level.
        desc.Usage=D3D11_USAGE_IMMUTABLE;
        std::vector<D3D11_SUBRESOURCE_DATA> initial(size_t(desc.MipLevels)*desc.ArraySize);
        for(unsigned mip=0;mip<desc.MipLevels;++mip) {
            const auto& pixels=mip?rgba->mips[mip-1]:rgba->pixels;
            const unsigned width=(std::max)(1u,source->width>>mip),height=(std::max)(1u,source->height>>mip);
            const unsigned faceBytes=width*height*4;
            for(unsigned f=0;f<source->faces;++f)
                initial[D3D11CalcSubresource(mip,f,desc.MipLevels)]={
                    pixels.data()+size_t(f)*faceBytes,width*4,faceBytes};
        }
        check(device_->CreateTexture2D(&desc,initial.data(),&texture),"world authored image");
    } else if(!result.view) {
        check(device_->CreateTexture2D(&desc,nullptr,&texture),"world image");
        for(unsigned mip=source->firstMip;mip<=source->mips.size();++mip) {
            const auto& pixels=mip?rgba->mips[mip-1]:rgba->pixels;
            const unsigned width=(std::max)(1u,source->width>>mip),height=(std::max)(1u,source->height>>mip);
            for(unsigned f=0;f<source->faces;++f)context_->UpdateSubresource(texture.Get(),D3D11CalcSubresource(mip,f,desc.MipLevels),nullptr,
                pixels.data()+size_t(f)*width*height*4,width*4,0);
        }
    }
    if(!result.view)check(createWorldTextureView(device_.Get(),texture.Get(),desc,&result.view),"world image view");
    if(!source->authoredMips)context_->GenerateMips(result.view.Get());
    if(source->generatedSubtitleFont)makeRoom();
    const auto cached=images_.emplace(source.get(),std::move(result)).first;
    imageVictims_.admitted(cached->first,cached->second,orphanSweep_);
    if(cached->second.source) {
        cached->second.source->gpuImgLink.entry=&cached->second;
        cached->second.source->gpuImgLink.owner=instanceId_;
    }
    imageBytes_+=cached->second.bytes;++imageUploads_;
    const double uploadMs=millisBetween(imageStart,std::chrono::steady_clock::now());
    noteWorstUpload(uploadMs,cached->second.bytes,"image");
    if(speculative) {
        ++workTotals_.preloadUploads;
        workTotals_.preloadBytes+=cached->second.bytes;
        workTotals_.preloadMs+=uploadMs;
    }
    if(!speculative) {
        imageFast_[fastPtrHash(source.get(),kImageFastShift)]={
            source.get(),&cached->second,cached->second.view.Get(),
            uint8_t(source->faces),uint8_t(source->firstMip),uint8_t(source->promptOrigin)
        };
    }
    return &cached->second;
}
WorldRendererD3D11::Surface& WorldRendererD3D11::surface(uint64_t key,uint32_t width,uint32_t height,bool depth) {
    auto& s=surfaces_[key];
    if (s.texture && s.width>=width && s.height>=height) return s;
    const auto surfaceStart=std::chrono::steady_clock::now();
    Native::StallProfiler::Scope stallSurface(Native::StallProfiler::Section::Rendering,
                                             "WorldRendererD3D11 surface allocation");
    synchronizeSurface(s,true);
    const auto old=s;
    width=(std::max)(old.width,width);height=(std::max)(old.height,height);
    if(!width || !height || width>D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION/scale_ || height>D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION/scale_)
        throw std::invalid_argument("Scaled world surface exceeds GPU dimensions");
    s={};s.width=width;s.height=height;
    D3D11_TEXTURE2D_DESC desc{};desc.Width=width*scale_;desc.Height=height*scale_;desc.MipLevels=desc.ArraySize=desc.SampleDesc.Count=1;
    desc.Format=depth?DXGI_FORMAT_R24G8_TYPELESS:DXGI_FORMAT_R16G16B16A16_FLOAT;
    desc.BindFlags=(depth?D3D11_BIND_DEPTH_STENCIL:D3D11_BIND_RENDER_TARGET)|D3D11_BIND_SHADER_RESOURCE;
    check(device_->CreateTexture2D(&desc,nullptr,&s.texture),"world surface");
    D3D11_SHADER_RESOURCE_VIEW_DESC srv{};srv.ViewDimension=D3D11_SRV_DIMENSION_TEXTURE2D;srv.Texture2D.MipLevels=1;
    srv.Format=depth?DXGI_FORMAT_R24_UNORM_X8_TYPELESS:desc.Format;
    check(device_->CreateShaderResourceView(s.texture.Get(),&srv,&s.view),"world surface read view");
    if (depth) {
        D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};dsv.ViewDimension=D3D11_DSV_DIMENSION_TEXTURE2D;dsv.Format=DXGI_FORMAT_D24_UNORM_S8_UINT;
        check(device_->CreateDepthStencilView(s.texture.Get(),&dsv,&s.depth),"world depth view");
        s.singleDepth=s.depth;
        srv.Format=DXGI_FORMAT_X24_TYPELESS_G8_UINT;
        check(device_->CreateShaderResourceView(s.texture.Get(),&srv,&s.stencilView),"world stencil view");
        context_->ClearDepthStencilView(s.depth.Get(),D3D11_CLEAR_DEPTH|D3D11_CLEAR_STENCIL,0,0);
        s.cleanDepth=true;s.clearedDepth=0;s.cleanStencil=true;s.clearedStencil=0;
    } else {
        check(device_->CreateRenderTargetView(s.texture.Get(),nullptr,&s.color),"world color view");
        const float zero[4]{};context_->ClearRenderTargetView(s.color.Get(),zero);
        s.cleanColor=true;s.clearedColor={};
    }
    if(old.texture) {
        s.cleanColor=s.cleanDepth=s.cleanStencil=false;
        const D3D11_BOX box{0,0,0,old.width*scale_,old.height*scale_,1};
        context_->OMSetRenderTargets(0,nullptr,nullptr);
        invalidateBindings();
        if(depth) {
            // D3D11 requires equal extents and whole-resource copies whenever
            // a depth/stencil-bound texture participates. Expand between two
            // unbound typeless textures so all packed D24S8 bits survive, with
            // the newly allocated border retaining its cleared zero values.
            D3D11_TEXTURE2D_DESC copyDesc=desc;copyDesc.BindFlags=0;
            Ptr<ID3D11Texture2D> expanded,previous;
            check(device_->CreateTexture2D(&copyDesc,nullptr,&expanded),"expanded depth copy");
            copyDesc.Width=old.width*scale_;copyDesc.Height=old.height*scale_;
            check(device_->CreateTexture2D(&copyDesc,nullptr,&previous),"previous depth copy");
            context_->CopyResource(previous.Get(),old.texture.Get());
            context_->CopyResource(expanded.Get(),s.texture.Get());
            context_->CopySubresourceRegion(expanded.Get(),0,0,0,0,previous.Get(),0,&box);
            context_->CopyResource(s.texture.Get(),expanded.Get());
        } else context_->CopySubresourceRegion(s.texture.Get(),0,0,0,0,old.texture.Get(),0,&box);
    }
    attachMultisample(s,sampleCount_,bool(old.texture));
    noteWorstUpload(millisBetween(surfaceStart,std::chrono::steady_clock::now()),
        size_t(desc.Width)*desc.Height*(depth?4:8)*sampleCount_,depth?"surface-depth":"surface-color");
    return s;
}
void WorldRendererD3D11::transfer(ID3D11ShaderResourceView* source,ID3D11RenderTargetView* target,
                                  const std::array<uint32_t,4>& rectangle,const std::array<uint32_t,2>& offset,float scale) {
    if(!bindingsValid_) {
        std::array<ID3D11ShaderResourceView*,16> empty{};context_->PSSetShaderResources(0,16,empty.data());
    } else {
        unsigned first=16,last=0;
        for(unsigned i=0;i<16;++i)if(boundViews_[i]) {if(first==16)first=i;last=i;boundViews_[i]=nullptr;}
        if(first<16)context_->PSSetShaderResources(first,last-first+1,boundViews_.data()+first);
    }
    const bool hadValidBindings=bindingsValid_;
    invalidateBindings();
    context_->OMSetRenderTargets(1,&target,nullptr);context_->OMSetDepthStencilState(transferDepth_.Get(),0);
    context_->OMSetBlendState(nullptr,nullptr,~0u);context_->RSSetState(transferRaster_.Get());
    // Both ends of a resolve have the same integer scale. Keep the Load shader
    // in physical pixels; the guest rectangle (including its fringe) is intact.
    const D3D11_VIEWPORT viewport{float(offset[0]*scale_),float(offset[1]*scale_),float((rectangle[2]-rectangle[0])*scale_),float((rectangle[3]-rectangle[1])*scale_),0,1};
    context_->RSSetViewports(1,&viewport);
    const float constants[]{float(rectangle[0]*scale_),float(rectangle[1]*scale_),float(rectangle[2]*scale_),float(rectangle[3]*scale_),float(offset[0]*scale_),float(offset[1]*scale_),scale,0};
    if(constantRing_.enabled()) {
        const auto slice=constantRing_.write(constants,sizeof(constants));
        ++worldConstantUpdates;
        constantRing_.bindPS(0,slice);
    } else {
        updateConstants(context_.Get(),transferConstants_.Get(),constants,sizeof(constants));
        ID3D11Buffer* buffer=transferConstants_.Get();context_->PSSetConstantBuffers(0,1,&buffer);
    }
    context_->IASetInputLayout(nullptr);context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(transferVertex_.Get(),nullptr,0);context_->PSSetShader(transferPixel_.Get(),nullptr,0);
    if(!hadValidBindings) {
        context_->GSSetShader(nullptr,nullptr,0);context_->HSSetShader(nullptr,nullptr,0);context_->DSSetShader(nullptr,nullptr,0);
    }
    context_->PSSetShaderResources(0,1,&source);
    // An engine resolve copies pixels; its native helper triangle is not
    // geometry contributing to the original exposure histogram.
    const bool histogramPaused=pauseHistogram();context_->Draw(3,0);
    if(histogramPaused)resumeHistogram();
    ID3D11ShaderResourceView* nullSrv=nullptr;
    context_->PSSetShaderResources(0,1,&nullSrv);context_->OMSetRenderTargets(0,nullptr,nullptr);
}
ID3D11ShaderResourceView* WorldRendererD3D11::logicalBloomView(Surface& source) {
    if(source.logicalTexture && blurRectEmpty(source.logicalDirty))return source.logicalView.Get();
    if(!source.logicalTexture) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width=source.width;desc.Height=source.height;
        desc.MipLevels=desc.ArraySize=desc.SampleDesc.Count=1;
        // Keep dim subpixel lights: averaging into UNORM can round their
        // energy to zero before the original fetch exponent is applied.
        desc.Format=DXGI_FORMAT_R32G32B32A32_FLOAT;
        desc.BindFlags=D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_RENDER_TARGET;
        Ptr<ID3D11Texture2D> texture;
        Ptr<ID3D11ShaderResourceView> view;
        Ptr<ID3D11RenderTargetView> target;
        check(device_->CreateTexture2D(&desc,nullptr,&texture),"logical bloom texture");
        check(device_->CreateShaderResourceView(texture.Get(),nullptr,&view),"logical bloom view");
        check(device_->CreateRenderTargetView(texture.Get(),nullptr,&target),"logical bloom target");
        source.logicalTexture=std::move(texture);source.logicalView=std::move(view);source.logicalTarget=std::move(target);
        source.logicalDirty={0,0,source.width,source.height};
    }
    invalidateBindings();
    std::array<ID3D11ShaderResourceView*,16> empty{};
    context_->PSSetShaderResources(0,16,empty.data());
    auto* target=source.logicalTarget.Get();
    context_->OMSetRenderTargets(1,&target,nullptr);
    context_->OMSetDepthStencilState(transferDepth_.Get(),0);
    context_->OMSetBlendState(nullptr,nullptr,~0u);context_->RSSetState(transferRaster_.Get());
    // SV_Position remains absolute in the sub-viewport. Each logical texel
    // depends exclusively on its own physical pixel block.
    const auto& dirty=source.logicalDirty;
    const D3D11_VIEWPORT viewport{float(dirty[0]),float(dirty[1]),float(dirty[2]-dirty[0]),float(dirty[3]-dirty[1]),0,1};
    context_->RSSetViewports(1,&viewport);
    const float constants[]{0,0,0,0,0,0,1,float(scale_)};
    updateConstants(context_.Get(),transferConstants_.Get(),constants,sizeof(constants));
    auto* buffer=transferConstants_.Get();context_->PSSetConstantBuffers(0,1,&buffer);
    context_->IASetInputLayout(nullptr);context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(transferVertex_.Get(),nullptr,0);context_->PSSetShader(logicalPixel_.Get(),nullptr,0);
    context_->GSSetShader(nullptr,nullptr,0);context_->HSSetShader(nullptr,nullptr,0);context_->DSSetShader(nullptr,nullptr,0);
    auto* view=source.view.Get();context_->PSSetShaderResources(0,1,&view);
    const bool histogramPaused=pauseHistogram();
    {GpuPassProfiler::ScopedSpan gpuSpan(gpuPassProfiler_,GpuPassBucket::BloomBlur);context_->Draw(3,0);}
    if(histogramPaused)resumeHistogram();
    context_->PSSetShaderResources(0,16,empty.data());context_->OMSetRenderTargets(0,nullptr,nullptr);
    source.logicalDirty={};
    return source.logicalView.Get();
}
bool WorldRendererD3D11::resolve(const Native::WorldResolve& r) {
    Native::StallProfiler::Scope stallRender(Native::StallProfiler::Section::Rendering, "WorldRendererD3D11::resolve");
    Native::setRenderSamplePhase(Native::RenderSamplePhase::resolve);
    const unsigned command=captureFrame_?captureCommand_++:0;
    const unsigned attachment=r.flags&7;const bool depth=attachment==4;
    auto reject=[&](unsigned reason,unsigned sourceWidth=0,unsigned sourceHeight=0) {
        if(captureFrame_)Native::traceWorldResolve(r,inspection_,command,reason);
        static const bool probe=std::getenv("DARK_EFFECT_PROBE")!=nullptr;
        static std::array<unsigned,8> reports{};
        constexpr const char* causes[]{"unused","descriptor","source-missing","depth-format",
            "format","empty-rectangle","source-extent","destination-extent"};
        // Normal user runs need the reason for a failed scene copy too. Keep
        // separate, bounded budgets so a repeated early failure cannot hide a
        // later execution-effect failure of a different kind.
        if(reports[reason]<(probe?32u:8u)) {
            ++reports[reason];
            std::fprintf(stderr,"[ResolveEvidence] reason=%u cause=%s present=%llu flags=%08X source=%08X sourceSize=%ux%u destination=%08X storage=%08X destinationSize=%ux%u viewport=%u,%u,%u,%u rectangle=%u,%u,%u,%u offset=%u,%u format=%u face=%u mip=%u surfaceKey=%016llX layout=%08X info=%08X\n",
                reason,causes[reason],static_cast<unsigned long long>(presentCount_),r.flags,
                attachment<5?r.targets[attachment]:0,sourceWidth,sourceHeight,
                r.destination.object,r.destination.storage,r.destination.width,r.destination.height,
                r.viewport[0],r.viewport[1],r.viewport[2],r.viewport[3],r.rectangle[0],r.rectangle[1],
                r.rectangle[2],r.rectangle[3],r.offset[0],r.offset[1],r.destination.format,r.face,r.mip,
                static_cast<unsigned long long>(r.surfaceKey(attachment)),
                attachment<5?r.surfaceBindings[attachment].layout:0,attachment<5?r.surfaceBindings[attachment].info:0);
        }
        return false;
    };
    if(attachment>4 || !r.destination.object || !r.destination.width || !r.destination.height ||
       r.destination.width>4096 || r.destination.height>4096 || r.mip ||
       (r.destination.faces!=1 && r.destination.faces!=6) || r.face>=r.destination.faces) return reject(1);
    auto src=surfaces_.find(r.surfaceKey(attachment));
    if(src==surfaces_.end())return reject(2);
    if(r.rectangle[0]>=r.rectangle[2] || r.rectangle[1]>=r.rectangle[3])
        return reject(5,src->second.width,src->second.height);
    if(r.rectangle[2]>src->second.width || r.rectangle[3]>src->second.height) {
        // A guest frontbuffer can request a final partial tile beyond the
        // drawn EDRAM extent (1290 vs 1288 pixels at 1080p). Preserve its
        // drawn pixels and clear only the undrawn fringe before copying.
        const auto missingWidth=r.rectangle[2]>src->second.width?r.rectangle[2]-src->second.width:0u;
        const auto missingHeight=r.rectangle[3]>src->second.height?r.rectangle[3]-src->second.height:0u;
        if(missingWidth>7 || missingHeight>7 ||
           uint64_t(r.rectangle[2])>uint64_t(r.viewport[0])+r.viewport[2] ||
           uint64_t(r.rectangle[3])>uint64_t(r.viewport[1])+r.viewport[3])
            return reject(6,src->second.width,src->second.height);
        surface(r.surfaceKey(attachment),r.rectangle[2],r.rectangle[3],depth);
    }
    if(uint64_t(r.offset[0])+r.rectangle[2]-r.rectangle[0]>r.destination.width ||
       uint64_t(r.offset[1])+r.rectangle[3]-r.rectangle[1]>r.destination.height)
        return reject(7,src->second.width,src->second.height);
    DXGI_FORMAT format;
    switch(r.destination.format) {
        case 6:format=DXGI_FORMAT_R8G8B8A8_UNORM;break;
        // The original display PWL ramp consumes all ten frontbuffer bits.
        // Quantizing its shadow inputs to eight bits before calibration loses
        // values that the console retains, even when the host display is 8bpc.
        case 54:format=DXGI_FORMAT_R10G10B10A2_UNORM;break;
        case 26:format=DXGI_FORMAT_R16G16B16A16_UNORM;break;
        case 23:if(!depth)return reject(3);format=DXGI_FORMAT_R32_FLOAT;break;
        default:return reject(4);
    }
    auto& dest=resolved_[r.destination.key()];resolvedFilter_|=resolvedBit(r.destination.key());
    const bool destMatches=dest.texture && dest.width==r.destination.width && dest.height==r.destination.height &&
        dest.format==format && dest.arraySize==r.destination.faces;
    if(!destMatches) {
        dest={};dest.width=r.destination.width;dest.height=r.destination.height;
        dest.format=format;dest.arraySize=r.destination.faces;
        D3D11_TEXTURE2D_DESC desc{};desc.Width=dest.width*scale_;desc.Height=dest.height*scale_;desc.MipLevels=desc.SampleDesc.Count=1;desc.ArraySize=r.destination.faces;
        if(desc.ArraySize==6)desc.MiscFlags=D3D11_RESOURCE_MISC_TEXTURECUBE;
        desc.Format=format;desc.BindFlags=D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_RENDER_TARGET;
        check(device_->CreateTexture2D(&desc,nullptr,&dest.texture),"resolved texture");
        if(desc.ArraySize==1)check(device_->CreateRenderTargetView(dest.texture.Get(),nullptr,&dest.color),"resolved target");
        else for(unsigned f=0;f<6;++f) {
            D3D11_RENDER_TARGET_VIEW_DESC rtv{};rtv.Format=format;rtv.ViewDimension=D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
            rtv.Texture2DArray.FirstArraySlice=f;rtv.Texture2DArray.ArraySize=1;
            check(device_->CreateRenderTargetView(dest.texture.Get(),&rtv,&dest.faces[f]),"resolved cube face");
        }
        check(createWorldTextureView(device_.Get(),dest.texture.Get(),desc,&dest.view),"resolved view");
        const float zero[4]{};
        if(dest.color)context_->ClearRenderTargetView(dest.color.Get(),zero);
        else for(auto& face:dest.faces)context_->ClearRenderTargetView(face.Get(),zero);
        dest.cleanColor=true;dest.clearedColor={};
    }
    const std::array<uint32_t,4> resolveRegion{r.rectangle[0],r.rectangle[1],
        (r.rectangle[2]+7u)&~7u,(r.rectangle[3]+7u)&~7u};
    auto copied=resolveRegion;
    // Round and clip in logical pixels before transfer scales the coordinates.
    // The guest copy's expanded fringe can extend into allocation padding.
    copied[2]=uint32_t((std::min)({uint64_t(resolveRegion[2]),uint64_t(src->second.width),
        uint64_t(r.rectangle[0])+r.destination.width-r.offset[0]}));
    copied[3]=uint32_t((std::min)({uint64_t(resolveRegion[3]),uint64_t(src->second.height),
        uint64_t(r.rectangle[1])+r.destination.height-r.offset[1]}));
    const bool skipMotionResolve=motionMapSkipped_ && !depth && attachment==0 &&
        r.surfaceBindings[0].completed && r.surfaceKey(0)==motionMapColorKey_ &&
        destMatches && !inspectFrame_ && !captureFrame_;
    const bool skipCleanResolve=!depth && r.destination.faces==1 && destMatches &&
        src->second.cleanColor && dest.cleanColor &&
        src->second.clearedColor==dest.clearedColor && r.exponent==0 &&
        (dest.format==DXGI_FORMAT_R16G16B16A16_FLOAT || src->second.clearedColor==std::array<float,4>{}) &&
        !inspectFrame_ && !captureFrame_;
    if(skipMotionResolve || skipCleanResolve) {
        if(skipMotionResolve)motionMapSkipped_=false;
    } else {
        if(!depth && attachment==0 && r.surfaceKey(0)==motionMapColorKey_)motionMapSkipped_=false;
        if(gpuPassProfiler_.active()) {
            const uint32_t rw=copied[2]-copied[0],rh=copied[3]-copied[1];
            const bool fullRect=(copied[0]==0 && copied[1]==0 &&
                copied[2]==r.destination.width && copied[3]==r.destination.height &&
                r.offset[0]==0 && r.offset[1]==0 &&
                src->second.width==r.destination.width && src->second.height==r.destination.height);
            const uint8_t clearFlags=uint8_t(((r.flags&0x100)?1u:0u)|((r.flags&0x200)?2u:0u));
            const uint64_t key=(uint64_t(depth?1u:0u)<<63) |
                (uint64_t(r.destination.format&0x3FFu)<<53) |
                (uint64_t(r.exponent!=0?1u:0u)<<52) |
                (uint64_t(r.destination.faces&0xFu)<<48) |
                (uint64_t(fullRect?1u:0u)<<47) |
                (uint64_t(clearFlags&3u)<<45) |
                (uint64_t(rw&0xFFFFu)<<16) |
                uint64_t(rh&0xFFFFu);
            auto& entry=resolveProfile_[key];
            if(!entry.count) {
                entry.destFmt=r.destination.format;
                entry.width=uint16_t(rw);
                entry.height=uint16_t(rh);
                entry.depth=depth?1u:0u;
                entry.expNonZero=(r.exponent!=0)?1u:0u;
                entry.faces=uint8_t(r.destination.faces);
                entry.fullRect=fullRect?1u:0u;
                entry.clearFlags=clearFlags;
            }
            ++entry.count;
            entry.pixels+=uint64_t(rw)*rh;
        }
        GpuPassProfiler::ScopedSpan gpuSpan(gpuPassProfiler_,GpuPassBucket::Resolve);
        synchronizeSurface(src->second);
        transfer(src->second.view.Get(),r.destination.faces==6?dest.faces[r.face].Get():dest.color.Get(),copied,r.offset,std::exp2(float(r.exponent)));
    }
    dest.cleanColor=skipCleanResolve;
    // A partial resolve can retain a disjoint blur region, but never infer that
    // copied allocation fringe was produced by the Gaussian. An overlapping
    // ordinary write discards the old proof before any new proof is installed.
    const BlurRect written{r.offset[0],r.offset[1],r.offset[0]+copied[2]-copied[0],r.offset[1]+copied[3]-copied[1]};
    if(dest.logicalTexture && !skipMotionResolve && !skipCleanResolve)
        dest.logicalDirty=blurRectBounds(dest.logicalDirty,written);
    invalidateBlurRect(dest.logicalBlurRegion,written);
    if(!depth && r.destination.faces==1) {
        auto known=blurRectIntersection(src->second.logicalBlurRegion,copied);
        if(!blurRectEmpty(known)) {
            for(unsigned c=0;c<2;++c) {
                known[c]=known[c]-copied[c]+r.offset[c];
                known[c+2]=known[c+2]-copied[c]+r.offset[c];
            }
            // The part of the old proof this copy did not overwrite stays valid.
            dest.logicalBlurRegion=blurRectMerge(dest.logicalBlurRegion,known);
        }
    } else dest.logicalBlurRegion={};
    // Record the completed transfer before any separately recorded resolve
    // clears; the command order is the render consumer's actual execution.
    if(captureFrame_)Native::traceWorldResolve(r,inspection_,command,0,&copied);
    // Retain the first two completed full-viewport HDR color copies at their
    // actual write points, before a later resolve overwrites the same object.
    // This is observational, explicit-inspection only, and shares the existing
    // two-frame/128 MiB limits. A failed readback still consumes its attempt.
    if(captureFrame_ && captureFullColorResolves_<2 && attachment==0 &&
       r.destination.format==26 && r.destination.faces==1 &&
       r.viewport[0]==0 && r.viewport[1]==0 &&
       r.destination.width==r.viewport[2] && r.destination.height==r.viewport[3] &&
       copied==std::array<uint32_t,4>{0,0,r.destination.width,r.destination.height} &&
       r.offset==std::array<uint32_t,2>{0,0}) {
        const unsigned pass=captureFullColorResolves_++;
        // GPU records join the resolve command; ~0u means no associated draw.
        captureTextureReadback(dest.texture.Get(),command,~0u,pass,
            "full-color-resolve","resolved-color",r.destination.key(),0);
    }
    if(captureFrame_ && otherWorldProbe_ && !depth) {
        if(otherWorldPhase_==1 && r.surfaceKey(attachment)==otherWorldSurface_) {
            otherWorldMask_=r.destination.key();otherWorldPhase_=2;
            captureTextureReadback(dest.texture.Get(),command,otherWorldGrainDraw_,1,
                "ow1-full-resolve","ow-resolved-mask",otherWorldMask_,0);
        } else if(otherWorldPhase_==3 && r.destination.key()==otherWorldMask_) {
            otherWorldPhase_=4;
            captureTextureReadback(dest.texture.Get(),command,otherWorldCopyDraw_,2,
                "mask-copy-half-resolve","ow-resolved-mask",otherWorldMask_,0);
        }
    }
    auto clearSource=[&](unsigned slot,const Surface& target,bool depth) {
        Native::WorldClear reset;reset.flags=depth?48:1;reset.targets[depth?4:0]=r.targets[slot];
        reset.surfaceBindings[depth?4:0]=r.surfaceBindings[slot];
        reset.viewport={0,0,target.width,target.height};reset.color=r.color;reset.depth=r.depth;reset.stencil=r.stencil;
        // Original82865FD0 expands right/bottom to eight pixels before its
        // resolve draw. Clear only that source region, clipped to each retained
        // attachment, without resizing it or shifting by destination offset.
        reset.rectangle=std::array<int32_t,4>{int32_t(resolveRegion[0]),int32_t(resolveRegion[1]),
            int32_t(resolveRegion[2]),int32_t(resolveRegion[3])};
        clear(reset);
    };
    if((r.flags&0x100) && !depth)clearSource(attachment,src->second,false);
    if((r.flags&0x200) && r.targets[4]) {
        auto it=surfaces_.find(r.surfaceKey(4));
        if(it!=surfaces_.end())clearSource(4,it->second,true);
    }
    return true;
}
bool WorldRendererD3D11::tryDirectPresent(const Native::WorldTexture& texture,uint32_t expectedWidth,uint32_t expectedHeight,DXGI_FORMAT expectedFormat,ID3D11ShaderResourceView*& outView) {
    outView=nullptr;
    if(captureFrame_)return false;
    const auto it=resolved_.find(texture.key());
    if(it==resolved_.end() || !it->second.texture || !it->second.view)return false;
    D3D11_TEXTURE2D_DESC src{};it->second.texture->GetDesc(&src);
    if(src.Width!=expectedWidth || src.Height!=expectedHeight || src.Format!=expectedFormat ||
       src.SampleDesc.Count!=1 || src.ArraySize!=1)return false;
    outView=it->second.view.Get();
    ++presentCount_;
    return true;
}
bool WorldRendererD3D11::present(const Native::WorldTexture& texture,ID3D11Texture2D* target,bool countPresent) {
    Native::StallProfiler::Scope stallRender(Native::StallProfiler::Section::Rendering, "WorldRendererD3D11::present frontbuffer");
    Native::setRenderSamplePhase(Native::RenderSamplePhase::copy);
    const unsigned command=captureFrame_?captureCommand_++:0;
    auto result=[&](unsigned reason) {
        if(captureFrame_)Native::traceWorldPresent(texture,inspection_,command,reason);
        return reason==0;
    };
    const auto it=resolved_.find(texture.key());if(it==resolved_.end() || !target)return result(1);
    D3D11_TEXTURE2D_DESC src{},dest{};it->second.texture->GetDesc(&src);target->GetDesc(&dest);
    if(src.Width!=dest.Width || src.Height!=dest.Height)return result(2);
    GpuPassProfiler::ScopedSpan gpuSpan(gpuPassProfiler_,GpuPassBucket::PresentCopy);
    if(src.Format==dest.Format) {
        context_->OMSetRenderTargets(0,nullptr,nullptr);invalidateBindings();context_->CopyResource(target,it->second.texture.Get());
    } else {
        // Explicit compatibility conversion for callers with an 8-bit render
        // target. The live preview uses matching R10 storage, so its original
        // gamma stage still receives the unmodified ten-bit frontbuffer.
        if(src.Format!=DXGI_FORMAT_R10G10B10A2_UNORM || dest.Format!=DXGI_FORMAT_R8G8B8A8_UNORM ||
           src.ArraySize!=1 || dest.ArraySize!=1 || dest.MipLevels!=1 || dest.SampleDesc.Count!=1 ||
           !(dest.BindFlags&D3D11_BIND_RENDER_TARGET))return result(2);
        Ptr<ID3D11RenderTargetView> view;
        check(device_->CreateRenderTargetView(target,nullptr,&view),"present compatibility target");
        transfer(it->second.view.Get(),view.Get(),{0,0,it->second.width,it->second.height},{0,0},1);
    }
    if(countPresent)++presentCount_;
    return result(0);
}
WorldRendererD3D11::Ptr<ID3D11Query> WorldRendererD3D11::acquireHistogramQuery() {
    if(!histogramQueryPool_.empty()) {
        Ptr<ID3D11Query> query=std::move(histogramQueryPool_.back());
        histogramQueryPool_.pop_back();
        return query;
    }
    Ptr<ID3D11Query> query;
    D3D11_QUERY_DESC desc{D3D11_QUERY_OCCLUSION,0};
    check(device_->CreateQuery(&desc,&query),"histogram query");
    return query;
}
void WorldRendererD3D11::releaseHistogramQuery(Ptr<ID3D11Query>&& query) noexcept {
    if(query && histogramQueryPool_.size()<64)histogramQueryPool_.push_back(std::move(query));
}
void WorldRendererD3D11::histogram(const std::shared_ptr<Native::WorldQuery>& query,bool begin) {
    Native::setRenderSamplePhase(Native::RenderSamplePhase::queries);
    if(!query || !query->result)throw std::invalid_argument("Missing histogram query owner");
    if(begin) {
        if(activeHistogram_.source)throw std::invalid_argument("Nested histogram query");
        activeHistogram_.source=query;
        activeHistogram_.scale=scale_;
        activeHistogram_.samples=sampleCount_;
        activeHistogram_.query=acquireHistogramQuery();
        context_->Begin(activeHistogram_.query.Get());
    } else {
        if(activeHistogram_.source!=query)throw std::invalid_argument("Unmatched histogram query end");
        context_->End(activeHistogram_.query.Get());
        pendingHistograms_.push_back(std::move(activeHistogram_));activeHistogram_={};
    }
}
bool WorldRendererD3D11::pauseHistogram() {
    // An outer clear can already own the pause while another attachment grows.
    // Only the scope that ends a live segment should resume the measurement.
    if(!activeHistogram_.source || !activeHistogram_.query)return false;
    context_->End(activeHistogram_.query.Get());
    activeHistogram_.segments.push_back(std::move(activeHistogram_.query));return true;
}
void WorldRendererD3D11::resumeHistogram() {
    activeHistogram_.query=acquireHistogramQuery();
    context_->Begin(activeHistogram_.query.Get());
}
void WorldRendererD3D11::pollHistograms() {
    Native::StallProfiler::Scope stallRender(Native::StallProfiler::Section::Rendering, "WorldRendererD3D11::pollHistograms");
    Native::setRenderSamplePhase(Native::RenderSamplePhase::queries);
    // Keep completion ordered: an older pending measurement must never replace
    // a newer result. No CPU estimate or synthetic completion is published.
    size_t completed=0;
    for(auto& query:pendingHistograms_) {
        uint64_t samples=0;
        auto collect=[&](ID3D11Query* part) {
            Native::StallProfiler::Scope stallQuery(Native::StallProfiler::Section::Rendering,
                "ID3D11DeviceContext::GetData histogram", 0, 0, reinterpret_cast<uint64_t>(part), "D3D11 query");
            uint64_t value=0;
            const auto hr=context_->GetData(part,&value,sizeof(value),D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if(hr==S_FALSE)return false;
            check(hr,"histogram result");
            if(UINT64_MAX-samples<value)throw std::overflow_error("Histogram sample sum overflow");
            samples+=value;return true;
        };
        bool ready=true;
        for(auto& part:query.segments)if(!collect(part.Get())) {ready=false;break;}
        if(!ready || !collect(query.query.Get()))break;
        // Guest exposure consumes logical pixel counts. Normalize after summing
        // all segments so helper-induced query splits cannot lose extra samples.
        query.source->result->samples.store(samples/(query.scale*query.scale*query.samples),std::memory_order_release);++completed;
    }
    for(size_t i=0;i<completed;++i) {
        releaseHistogramQuery(std::move(pendingHistograms_[i].query));
        for(auto& seg:pendingHistograms_[i].segments)releaseHistogramQuery(std::move(seg));
    }
    pendingHistograms_.erase(pendingHistograms_.begin(),pendingHistograms_.begin()+completed);
}
void WorldRendererD3D11::initializePartialClear() {
    if(clearReady_)return;
    constexpr char source[]=R"(
cbuffer ClearConstants : register(b0) {float4 clearColor;float4 clearDepth;};
float4 clearVS(uint id : SV_VertexID) : SV_Position {
    float2 p=float2((id<<1)&2,id&2);
    return float4(p*float2(2,-2)+float2(-1,1),clearDepth.x,1);
}
float4 clearPS() : SV_Target {return clearColor;}
)";
    auto compile=[&](const char* entry,const char* profile) {
        Native::StallProfiler::Scope stallCompile(Native::StallProfiler::Section::Rendering,
                                                 "WorldRendererD3D11 clear shader compile");
        Ptr<ID3DBlob> code,error;
        const auto hr=D3DCompile(source,sizeof(source)-1,"native_rectangular_clear",nullptr,nullptr,entry,profile,
            D3DCOMPILE_ENABLE_STRICTNESS|D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&code,&error);
        if(FAILED(hr))throw std::runtime_error(error?std::string(static_cast<const char*>(error->GetBufferPointer()),error->GetBufferSize()):"Clear shader compilation failed");
        return code;
    };
    const auto vs=compile("clearVS","vs_5_0"),ps=compile("clearPS","ps_5_0");
    check(device_->CreateVertexShader(vs->GetBufferPointer(),vs->GetBufferSize(),nullptr,&clearVertex_),"clear VS");
    check(device_->CreatePixelShader(ps->GetBufferPointer(),ps->GetBufferSize(),nullptr,&clearPixel_),"clear PS");
    D3D11_BUFFER_DESC cb{};cb.ByteWidth=32;cb.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
    cb.Usage=D3D11_USAGE_DYNAMIC;cb.CPUAccessFlags=D3D11_CPU_ACCESS_WRITE;
    check(device_->CreateBuffer(&cb,nullptr,&clearConstants_),"clear constants");
    D3D11_RASTERIZER_DESC raster{};raster.FillMode=D3D11_FILL_SOLID;raster.CullMode=D3D11_CULL_NONE;
    raster.DepthClipEnable=TRUE;raster.ScissorEnable=TRUE;raster.MultisampleEnable=TRUE;
    check(device_->CreateRasterizerState(&raster,&clearRaster_),"clear rasterizer");
    for(unsigned mask=0;mask<4;++mask) {
        D3D11_DEPTH_STENCIL_DESC depth{};depth.DepthEnable=(mask&1)!=0;depth.DepthFunc=D3D11_COMPARISON_ALWAYS;
        depth.DepthWriteMask=(mask&1)?D3D11_DEPTH_WRITE_MASK_ALL:D3D11_DEPTH_WRITE_MASK_ZERO;
        depth.StencilEnable=(mask&2)!=0;depth.StencilReadMask=depth.StencilWriteMask=255;
        depth.FrontFace={D3D11_STENCIL_OP_REPLACE,D3D11_STENCIL_OP_REPLACE,D3D11_STENCIL_OP_REPLACE,D3D11_COMPARISON_ALWAYS};
        depth.BackFace=depth.FrontFace;
        check(device_->CreateDepthStencilState(&depth,&clearDepthStates_[mask]),"clear depth/stencil state");
    }
    clearReady_=true;
}
void WorldRendererD3D11::clear(const Native::WorldClear& c) {
    Native::StallProfiler::Scope stallRender(Native::StallProfiler::Section::Rendering, "WorldRendererD3D11::clear");
    Native::setRenderSamplePhase(Native::RenderSamplePhase::clear);
    const unsigned command=captureFrame_?captureCommand_++:0;
    unsigned cleared=0;
    const auto width=c.viewport[0]+c.viewport[2],height=c.viewport[1]+c.viewport[3];
    bool initialized=false,histogramPaused=false;
    auto region=[&](Surface& target,bool depth) {
        D3D11_RECT rect{0,0,LONG(target.width),LONG(target.height)};
        if(c.rectangle) {
            const auto& r=*c.rectangle;
            rect={(std::max)(LONG(0),LONG(r[0])),(std::max)(LONG(0),LONG(r[1])),
                  (std::min)(LONG(target.width),LONG(r[2])),(std::min)(LONG(target.height),LONG(r[3]))};
        }
        if(rect.right<=rect.left || rect.bottom<=rect.top) {++emptyClearRegions_;return;}
        ++cleared;
        if(!depth)invalidateBlurRect(target.logicalBlurRegion,
            {uint32_t(rect.left),uint32_t(rect.top),uint32_t(rect.right),uint32_t(rect.bottom)});
        target.resolveDirty=target.stencilDirty=bool(target.multisample);
        if(rect.left==0 && rect.top==0 && rect.right==LONG(target.width) && rect.bottom==LONG(target.height)) {
            if(depth) {
                const bool wantD=(c.flags&16)!=0,wantS=(c.flags&32)!=0;
                const float dVal=std::clamp(c.depth,0.0f,1.0f);
                const uint8_t sVal=UINT8(c.stencil);
                UINT clearFlags=0;
                if(wantD && (!target.cleanDepth || target.clearedDepth!=dVal))clearFlags|=D3D11_CLEAR_DEPTH;
                if(wantS && (!target.cleanStencil || target.clearedStencil!=sVal))clearFlags|=D3D11_CLEAR_STENCIL;
                if(clearFlags) {
                    GpuPassProfiler::ScopedSpan gpuSpan(gpuPassProfiler_,GpuPassBucket::ClearFull);
                    context_->ClearDepthStencilView(target.depth.Get(),clearFlags,dVal,sVal);
                }
                if(wantD){target.cleanDepth=true;target.clearedDepth=dVal;}
                if(wantS){target.cleanStencil=true;target.clearedStencil=sVal;}
            } else {
                if(!target.cleanColor || target.clearedColor!=c.color) {
                    GpuPassProfiler::ScopedSpan gpuSpan(gpuPassProfiler_,GpuPassBucket::ClearFull);
                    context_->ClearRenderTargetView(target.color.Get(),c.color.data());
                    target.cleanColor=true;target.clearedColor=c.color;
                }
            }
            ++fullClearRegions_;return;
        }
        if(depth){target.cleanDepth=false;target.cleanStencil=false;} else target.cleanColor=false;
        if(!initialized) {
            initializePartialClear();invalidateBindings();
            // Clear helper geometry must not contribute to the engine's
            // occlusion-based exposure histogram. Resume the query afterward.
            histogramPaused=pauseHistogram();
            std::array<ID3D11ShaderResourceView*,16> empty{};context_->PSSetShaderResources(0,16,empty.data());
            const std::array<Native::EngineVector,2> constants{c.color,Native::EngineVector{std::clamp(c.depth,0.0f,1.0f),0,0,0}};
            updateConstants(context_.Get(),clearConstants_.Get(),constants.data(),sizeof(constants));
            ID3D11Buffer* buffer=clearConstants_.Get();context_->VSSetConstantBuffers(0,1,&buffer);context_->PSSetConstantBuffers(0,1,&buffer);
            context_->IASetInputLayout(nullptr);context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context_->VSSetShader(clearVertex_.Get(),nullptr,0);
            context_->GSSetShader(nullptr,nullptr,0);context_->HSSetShader(nullptr,nullptr,0);context_->DSSetShader(nullptr,nullptr,0);
            context_->RSSetState(clearRaster_.Get());context_->OMSetBlendState(nullptr,nullptr,~0u);initialized=true;
        }
        rect.left*=LONG(scale_);rect.top*=LONG(scale_);rect.right*=LONG(scale_);rect.bottom*=LONG(scale_);
        const D3D11_VIEWPORT viewport{0,0,float(target.width*scale_),float(target.height*scale_),0,1};
        context_->RSSetViewports(1,&viewport);context_->RSSetScissorRects(1,&rect);
        auto* color=target.color.Get();
        context_->OMSetRenderTargets(depth?0:1,depth?nullptr:&color,depth?target.depth.Get():nullptr);
        context_->OMSetDepthStencilState(clearDepthStates_[depth?((c.flags>>4)&3):0].Get(),UINT8(c.stencil));
        context_->PSSetShader(depth?nullptr:clearPixel_.Get(),nullptr,0);
        {GpuPassProfiler::ScopedSpan gpuSpan(gpuPassProfiler_,GpuPassBucket::ClearPartial);context_->Draw(3,0);}
        ++partialClearRegions_;
    };
    // Separate attachments can have different retained extents. Clearing each
    // independently avoids invalid MRT bindings and preserves unrelated pixels.
    if(c.flags&1)for(unsigned t=0;t<4;++t)if(c.targets[t]) {
        const auto key=c.surfaceKey(t);
        if(motionMapSkipped_ && key==motionMapColorKey_)motionMapSkipped_=false;
        region(surface(key,width,height,false),false);
    }
    if((c.flags&48) && c.targets[4])region(surface(c.surfaceKey(4),width,height,true),true);
    if(histogramPaused)resumeHistogram();
    if(captureFrame_)Native::traceWorldClear(c,inspection_,command,cleared);
}
std::vector<uint8_t> WorldRendererD3D11::readSurface(uint32_t identity,bool depth) {
    return readSurfaceKey(Native::WorldSurfaceBinding::syntheticKey(identity,depth),depth);
}
std::vector<uint8_t> WorldRendererD3D11::readSurface(const Native::WorldSurfaceTargets& targets,unsigned slot) {
    return readSurfaceKey(targets.surfaceKey(slot),slot==4);
}
std::vector<uint8_t> WorldRendererD3D11::readSurfaceKey(uint64_t key,bool depth) {
    const auto it=surfaces_.find(key);
    if (it==surfaces_.end()) return {};
    synchronizeSurface(it->second,true);
    const auto& s=it->second;D3D11_TEXTURE2D_DESC desc{};s.texture->GetDesc(&desc);
    desc.Usage=D3D11_USAGE_STAGING;desc.BindFlags=0;desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    Ptr<ID3D11Texture2D> staging;check(device_->CreateTexture2D(&desc,nullptr,&staging),"world readback texture");
    context_->CopyResource(staging.Get(),s.texture.Get());D3D11_MAPPED_SUBRESOURCE mapped{};
    const auto mapResult=stallProfileMap(context_.Get(),staging.Get(),0,D3D11_MAP_READ,0,&mapped,
                                        "world surface readback Map");
    if(FAILED(mapResult))check(device_->GetDeviceRemovedReason(),"world readback device removal");
    check(mapResult,"world readback map");
    const size_t row=size_t(desc.Width)*(depth?4:8);std::vector<uint8_t> result(row*desc.Height);
    for (unsigned y=0;y<desc.Height;++y) std::memcpy(result.data()+row*y,static_cast<const uint8_t*>(mapped.pData)+size_t(mapped.RowPitch)*y,row);
    context_->Unmap(staging.Get(),0);return result;
}
void WorldRendererD3D11::inspectNextFrame() {
    inspectFrame_=true;++inspection_;inspectedPrograms_.clear();
    smokeRecords_=0;smokeTruncated_=false;smokeDrawOrdinal_=0;
    captureFrame_=inspection_<=2 && Native::worldCaptureEnabled();
    captureCommand_=captureShadowPasses_=captureReflectionPasses_=0;captureGpuBytes_=0;
    captureFinalComposite_=false;
    captureFullColorResolves_=0;
    otherWorldPhase_=otherWorldGrainDraw_=otherWorldCopyDraw_=0;
    otherWorldSurface_=otherWorldMask_=0;
    if(captureFrame_)Native::traceWorldFrame(inspection_,true,presentCount_,scale_);
}
void WorldRendererD3D11::endFrame() {
    if(captureFrame_)Native::traceWorldFrame(inspection_,false,presentCount_,scale_,captureCommand_,smokeDrawOrdinal_);
    captureFrame_=inspectFrame_=false;
    otherWorldPhase_=0;otherWorldSurface_=otherWorldMask_=0;
}
void WorldRendererD3D11::captureTextureReadback(ID3D11Texture2D* texture,unsigned command,unsigned ordinal,unsigned pass,
        std::string_view stage,std::string_view role,uint64_t key,unsigned slot) noexcept {
    // Captures address the completed single-sample representation, even when
    // the active OM attachment stores multisample geometry coverage.
    if(texture)for(auto& [surfaceKey,surface]:surfaces_)if(surface.multisample.Get()==texture || surface.texture.Get()==texture) {
        try {synchronizeSurface(surface,true);texture=surface.texture.Get();}
        catch(...) {texture=nullptr;}
        break;
    }
    D3D11_TEXTURE2D_DESC desc{};if(texture)texture->GetDesc(&desc);
    unsigned pixelBytes=0;std::string_view encoding="raw";
    switch(desc.Format) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:pixelBytes=4;encoding="RGBA8_UNORM";break;
        case DXGI_FORMAT_R16G16B16A16_UNORM:pixelBytes=8;encoding="RGBA16_UNORM-LE";break;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:pixelBytes=8;encoding="RGBA16_FLOAT-LE";break;
        case DXGI_FORMAT_R32G32B32A32_FLOAT:pixelBytes=16;encoding="RGBA32_FLOAT-LE";break;
        case DXGI_FORMAT_R32_FLOAT:pixelBytes=4;encoding="R32_FLOAT-LE";break;
        default:break;
    }
    auto omitted=[&](std::string_view reason,unsigned sub=0,unsigned width=0,unsigned height=0,unsigned row=0) {
        Native::traceWorldGpu(inspection_,command,ordinal,pass,stage,role,key,slot,width,height,
            unsigned(desc.Format),sub,row,encoding,nullptr,0,reason);
    };
    if(!texture){omitted("missing-resource");return;}
    if(!pixelBytes || desc.SampleDesc.Count!=1){omitted("unsupported-layout");return;}
    // Keep the original source representation. In particular, sampled UNORM16
    // plus fetch exponent is different from the FP16 render target before it
    // was resolved. Never apply screenshot gamma, exposure or RGB-only packing.
    for(unsigned slice=0;slice<desc.ArraySize;++slice)for(unsigned mip=0;mip<desc.MipLevels;++mip) {
        const unsigned sub=D3D11CalcSubresource(mip,slice,desc.MipLevels);
        const unsigned width=(std::max)(1u,desc.Width>>mip),height=(std::max)(1u,desc.Height>>mip);
        const unsigned row=width*pixelBytes;const size_t size=size_t(row)*height;
        constexpr size_t limit=128*1024*1024;
        if(size>limit-captureGpuBytes_){omitted("gpu-byte-budget",sub,width,height,row);continue;}
        try {
            D3D11_TEXTURE2D_DESC stagingDesc{};stagingDesc.Width=width;stagingDesc.Height=height;
            stagingDesc.MipLevels=stagingDesc.ArraySize=stagingDesc.SampleDesc.Count=1;
            stagingDesc.Format=desc.Format;stagingDesc.Usage=D3D11_USAGE_STAGING;
            stagingDesc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
            Ptr<ID3D11Texture2D> staging;
            if(FAILED(device_->CreateTexture2D(&stagingDesc,nullptr,&staging))) {
                omitted("staging-create-failed",sub,width,height,row);continue;
            }
            std::vector<uint8_t> pixels(size);
            context_->CopySubresourceRegion(staging.Get(),0,0,0,0,texture,sub,nullptr);
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if(FAILED(stallProfileMap(context_.Get(),staging.Get(),0,D3D11_MAP_READ,0,&mapped,
                                      "world capture texture Map"))) {
                omitted("map-failed",sub,width,height,row);continue;
            }
            for(unsigned y=0;y<height;++y)
                std::memcpy(pixels.data()+size_t(row)*y,
                    static_cast<const uint8_t*>(mapped.pData)+size_t(mapped.RowPitch)*y,row);
            context_->Unmap(staging.Get(),0);captureGpuBytes_+=size;
            Native::traceWorldGpu(inspection_,command,ordinal,pass,stage,role,key,slot,width,height,
                unsigned(desc.Format),sub,row,encoding,pixels.data(),pixels.size());
        } catch(...) {omitted("readback-exception",sub,width,height,row);}
    }
}
void WorldRendererD3D11::captureFinalCompositeDraw(const Native::WorldDraw& draw,unsigned command,unsigned ordinal,
    bool after) noexcept {
    if(!captureFrame_)return;
    constexpr unsigned pass=0;
    const std::string_view stage=after?"final5-after":"final5-before";
    if(!after) {
        // These are the resources and descriptors acquired by the context,
        // including the logical bloom view, rather than guest requests.
        std::array<ID3D11ShaderResourceView*,3> rawViews{};
        std::array<ID3D11SamplerState*,3> rawSamplers{};
        context_->PSGetShaderResources(0,3,rawViews.data());
        context_->PSGetSamplers(0,3,rawSamplers.data());
        constexpr std::string_view roles[]{"final5-scene","final5-bloom","final5-color-lookup"};
        for(unsigned slot=0;slot<3;++slot) {
            Ptr<ID3D11ShaderResourceView> view;view.Attach(rawViews[slot]);
            Ptr<ID3D11SamplerState> sampler;sampler.Attach(rawSamplers[slot]);
            Ptr<ID3D11Texture2D> texture;
            if(view) {
                D3D11_SHADER_RESOURCE_VIEW_DESC desc{};view->GetDesc(&desc);
                Native::traceWorldGpu(inspection_,command,ordinal,pass,stage,"final5-srv-desc",0,slot,
                    sizeof(desc)/4,1,0,0,sizeof(desc),"D3D11_SRV_DESC-LE",&desc,sizeof(desc));
                Ptr<ID3D11Resource> resource;view->GetResource(&resource);resource.As(&texture);
            }
            if(sampler) {
                D3D11_SAMPLER_DESC desc{};sampler->GetDesc(&desc);
                Native::traceWorldGpu(inspection_,command,ordinal,pass,stage,"final5-sampler-desc",0,slot,
                    sizeof(desc)/4,1,0,0,sizeof(desc),"D3D11_SAMPLER_DESC-LE",&desc,sizeof(desc));
            }
            captureTextureReadback(texture.Get(),command,ordinal,pass,stage,roles[slot],
                draw.textureObjects[slot].key(),slot);
        }
    } else {
        ID3D11RenderTargetView* rawTarget=nullptr;context_->OMGetRenderTargets(1,&rawTarget,nullptr);
        Ptr<ID3D11RenderTargetView> view;view.Attach(rawTarget);
        Ptr<ID3D11Texture2D> texture;
        if(view) {Ptr<ID3D11Resource> resource;view->GetResource(&resource);resource.As(&texture);}
        captureTextureReadback(texture.Get(),command,ordinal,pass,stage,"final5-target",draw.surfaceKey(0),0);
    }
}
void WorldRendererD3D11::captureReflectionDraw(const Native::WorldDraw& draw,unsigned command,unsigned ordinal,unsigned pass,
    bool after) noexcept {
    if(!captureFrame_ || !reflectionProbe_ || pass>=4)return;
    const std::string_view stage=after?"water-after":"water-before";
    std::fprintf(stderr,"[ReflectionProbe] inspection=%u present=%llu command=%u draw=%u pass=%u stage=%.*s program=%s flags=%u viewport=%u,%u,%u,%u surface=%016llX\n",
        inspection_,static_cast<unsigned long long>(presentCount_),command,ordinal,pass,int(stage.size()),stage.data(),
        draw.fragmentName.c_str(),draw.fragmentFlags,draw.viewport[0],draw.viewport[1],draw.viewport[2],draw.viewport[3],
        static_cast<unsigned long long>(draw.surfaceKey(0)));
    if(!after)for(unsigned slot:{0u,4u}) {
        ID3D11ShaderResourceView* rawView=nullptr;context_->PSGetShaderResources(slot,1,&rawView);
        Ptr<ID3D11ShaderResourceView> view;view.Attach(rawView);
        Ptr<ID3D11Texture2D> texture;
        if(view) {
            Ptr<ID3D11Resource> resource;view->GetResource(&resource);resource.As(&texture);
            D3D11_SHADER_RESOURCE_VIEW_DESC desc{};view->GetDesc(&desc);
            const auto& requested=draw.textureObjects[slot];
            std::fprintf(stderr,"[ReflectionProbeView] inspection=%u command=%u slot=%u key=%016llX guestFormat=%u exponent=%d srvFormat=%u dimension=%u firstMip=%u mipLevels=%u\n",
                inspection_,command,slot,static_cast<unsigned long long>(requested.key()),requested.format,
                requested.exponent,unsigned(desc.Format),unsigned(desc.ViewDimension),
                desc.ViewDimension==D3D11_SRV_DIMENSION_TEXTURE2D?desc.Texture2D.MostDetailedMip:0,
                desc.ViewDimension==D3D11_SRV_DIMENSION_TEXTURE2D?desc.Texture2D.MipLevels:0);
        }
        captureTextureReadback(texture.Get(),command,ordinal,pass,stage,
            slot==0?"reflection-sampled-texture":"refraction-sampled-texture",draw.textureObjects[slot].key(),slot);
    }
    ID3D11RenderTargetView* rawTarget=nullptr;context_->OMGetRenderTargets(1,&rawTarget,nullptr);
    Ptr<ID3D11RenderTargetView> view;view.Attach(rawTarget);
    Ptr<ID3D11Texture2D> target;
    if(view){Ptr<ID3D11Resource> resource;view->GetResource(&resource);resource.As(&target);}
    captureTextureReadback(target.Get(),command,ordinal,pass,stage,"water-target",draw.surfaceKey(0),0);
}
void WorldRendererD3D11::captureOtherWorldDraw(const Native::WorldDraw& draw,unsigned command,unsigned ordinal,unsigned pass,
    bool after,bool bypassed) noexcept {
    if(!captureFrame_ || !otherWorldProbe_ || pass<1 || pass>4)return;
    constexpr std::string_view stages[4][2]{{"ow1-before","ow1-after"},{"mask-copy-before","mask-copy-after"},
        {"ow2-before","ow2-after"},{"final5-before","final5-after"}};
    const auto stage=stages[pass-1][after?1:0];
    std::fprintf(stderr,"[OtherWorldProbe] inspection=%u present=%llu command=%u draw=%u stage=%.*s bypass=%u flags=%u viewport=%u,%u,%u,%u surface=%016llX timeLevelsW=%g exposure=%g,%g,%g,%g\n",
        inspection_,static_cast<unsigned long long>(presentCount_),command,ordinal,int(stage.size()),stage.data(),
        unsigned(bypassed),draw.fragmentFlags,draw.viewport[0],draw.viewport[1],draw.viewport[2],draw.viewport[3],
        static_cast<unsigned long long>(draw.surfaceKey(0)),double(draw.fragmentConstants[1][3]),
        double(draw.fragmentConstants[0][0]),double(draw.fragmentConstants[0][1]),
        double(draw.fragmentConstants[0][2]),double(draw.fragmentConstants[0][3]));
    if(!after) {
        const unsigned slots=pass==2?1:pass==3?2:3;
        for(unsigned slot=0;slot<slots;++slot) {
            Ptr<ID3D11Texture2D> texture;
            if(bypassed) {
                // An early diagnostic skip never binds its requested resources.
                // Read retained GPU inputs by owned key, not the previous draw's
                // context slots. CPU noise is already in the owned draw capture.
                const auto found=resolved_.find(draw.textureObjects[slot].key());
                if(found!=resolved_.end())texture=found->second.texture;
            } else {
                ID3D11ShaderResourceView* rawView=nullptr;
                context_->PSGetShaderResources(slot,1,&rawView);
                Ptr<ID3D11ShaderResourceView> view;view.Attach(rawView);
                if(view) {
                    Ptr<ID3D11Resource> resource;view->GetResource(&resource);resource.As(&texture);
                    D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};view->GetDesc(&viewDesc);
                    const auto& requested=draw.textureObjects[slot];
                    std::fprintf(stderr,"[OtherWorldProbeView] inspection=%u command=%u slot=%u key=%016llX guestFormat=%u exponent=%d srvFormat=%u dimension=%u firstMip=%u mipLevels=%u\n",
                        inspection_,command,slot,static_cast<unsigned long long>(requested.key()),requested.format,
                        requested.exponent,unsigned(viewDesc.Format),unsigned(viewDesc.ViewDimension),
                        viewDesc.ViewDimension==D3D11_SRV_DIMENSION_TEXTURE2D?viewDesc.Texture2D.MostDetailedMip:0,
                        viewDesc.ViewDimension==D3D11_SRV_DIMENSION_TEXTURE2D?viewDesc.Texture2D.MipLevels:0);
                }
                ID3D11SamplerState* rawSampler=nullptr;context_->PSGetSamplers(slot,1,&rawSampler);
                Ptr<ID3D11SamplerState> sampled;sampled.Attach(rawSampler);
                if(sampled) {
                    D3D11_SAMPLER_DESC samplerDesc{};sampled->GetDesc(&samplerDesc);
                    std::fprintf(stderr,"[OtherWorldProbeSampler] inspection=%u command=%u slot=%u filter=%u address=%u,%u,%u anisotropy=%u lod=%g,%g bias=%g border=%g,%g,%g,%g\n",
                        inspection_,command,slot,unsigned(samplerDesc.Filter),unsigned(samplerDesc.AddressU),
                        unsigned(samplerDesc.AddressV),unsigned(samplerDesc.AddressW),samplerDesc.MaxAnisotropy,
                        double(samplerDesc.MinLOD),double(samplerDesc.MaxLOD),double(samplerDesc.MipLODBias),
                        double(samplerDesc.BorderColor[0]),double(samplerDesc.BorderColor[1]),
                        double(samplerDesc.BorderColor[2]),double(samplerDesc.BorderColor[3]));
                }
            }
            captureTextureReadback(texture.Get(),command,ordinal,pass,stage,
                bypassed?"ow-requested-texture":"ow-sampled-texture",draw.textureObjects[slot].key(),slot);
        }
        // Record the actual uploaded fragment bank and fetch scales as well as
        // the owned draw metadata. This exposes stale bindings without changing
        // any constant, sampler, render target or exposure query.
        if(!bypassed)for(unsigned slot=0;slot<2;++slot) {
            const auto role=slot?"ow-sample-scales-b1":"ow-constants-b0";
            ID3D11Buffer* rawBuffer=nullptr;context_->PSGetConstantBuffers(slot,1,&rawBuffer);
            Ptr<ID3D11Buffer> source;source.Attach(rawBuffer);
            if(!source) {
                Native::traceWorldGpu(inspection_,command,ordinal,pass,stage,role,0,slot,0,0,0,0,0,
                    "float4-LE",nullptr,0,"missing-buffer");continue;
            }
            D3D11_BUFFER_DESC desc{};source->GetDesc(&desc);
            constexpr size_t limit=128*1024*1024;
            auto omitted=[&](std::string_view reason) {
                Native::traceWorldGpu(inspection_,command,ordinal,pass,stage,role,0,slot,desc.ByteWidth/16,1,0,0,
                    desc.ByteWidth,"float4-LE",nullptr,0,reason);
            };
            if(desc.ByteWidth>limit-captureGpuBytes_){omitted("gpu-byte-budget");continue;}
            try {
                std::vector<uint8_t> bytes(desc.ByteWidth);
                desc.Usage=D3D11_USAGE_STAGING;desc.BindFlags=desc.MiscFlags=desc.StructureByteStride=0;
                desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;Ptr<ID3D11Buffer> staging;
                if(FAILED(device_->CreateBuffer(&desc,nullptr,&staging))){omitted("staging-create-failed");continue;}
                context_->CopyResource(staging.Get(),source.Get());D3D11_MAPPED_SUBRESOURCE mapped{};
                if(FAILED(stallProfileMap(context_.Get(),staging.Get(),0,D3D11_MAP_READ,0,&mapped,
                                         "world capture draw Map"))){omitted("map-failed");continue;}
                std::memcpy(bytes.data(),mapped.pData,bytes.size());context_->Unmap(staging.Get(),0);
                captureGpuBytes_+=bytes.size();
                Native::traceWorldGpu(inspection_,command,ordinal,pass,stage,role,0,slot,desc.ByteWidth/16,1,0,0,
                    desc.ByteWidth,"float4-LE",bytes.data(),bytes.size());
            } catch(...) {omitted("readback-exception");}
        }
    }
    Ptr<ID3D11Texture2D> target;
    if(bypassed) {
        const auto found=surfaces_.find(draw.surfaceKey(0));
        if(found!=surfaces_.end())target=found->second.texture;
    } else {
        ID3D11RenderTargetView* rawTarget=nullptr;context_->OMGetRenderTargets(1,&rawTarget,nullptr);
        Ptr<ID3D11RenderTargetView> view;view.Attach(rawTarget);
        if(view){Ptr<ID3D11Resource> resource;view->GetResource(&resource);resource.As(&target);}
    }
    captureTextureReadback(target.Get(),command,ordinal,pass,stage,
        bypassed?"ow-requested-target":"ow-target",draw.surfaceKey(0),0);
}
void WorldRendererD3D11::captureShadow(const Native::WorldDraw& draw,unsigned command,unsigned ordinal,unsigned pass,bool after,
    const std::array<ID3D11ShaderResourceView*,16>& requested) noexcept {
    const std::string_view stage=after?"after":"before";
    if(pass>=8) {
        if(pass==8)Native::traceWorldGpu(inspection_,command,ordinal,pass,stage,"projector",0,0,0,0,0,0,0,"",nullptr,0,"shadow-pass-limit");
        return;
    }
    // Diagnostic copies never change a binding or render state. Read each
    // subresource at the point of use, before later resolves reuse its owner.
    // Alpha is retained bit-for-bit separately: ShadowProj multiplies this
    // channel, and an RGB-only screenshot cannot reveal the stencil result.
    auto snapshot=[&](ID3D11Texture2D* texture,uint64_t key,unsigned slot,std::string_view role,bool alpha) {
        D3D11_TEXTURE2D_DESC desc{};if(texture)texture->GetDesc(&desc);
        const auto encoding=alpha?"R16_FLOAT-alpha":role=="depth-stencil"?"D24S8-LE":"raw";
        auto omitted=[&](std::string_view reason,unsigned sub=0,unsigned width=0,unsigned height=0,unsigned row=0) {
            Native::traceWorldGpu(inspection_,command,ordinal,pass,stage,role,key,slot,width,height,unsigned(desc.Format),sub,row,encoding,nullptr,0,reason);
        };
        if(!texture){omitted("missing-resource");return;}
        unsigned sourcePixelBytes=0;
        switch(desc.Format) {
            case DXGI_FORMAT_R8G8B8A8_UNORM:case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            case DXGI_FORMAT_R32_FLOAT:case DXGI_FORMAT_R24G8_TYPELESS:case DXGI_FORMAT_D24_UNORM_S8_UINT:sourcePixelBytes=4;break;
            case DXGI_FORMAT_R16G16B16A16_FLOAT:case DXGI_FORMAT_R16G16B16A16_UNORM:sourcePixelBytes=8;break;
            default:omitted("unsupported-format");return;
        }
        if(desc.SampleDesc.Count!=1 || (alpha && desc.Format!=DXGI_FORMAT_R16G16B16A16_FLOAT)) {omitted("unsupported-layout");return;}
        for(unsigned slice=0;slice<desc.ArraySize;++slice)for(unsigned mip=0;mip<desc.MipLevels;++mip) {
            const unsigned sub=D3D11CalcSubresource(mip,slice,desc.MipLevels);
            const unsigned width=(std::max)(1u,desc.Width>>mip),height=(std::max)(1u,desc.Height>>mip);
            const unsigned row=width*(alpha?2:sourcePixelBytes);const size_t size=size_t(row)*height;
            constexpr size_t limit=128*1024*1024;
            if(size>limit-captureGpuBytes_) {omitted("gpu-byte-budget",sub,width,height,row);continue;}
            try {
                D3D11_TEXTURE2D_DESC stagingDesc{};stagingDesc.Width=width;stagingDesc.Height=height;
                stagingDesc.MipLevels=stagingDesc.ArraySize=stagingDesc.SampleDesc.Count=1;
                stagingDesc.Format=desc.Format;stagingDesc.Usage=D3D11_USAGE_STAGING;stagingDesc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
                Ptr<ID3D11Texture2D> staging;
                if(FAILED(device_->CreateTexture2D(&stagingDesc,nullptr,&staging))) {omitted("staging-create-failed",sub,width,height,row);continue;}
                // Allocate before mapping, so an allocation failure cannot leave
                // a mapped resource behind in this best-effort diagnostic path.
                std::vector<uint8_t> pixels(size);
                context_->CopySubresourceRegion(staging.Get(),0,0,0,0,texture,sub,nullptr);
                D3D11_MAPPED_SUBRESOURCE mapped{};
                if(FAILED(stallProfileMap(context_.Get(),staging.Get(),0,D3D11_MAP_READ,0,&mapped,
                                         "world capture shadow Map"))) {omitted("map-failed",sub,width,height,row);continue;}
                for(unsigned y=0;y<height;++y) {
                    const auto* source=static_cast<const uint8_t*>(mapped.pData)+size_t(mapped.RowPitch)*y;
                    auto* target=pixels.data()+size_t(row)*y;
                    if(alpha)for(unsigned x=0;x<width;++x)std::memcpy(target+x*2,source+x*8+6,2);
                    else std::memcpy(target,source,row);
                }
                context_->Unmap(staging.Get(),0);captureGpuBytes_+=size;
                Native::traceWorldGpu(inspection_,command,ordinal,pass,stage,role,key,slot,width,height,unsigned(desc.Format),sub,row,encoding,pixels.data(),pixels.size());
            } catch(...) {omitted("readback-exception",sub,width,height,row);}
        }
    };
    // Query the actual context slots, which also exposes an SRV nulled by a
    // conflicting output binding. The draw's requested SRVs alone cannot.
    if(!after) {
        std::array<ID3D11ShaderResourceView*,16> raw{};
        context_->PSGetShaderResources(0,16,raw.data());
        std::array<Ptr<ID3D11ShaderResourceView>,16> actual;
        for(unsigned slot=0;slot<16;++slot)actual[slot].Attach(raw[slot]);
        for(unsigned slot=0;slot<16;++slot)if(requested[slot]) {
            Ptr<ID3D11Resource> resource;Ptr<ID3D11Texture2D> texture;
            if(actual[slot]) {actual[slot]->GetResource(&resource);resource.As(&texture);}
            snapshot(texture.Get(),draw.textureObjects[slot].key(),slot,"texture",false);
        }
    }
    auto color=surfaces_.find(draw.surfaceKey(0));
    ID3D11Texture2D* colorTexture=color==surfaces_.end()?nullptr:color->second.texture.Get();
    if(colorTexture)try {synchronizeSurface(color->second);} catch(...) {colorTexture=nullptr;}
    if(draw.targets[0])snapshot(colorTexture,draw.surfaceKey(0),0,"target-alpha",true);
    auto depth=surfaces_.find(draw.surfaceKey(4));
    ID3D11Texture2D* depthTexture=depth==surfaces_.end()?nullptr:depth->second.texture.Get();
    if(depthTexture)try {synchronizeSurface(depth->second,true);} catch(...) {depthTexture=nullptr;}
    if(draw.targets[4])snapshot(depthTexture,draw.surfaceKey(4),4,"depth-stencil",false);
}
void WorldRendererD3D11::noteWorstUpload(double ms, size_t bytes, const char* kind) {
    if (ms > worstUploadMs_) { worstUploadMs_ = ms; worstUploadBytes_ = bytes; worstUploadKind_ = kind; }
    // Cumulative frame-timeline totals; every upload/creation site reports here.
    const std::string_view name(kind);
    auto& totals = workTotals_;
    if (name == "image") { totals.imageUploadMs += ms; totals.imageUploadBytes += bytes; }
    else if (name.starts_with("surface")) { totals.surfaceMs += ms; ++totals.surfaceCreates; }
    else if (name.ends_with("-transient")) { totals.transientUploadMs += ms; totals.transientUploadBytes += bytes; }
    else { totals.geometryUploadMs += ms; totals.geometryUploadBytes += bytes; ++totals.geometryUploads; }
}
// Screen-space depth fog: keep the depth this pass held before its first depth
// write outside the prepass (WorldDraw::fogDepthSnapshot).
void WorldRendererD3D11::snapshotFogDepth(const Native::WorldDraw& draw) {
    if(!draw.targets[4])return;
    const auto found=surfaces_.find(draw.surfaceKey(4));
    if(found==surfaces_.end())return;
    auto& surface=found->second;
    ID3D11Texture2D* source=surface.multisample?surface.multisample.Get():surface.texture.Get();
    if(!source)return;
    if(surface.fogSnapshotFor!=source) {
        surface.fogSnapshot.Reset();surface.fogSnapshotView.Reset();surface.fogSnapshotFor=nullptr;
        D3D11_TEXTURE2D_DESC desc{};source->GetDesc(&desc);
        check(device_->CreateTexture2D(&desc,nullptr,&surface.fogSnapshot),"fog depth snapshot");
        D3D11_SHADER_RESOURCE_VIEW_DESC view{};view.Format=DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        if(desc.SampleDesc.Count>1)view.ViewDimension=D3D11_SRV_DIMENSION_TEXTURE2DMS;
        else {view.ViewDimension=D3D11_SRV_DIMENSION_TEXTURE2D;view.Texture2D.MipLevels=1;}
        check(device_->CreateShaderResourceView(surface.fogSnapshot.Get(),&view,&surface.fogSnapshotView),"fog depth snapshot view");
        surface.fogSnapshotFor=source;
    }
    GpuPassProfiler::ScopedSpan gpuSpan(gpuPassProfiler_,GpuPassBucket::DepthFog);
    context_->CopyResource(surface.fogSnapshot.Get(),source);
}
// One pass over the draw's viewport in place of its run of per-object fog
// draws. The caller has bound the draw's own fragment constants, textures,
// samplers, blend state, viewport and scissor; this replaces the vertex stage,
// the pixel shader and the depth test, and leaves the cached bindings stale.
bool WorldRendererD3D11::drawScreenFog(const Native::WorldDraw& draw,unsigned fragmentFlags,const D3D11_DEPTH_STENCIL_DESC& originalDepth,
                                       UINT stencilReference,const D3D11_RASTERIZER_DESC& originalRaster,ID3D11RenderTargetView* color,
                                       bool ignoreStencil) {
    if(!color || !draw.targets[4] || fragmentFlags>=screenFogPixel_.size())return false;
    const auto found=surfaces_.find(draw.surfaceKey(4));
    if(found==surfaces_.end())return false;
    auto& surface=found->second;
    const bool multisample=bool(surface.multisample);
    ID3D11Texture2D* texture=multisample?surface.multisample.Get():surface.texture.Get();
    ID3D11ShaderResourceView* stored=multisample?surface.multisampleDepthView.Get():surface.view.Get();
    auto* pixel=screenFogPixel_[fragmentFlags][multisample?1:0].Get();
    if(!texture || !stored || !pixel || !surface.depth)return false;
    Native::ScreenFogMapping mapping;
    struct Constants {float rows[9][4];float control[4];} constants{};
    if(!Native::screenFogMappingFrom(draw.options,draw.constants,mapping) ||
       !Native::screenFogPixelRows(mapping,{double(draw.viewport[0])*scale_,double(draw.viewport[1])*scale_,
            double(draw.viewport[2])*scale_,double(draw.viewport[3])*scale_},draw.depthRange[0],draw.depthRange[1],constants.rows))return false;
    constants.control[0]=draw.fogClearDepth;
    static const bool debugPass=[]{const char* value=std::getenv("DARK_SCREEN_FOG_DEBUG");return value && *value=='1';}();
    constants.control[1]=debugPass?1.0f:0.0f;
    if(surface.fogReadOnlyFor!=surface.depth.Get()) {
        surface.fogReadOnlyDepth.Reset();surface.fogReadOnlyFor=nullptr;
        D3D11_DEPTH_STENCIL_VIEW_DESC view{};view.Format=DXGI_FORMAT_D24_UNORM_S8_UINT;
        view.ViewDimension=multisample?D3D11_DSV_DIMENSION_TEXTURE2DMS:D3D11_DSV_DIMENSION_TEXTURE2D;
        view.Flags=D3D11_DSV_READ_ONLY_DEPTH;
        check(device_->CreateDepthStencilView(texture,&view,&surface.fogReadOnlyDepth),"fog depth view");
        surface.fogReadOnlyFor=surface.depth.Get();
    }
    ID3D11ShaderResourceView* prepass=stored;
    if((draw.screenFog&3)==2) {
        if(surface.fogSnapshotView && surface.fogSnapshotFor==texture)prepass=surface.fogSnapshotView.Get();
        else if(screenFogMissingSnapshots_++<4)std::fprintf(stderr,"[ScreenFogRender] snapshot missing target=%08X\n",draw.targets[4]);
    }
    if(!screenFogConstants_) {
        D3D11_BUFFER_DESC buffer{};buffer.ByteWidth=sizeof(Constants);
        buffer.BindFlags=D3D11_BIND_CONSTANT_BUFFER;buffer.Usage=D3D11_USAGE_DYNAMIC;
        buffer.CPUAccessFlags=D3D11_CPU_ACCESS_WRITE;
        check(device_->CreateBuffer(&buffer,nullptr,&screenFogConstants_),"screen fog constants");
    }
    updateConstants(context_.Get(),screenFogConstants_.Get(),&constants,sizeof(constants));
    auto depthDesc=originalDepth;
    depthDesc.DepthEnable=FALSE;depthDesc.DepthWriteMask=D3D11_DEPTH_WRITE_MASK_ZERO;depthDesc.DepthFunc=D3D11_COMPARISON_ALWAYS;
    if(ignoreStencil)depthDesc.StencilEnable=FALSE;
    auto& depthState=depthStates_.entry(depthDesc);
    if(!depthState)check(device_->CreateDepthStencilState(&depthDesc,&depthState),"fog depth state");
    auto rasterDesc=originalRaster;
    rasterDesc.CullMode=D3D11_CULL_NONE;rasterDesc.DepthBias=0;rasterDesc.SlopeScaledDepthBias=0;
    auto& rasterState=rasterStates_.entry(rasterDesc);
    if(!rasterState)check(device_->CreateRasterizerState(&rasterDesc,&rasterState),"fog raster state");
    // The stored depth is sampled while its stencil is still tested and written.
    context_->OMSetRenderTargets(1,&color,surface.fogReadOnlyDepth.Get());
    context_->OMSetDepthStencilState(depthState.Get(),stencilReference);
    context_->RSSetState(rasterState.Get());
    context_->IASetInputLayout(nullptr);
    context_->VSSetShader(transferVertex_.Get(),nullptr,0);
    context_->PSSetShader(pixel,nullptr,0);
    ID3D11Buffer* buffer=screenFogConstants_.Get();context_->PSSetConstantBuffers(6,1,&buffer);
    ID3D11ShaderResourceView* views[2]{stored,prepass};context_->PSSetShaderResources(14,2,views);
    {GpuPassProfiler::ScopedSpan gpuSpan(gpuPassProfiler_,GpuPassBucket::DepthFog);context_->Draw(3,0);}
    ID3D11ShaderResourceView* none[2]{};context_->PSSetShaderResources(14,2,none);
    if(!screenFogPasses_++)std::fprintf(stderr,"[ScreenFogRender] first pass viewport=%ux%u scale=%u multisample=%u snapshot=%u\n",
        draw.viewport[2],draw.viewport[3],unsigned(scale_),unsigned(multisample),unsigned((draw.screenFog&3)==2));
    return true;
}
// DARK_SCREEN_FOG_VERIFY=1. Engine side, every fog draw of a run stays per
// object and the run's held draw arrives last; the draws the screen-space
// mode would also have left per object are marked (fogVerifyStay). A sampled
// run keeps the color and depth-stencil targets from before its first fog
// draw. After its last one both are put back and the run is drawn again the
// way the screen-space mode queues it: the marked draws, then the pass. The
// two color results are compared in the target's own values, and the
// per-object result is put back afterwards.
void WorldRendererD3D11::beginFogVerify(const Native::WorldDraw& draw) {
    fogVerifySampled_=false;
    const auto found=surfaces_.find(draw.surfaceKey(0));
    if(found==surfaces_.end() || (fogVerifyRuns_++%37)!=5 || fogVerifyReports_>=800)return;
    auto& surface=found->second;
    ID3D11Texture2D* target=surface.multisample?surface.multisample.Get():surface.texture.Get();
    if(!target)return;
    if(fogVerifyFor_!=target) {
        fogVerifyBefore_.Reset();fogVerifyOriginal_.Reset();fogVerifyFor_=nullptr;
        D3D11_TEXTURE2D_DESC desc{};target->GetDesc(&desc);
        check(device_->CreateTexture2D(&desc,nullptr,&fogVerifyBefore_),"fog verify copy");
        check(device_->CreateTexture2D(&desc,nullptr,&fogVerifyOriginal_),"fog verify copy");
        fogVerifyFor_=target;
    }
    const auto depthFound=surfaces_.find(draw.surfaceKey(4));
    if(depthFound==surfaces_.end())return;
    auto& depthSurface=depthFound->second;
    ID3D11Texture2D* stencil=depthSurface.multisample?depthSurface.multisample.Get():depthSurface.texture.Get();
    if(!stencil)return;
    if(fogVerifyStencilFor_!=stencil) {
        fogVerifyStencil_.Reset();fogVerifyStencilFor_=nullptr;
        D3D11_TEXTURE2D_DESC desc{};stencil->GetDesc(&desc);
        check(device_->CreateTexture2D(&desc,nullptr,&fogVerifyStencil_),"fog verify stencil copy");
        fogVerifyStencilFor_=stencil;
    }
    context_->CopyResource(fogVerifyBefore_.Get(),target);
    context_->CopyResource(fogVerifyStencil_.Get(),stencil);
    fogVerifyStay_.clear();
    fogVerifySampled_=true;
}
void WorldRendererD3D11::finishFogVerify(const Native::WorldDraw& draw,unsigned fragmentFlags,const D3D11_DEPTH_STENCIL_DESC& originalDepth,
                                         UINT stencilReference,const D3D11_RASTERIZER_DESC& originalRaster,ID3D11RenderTargetView* color) {
    fogVerifySampled_=false;
    const auto found=surfaces_.find(draw.surfaceKey(0));
    if(found==surfaces_.end())return;
    auto& surface=found->second;
    ID3D11Texture2D* target=surface.multisample?surface.multisample.Get():surface.texture.Get();
    if(!target || fogVerifyFor_!=target || !surface.texture)return;
    D3D11_TEXTURE2D_DESC desc{};surface.texture->GetDesc(&desc);
    if(desc.Format!=DXGI_FORMAT_R16G16B16A16_FLOAT && desc.Format!=DXGI_FORMAT_R16G16B16A16_TYPELESS)return;
    const auto depthFound=surfaces_.find(draw.surfaceKey(4));
    if(depthFound==surfaces_.end())return;
    auto& depthSurface=depthFound->second;
    ID3D11Texture2D* stencil=depthSurface.multisample?depthSurface.multisample.Get():depthSurface.texture.Get();
    if(!stencil || fogVerifyStencilFor_!=stencil)return;
    (void)fragmentFlags;(void)originalDepth;(void)stencilReference;(void)originalRaster;(void)color;
    context_->CopyResource(fogVerifyOriginal_.Get(),target);
    context_->CopyResource(target,fogVerifyBefore_.Get());
    context_->CopyResource(stencil,fogVerifyStencil_.Get());
    surface.resolveDirty=bool(surface.multisample);
    depthSurface.resolveDirty=depthSurface.stencilDirty=bool(depthSurface.multisample);
    const uint64_t passesBefore=screenFogPasses_;
    {
        fogVerifyReplay_=true;bindingsValid_=false;
        const auto stay=std::move(fogVerifyStay_);fogVerifyStay_.clear();
        for(const auto& kept:stay)this->draw(kept);
        Native::WorldDraw pass=draw;pass.screenFog&=3;
        this->draw(pass);
        fogVerifyReplay_=false;bindingsValid_=false;
    }
    const bool drawn=screenFogPasses_!=passesBefore;
    surface.resolveDirty=bool(surface.multisample);
    const auto screen=readSurface(draw,0);
    context_->CopyResource(target,fogVerifyBefore_.Get());surface.resolveDirty=bool(surface.multisample);
    const auto before=readSurface(draw,0);
    context_->CopyResource(target,fogVerifyOriginal_.Get());surface.resolveDirty=bool(surface.multisample);
    const auto original=readSurface(draw,0);
    const size_t row=size_t(desc.Width)*8;
    if(!drawn || screen.size()!=row*desc.Height || before.size()!=screen.size() || original.size()!=screen.size()) {
        std::fprintf(stderr,"[ScreenFogVerify] skipped drawn=%u bytes=%zu,%zu,%zu\n",unsigned(drawn),screen.size(),before.size(),original.size());
        bindingsValid_=false;
        return;
    }
    auto half=[](const uint8_t* p) {
        const uint16_t h=uint16_t(p[0]|p[1]<<8);const int e=(h>>10)&31;const int m=h&1023;
        float v=e==0?std::ldexp(float(m),-24):e==31?(m?0.0f:65504.0f):std::ldexp(float(m|1024),e-25);
        return (h&0x8000)?-v:v;
    };
    const uint32_t x0=(std::min)(draw.viewport[0]*scale_,desc.Width),y0=(std::min)(draw.viewport[1]*scale_,desc.Height);
    const uint32_t x1=(std::min)((draw.viewport[0]+draw.viewport[2])*scale_,desc.Width),y1=(std::min)((draw.viewport[1]+draw.viewport[3])*scale_,desc.Height);
    uint64_t pixels=0,foggedOriginal=0,foggedScreen=0,onlyOriginal=0,onlyScreen=0,over1=0,over4=0,over16=0;
    double sum=0,sumOriginal=0,sumFog=0;float worst=0;uint32_t worstX=0,worstY=0;
    for(uint32_t y=y0;y<y1;++y) for(uint32_t x=x0;x<x1;++x) {
        const size_t at=row*y+size_t(x)*8;
        float difference=0,changedOriginal=0,changedScreen=0,value=0;
        for(unsigned channel=0;channel<3;++channel) {
            const float b=half(before.data()+at+channel*2),o=half(original.data()+at+channel*2),s=half(screen.data()+at+channel*2);
            difference=(std::max)(difference,std::abs(o-s));
            changedOriginal=(std::max)(changedOriginal,std::abs(o-b));changedScreen=(std::max)(changedScreen,std::abs(s-b));
            value+=o;
        }
        ++pixels;sum+=difference;sumOriginal+=value/3;sumFog+=changedOriginal;
        const bool fo=changedOriginal>1e-4f,fs=changedScreen>1e-4f;
        foggedOriginal+=fo;foggedScreen+=fs;onlyOriginal+=fo && !fs;onlyScreen+=fs && !fo;
        over1+=difference>1.0f/255;over4+=difference>4.0f/255;over16+=difference>16.0f/255;
        if(difference>worst) {worst=difference;worstX=x;worstY=y;}
    }
    ++fogVerifyReports_;
    const size_t worstAt=row*worstY+size_t(worstX)*8;
    bindingsValid_=false;
    std::fprintf(stderr,"[ScreenFogVerify] viewport=%ux%u samples=%u snapshot=%u stay=%u pixels=%llu fogged=%llu/%llu onlyOriginal=%llu onlyScreen=%llu "
        "meanValue=%.5f meanFog=%.6f meanDiff=%.7f maxDiff=%.5f over1=%llu over4=%llu over16=%llu worst=%u,%u before=%.4f,%.4f,%.4f original=%.4f,%.4f,%.4f screen=%.4f,%.4f,%.4f\n",
        draw.viewport[2],draw.viewport[3],unsigned(surface.multisample?sampleCount_:1),unsigned((draw.screenFog&3)==2),unsigned(draw.fogVerifyStay),
        static_cast<unsigned long long>(pixels),static_cast<unsigned long long>(foggedOriginal),static_cast<unsigned long long>(foggedScreen),
        static_cast<unsigned long long>(onlyOriginal),static_cast<unsigned long long>(onlyScreen),
        pixels?sumOriginal/double(pixels):0.0,pixels?sumFog/double(pixels):0.0,pixels?sum/double(pixels):0.0,double(worst),
        static_cast<unsigned long long>(over1),static_cast<unsigned long long>(over4),static_cast<unsigned long long>(over16),worstX,worstY,
        double(half(before.data()+worstAt)),double(half(before.data()+worstAt+2)),double(half(before.data()+worstAt+4)),
        double(half(original.data()+worstAt)),double(half(original.data()+worstAt+2)),double(half(original.data()+worstAt+4)),
        double(half(screen.data()+worstAt)),double(half(screen.data()+worstAt+2)),double(half(screen.data()+worstAt+4)));
}
// 2^exponent for a texture's fetch exponent bias (six signed bits), exactly
// the value std::exp2 returns for it.
static const std::array<float,64> exponentScales=[] {
    std::array<float,64> table{};
    for(int exponent=-32;exponent<32;++exponent)table[size_t(exponent+32)]=std::exp2(float(exponent));
    return table;
}();
static inline float exponentScale(int exponent) noexcept {
    return exponent>=-32 && exponent<32?exponentScales[size_t(exponent+32)]:std::exp2(float(exponent));
}
// DARK_DISPLAY_MEMO_CHECK=1: every shortcut of draw() below is compared with
// the lookup it replaces (diagnostic; the lookups then run for every draw).
static const bool displayMemoCheck=[] {
    const char* value=std::getenv("DARK_DISPLAY_MEMO_CHECK");
    return value && *value=='1';
}();
static void displayMemoChecked(const char* shortcut,bool same) noexcept {
    static uint64_t checks=0,mismatches=0;
    ++checks;
    if(!same && mismatches++<32)std::fprintf(stderr,"[DisplayMemoCheck] MISMATCH shortcut=%s\n",shortcut);
    if((checks&0x3FFFFF)==0x100000)
        std::fprintf(stderr,"[DisplayMemoCheck] checks=%llu mismatches=%llu\n",
            static_cast<unsigned long long>(checks),static_cast<unsigned long long>(mismatches));
}
static inline bool equalBytes56(const uint8_t* left,const uint8_t* right) noexcept {
    uint64_t difference=0;
    for(unsigned i=0;i<56;i+=8) {uint64_t l,r;std::memcpy(&l,left+i,8);std::memcpy(&r,right+i,8);difference|=l^r;}
    return difference==0;
}
// Repeats drawn right after their WorldDraw take drawRepeat().
// DARK_REPEAT_SHORT_PATH=0 draws them with the full path; 2 does that and
// requires it to change no binding but the vertex and index buffers and to
// upload no constants ([RepeatShortPath] checks/mismatches).
static const int repeatShortPath=[] {
    const char* value=std::getenv("DARK_REPEAT_SHORT_PATH");
    return value && *value=='0'?0:value && *value=='2'?2:1;
}();
static const bool useStaticArena=[] {
    const char* value=std::getenv("DARK_STATIC_ARENA");
    return !(value && *value=='0');
}();
static const bool repeatBatchDraw=[] {
    const char* value=std::getenv("DARK_REPEAT_BATCH_DRAW");
    return !(value && *value=='0');
}();
static const bool runBatchCacheEnabled=[] {
    const char* value=std::getenv("DARK_RUN_BATCH_CACHE");
    return !(value && *value=='0');
}();
static inline void rebaseIndicesU16ToU32Simd(uint32_t* dst,const uint16_t* src,uint32_t count,uint32_t baseVertex) noexcept {
    const __m128i zero=_mm_setzero_si128();
    const __m128i base=_mm_set1_epi32(static_cast<int>(baseVertex));
    uint32_t i=0;
    for(;i+8u<=count;i+=8u) {
        const __m128i v=_mm_loadu_si128(reinterpret_cast<const __m128i*>(src+i));
        const __m128i lo=_mm_add_epi32(_mm_unpacklo_epi16(v,zero),base);
        const __m128i hi=_mm_add_epi32(_mm_unpackhi_epi16(v,zero),base);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst+i),lo);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst+i+4u),hi);
    }
    for(;i<count;++i)dst[i]=uint32_t(src[i])+baseVertex;
}
struct WorldBindingSnapshot {
    const void* vertex; const void* color; const void* depth; const void* depthState; const void* blend; const void* raster;
    const void* pixel; unsigned stencil; D3D11_RECT scissor; D3D11_VIEWPORT viewport;
    std::array<ID3D11ShaderResourceView*,16> views; std::array<ID3D11SamplerState*,16> samplers;
    bool pixelBuffers,clipBuffer; uint64_t constantUpdates;
};
float WorldRendererD3D11::eyeProjection(const Native::WorldDraw& draw,const Native::WorldGeometry& g) const noexcept {
    if(!g || draw.fragmentFlags!=8 || draw.fragmentName!="XRUtil_RenderSurface" || draw.options.weights!=8)return 0;
    const auto found=indices_.find(g.indices.get());
    if(found!=indices_.end())return WorldEyeGlow::projection(draw,g,found->second.eyeLayers);
    const auto imm=immediateIndicesMap_.find(g.indices.get());
    return imm==immediateIndicesMap_.end()?0:WorldEyeGlow::projection(draw,g,imm->second.eyeLayers);
}
void WorldRendererD3D11::uploadPackedVertices(ID3D11Buffer* original,UINT first,
                                              std::span<const Native::WorldVertex> vertices) {
    static_assert(offsetof(Native::WorldVertex,tex)==2*kPositionStride);
    static_assert(sizeof(Native::WorldVertex::tex)==8*kPositionStride);
    auto [it,inserted]=packedPages_.try_emplace(original);
    auto& page=it->second;
    if (inserted) {
        D3D11_BUFFER_DESC desc{};
        original->GetDesc(&desc);
        const UINT capacity=desc.ByteWidth/sizeof(Native::WorldVertex);
        page.surfaceOffset=capacity*kPositionStride;
        desc.ByteWidth=capacity*(kPositionStride+kSurfaceStride);
        if (packedSkinVerticesEnabled()) {
            page.skinOffset=desc.ByteWidth;
            desc.ByteWidth+=capacity*kSkinStride;
        }
        if (FAILED(device_->CreateBuffer(&desc,nullptr,&page.buffer))) return;
    }
    if (!page.buffer) return;
    packedPositions_.resize(vertices.size());
    packedSurfaceVertices_.resize(vertices.size());
    if (page.skinOffset) packedSkinVertices_.resize(vertices.size());
    for (size_t i=0;i<vertices.size();++i) {
        packedPositions_[i]=vertices[i].position;
        std::memcpy(packedSurfaceVertices_[i].data(),&vertices[i],kSurfaceStride);
        if (page.skinOffset) {
            const auto& v=vertices[i];
            packedSkinVertices_[i]={v.position,v.indices,v.weights,v.indices2,v.weights2};
        }
    }
    const UINT end=first+UINT(vertices.size());
    const D3D11_BOX positions{first*kPositionStride,0,0,end*kPositionStride,1,1};
    const D3D11_BOX surfaces{page.surfaceOffset+first*kSurfaceStride,0,0,page.surfaceOffset+end*kSurfaceStride,1,1};
    context_->UpdateSubresource(page.buffer.Get(),0,&positions,packedPositions_.data(),0,0);
    context_->UpdateSubresource(page.buffer.Get(),0,&surfaces,packedSurfaceVertices_.data(),0,0);
    if (page.skinOffset) {
        const D3D11_BOX skin{page.skinOffset+first*kSkinStride,0,0,page.skinOffset+end*kSkinStride,1,1};
        context_->UpdateSubresource(page.buffer.Get(),0,&skin,packedSkinVertices_.data(),0,0);
    }
}

void WorldRendererD3D11::releaseVertexAllocation(uint32_t pageIndex,uint32_t alignedBytes) noexcept {
    auto retired = vbArena_.release(pageIndex, alignedBytes);
    if (!retired) return;

    auto packed = packedPages_.find(retired.Get());
    if (packed != packedPages_.end()) {
        if (boundVB_ == packed->second.buffer.Get()) {
            boundVB_ = nullptr;
            boundVBOffset_ = 0;
        }
        packedPages_.erase(packed);
    }
}

void WorldRendererD3D11::bindWorldVertices(ID3D11Buffer* buffer,UINT offset) {
    UINT stride=sizeof(Native::WorldVertex);
    const bool hasSkinLayout=boundVertex_ && boundVertex_->skinLayout(true);
    if (!offset && boundVertex_ && (boundVertex_->packedStride() || hasSkinLayout)) {
        const auto page=packedPages_.find(buffer);
        if (page!=packedPages_.end() && page->second.buffer) {
            stride=hasSkinLayout?kSkinStride:boundVertex_->packedStride();
            buffer=page->second.buffer.Get();
            if (stride==kSurfaceStride) offset=page->second.surfaceOffset;
            if (hasSkinLayout) offset=page->second.skinOffset;
            static bool reported[3]{};
            auto& seen=reported[hasSkinLayout?2u:unsigned(stride==kSurfaceStride)];
            if (!seen) {
                seen=true;
                std::fprintf(stderr,"[PackedVertices] binding %u-byte exact static stream (full stride %zu)\n",
                             stride,sizeof(Native::WorldVertex));
            }
        }
    }
    if (hasSkinLayout) context_->IASetInputLayout(boundVertex_->skinLayout(stride==kSkinStride));
    if (!bindingsValid_ || boundVB_!=buffer || boundVBOffset_!=offset) {
        context_->IASetVertexBuffers(0,1,&buffer,&stride,&offset);
        boundVB_=buffer;boundVBOffset_=offset;
    }
}

bool WorldRendererD3D11::drawRepeat(const Native::WorldDraw& draw,const Native::WorldGeometry& g) {
    Native::setRenderSamplePhase(Native::RenderSamplePhase::geometry);
    if(!g || !boundVertex_)return false;
    const auto count=g.indexCount;
    if(!count)return false;
    const auto vbGen=vbRing_.generation(),ibGen=ibRing_.generation();
    // Uploads, budgets and rejections stay with the full path.
    Geometry* geomPtr=nullptr;
    if(g.vertices->gpuGeomLink.owner==instanceId_)geomPtr=static_cast<Geometry*>(g.vertices->gpuGeomLink.entry);
    else if(lastGeomKey_==g.vertices.get())geomPtr=lastGeomVal_;
    else if(const auto& gf=geomFast_[fastPtrHash(g.vertices.get(),kGeomFastShift)];
            gf.key==g.vertices.get() && (!gf.ringGeneration || gf.ringGeneration==vbGen))
        geomPtr=gf.val;
    else {
        if(auto it=geometry_.find(g.vertices.get());it!=geometry_.end())geomPtr=&it->second;
        else if(auto it2=immediateGeometry_.find(g.vertices.get());it2!=immediateGeometry_.end())geomPtr=&it2->second;
        if(geomPtr)geomFast_[fastPtrHash(g.vertices.get(),kGeomFastShift)]={g.vertices.get(),geomPtr,geomPtr->ringGeneration};
    }
    if(!geomPtr || (geomPtr->ringGeneration && geomPtr->ringGeneration!=vbGen) || geomPtr->formats!=shortPathFormats_)return false;
    Indices* idxPtr=nullptr;
    if(g.indices->gpuIdxLink.owner==instanceId_)idxPtr=static_cast<Indices*>(g.indices->gpuIdxLink.entry);
    else if(lastIdxKey_==g.indices.get())idxPtr=lastIdxVal_;
    else if(const auto& ixf=idxFast_[fastPtrHash(g.indices.get(),kIdxFastShift)];
            ixf.key==g.indices.get() && (!ixf.ringGeneration || ixf.ringGeneration==ibGen))
        idxPtr=ixf.val;
    else {
        if(auto it=indices_.find(g.indices.get());it!=indices_.end())idxPtr=&it->second;
        else if(auto it2=immediateIndicesMap_.find(g.indices.get());it2!=immediateIndicesMap_.end())idxPtr=&it2->second;
        if(idxPtr)idxFast_[fastPtrHash(g.indices.get(),kIdxFastShift)]={g.indices.get(),idxPtr,idxPtr->ringGeneration};
    }
    if(!idxPtr || (idxPtr->ringGeneration && idxPtr->ringGeneration!=ibGen))return false;
    if(g.firstIndex>idxPtr->indexSize || count>idxPtr->indexSize-g.firstIndex)return false;
    if(draw.options.weights && !boundVertex_->indexBoundsValid(draw.constants,geomPtr->metadata.indexBounds))return false;
    if(idxPtr->maximum>=geomPtr->metadata.count) {
        bool validSub=false,foundSub=false;
        for(const auto& sr:idxPtr->subrangeMax_) {
            if(sr.valid && sr.first==g.firstIndex && sr.count==count) {
                foundSub=true;validSub=sr.maxIdx<geomPtr->metadata.count;break;
            }
        }
        if(!foundSub) {
            const auto& indices=g.indices->indices;
            const uint16_t subMax=*std::max_element(indices.begin()+g.firstIndex,indices.begin()+g.firstIndex+count);
            idxPtr->subrangeMax_[idxPtr->subrangeNext_++&15u]={g.firstIndex,count,subMax,true};
            validSub=subMax<geomPtr->metadata.count;
        }
        if(!validSub)return false;
    }
    lastGeomKey_=g.vertices.get();lastGeomVal_=geomPtr;
    lastIdxKey_=g.indices.get();lastIdxVal_=idxPtr;
    if(geometryBytes_>192u*1024u*1024u)geomPtr->used=++resourceUse_;
    if(indexBytes_>48u*1024u*1024u)idxPtr->used=++resourceUse_;
    Native::setRenderSamplePhase(Native::RenderSamplePhase::submit);
    bindWorldVertices(geomPtr->rawBuffer,geomPtr->vbOffset);
    auto* ib=idxPtr->rawBuffer;UINT ibOffset=idxPtr->ibOffset;
    if(boundIB_!=ib || boundIBOffset_!=ibOffset || boundIBFormat_!=DXGI_FORMAT_R16_UINT) {
        context_->IASetIndexBuffer(ib,DXGI_FORMAT_R16_UINT,ibOffset);
        boundIB_=ib;boundIBOffset_=ibOffset;boundIBFormat_=DXGI_FORMAT_R16_UINT;
    }
    if(gpuPassProfiler_.sampling()) {
        gpuPassProfiler_.enterBucket(shortPathBucket_,1);
        if(shortPathBucket_==GpuPassBucket::OtherWorld)gpuPassProfiler_.noteOtherWorld(draw.fragmentName,1);
    }
    context_->DrawIndexed(count,idxPtr->baseIndex+g.firstIndex,geomPtr->baseVertex);
    ++drawOrdinals_[unsigned(draw.material)];++profileDraws_;++workTotals_.draws;
    if((++shortPathDraws_&0x3FFFFF)==0x100000)
        std::fprintf(stderr,"[RepeatShortPath] draws=%llu\n",static_cast<unsigned long long>(shortPathDraws_));
    Native::recordWorldSubmission(draw.material);
    return true;
}
bool WorldRendererD3D11::draw(const Native::WorldDraw& draw,const Native::WorldGeometry* repeat,bool continues) {
    return drawImpl(draw,repeat,continues,nullptr);
}
bool WorldRendererD3D11::drawImpl(const Native::WorldDraw& draw,const Native::WorldGeometry* repeat,bool continues,DeferredDraw* deferOut) {
    if(continues && repeat && repeatShortPath && shortPathDraw_==&draw && bindingsValid_ && !inspectFrame_ &&
       !captureFrame_ && !diagnostics_ && (!shortPathEyeGlow_ || eyeProjection(draw,*repeat)==boundEyeProjection_)) {
        if(repeatShortPath==1) {
            if(drawRepeat(draw,*repeat))return true;
        } else {
            auto snapshot=[&] {
                return WorldBindingSnapshot{boundVertex_,boundColor_,boundDepth_,boundDepthState_,boundBlend_,boundRaster_,boundPixel_,
                    boundStencil_,boundScissor_,boundViewport_,boundViews_,boundSamplers_,pixelBuffersBound_,clipBufferBound_,
                    worldConstantUpdates};
            };
            const auto before=snapshot();
            const bool drawn=this->drawImpl(draw,repeat,false,nullptr);
            const auto after=snapshot();
            // A repeat the full path rejects (a geometry upload over the
            // frame's budget) would have left drawRepeat() at its cache miss.
            if(!drawn) {++shortPathRejected_;return false;}
            const bool same=before.vertex==after.vertex && before.color==after.color && before.depth==after.depth &&
                before.depthState==after.depthState && before.blend==after.blend && before.raster==after.raster &&
                before.pixel==after.pixel && before.stencil==after.stencil &&
                !std::memcmp(&before.scissor,&after.scissor,sizeof(before.scissor)) &&
                !std::memcmp(&before.viewport,&after.viewport,sizeof(before.viewport)) && before.views==after.views &&
                before.samplers==after.samplers && before.pixelBuffers==after.pixelBuffers && before.clipBuffer==after.clipBuffer &&
                before.constantUpdates==after.constantUpdates && bindingsValid_ && shortPathDraw_==&draw;
            ++shortPathChecks_;
            if(!same && shortPathMismatches_++<16)
                std::fprintf(stderr,"[RepeatShortPath] MISMATCH program=%s material=%u constants=%llu\n",draw.fragmentName.c_str(),
                    unsigned(draw.material),static_cast<unsigned long long>(after.constantUpdates-before.constantUpdates));
            if((shortPathChecks_&0x3FFFFF)==0x100000)
                std::fprintf(stderr,"[RepeatShortPath] checks=%llu mismatches=%llu rejected=%llu\n",static_cast<unsigned long long>(shortPathChecks_),
                    static_cast<unsigned long long>(shortPathMismatches_),static_cast<unsigned long long>(shortPathRejected_));
            return drawn;
        }
    }
    shortPathDraw_=nullptr;
    Native::StallProfiler::Scope stallRender(Native::StallProfiler::hot, Native::StallProfiler::Section::Rendering, "WorldRendererD3D11::draw");
    // Inspection, capture and fog paths read a draw's own geometry in
    // several helpers. The engine does not queue repeats of fog draws; for
    // the rest, draw an equivalent complete draw.
    if(repeat && (inspectFrame_ || captureFrame_ || draw.screenFog || draw.fogDepthSnapshot || draw.fogVerifyStay)) {
        Native::WorldDraw complete=draw;complete.geometry=*repeat;
        const bool drawn=this->drawImpl(complete,nullptr,false,deferOut);
        shortPathDraw_=nullptr;
        return drawn;
    }
    Native::setRenderSamplePhase(Native::RenderSamplePhase::textures);
    struct DrawScope {
        WorldRendererD3D11& self;
        explicit DrawScope(WorldRendererD3D11& renderer):self(renderer) {++self.drawDepth_;}
        ~DrawScope() {
            if(--self.drawDepth_)return;
            if(!self.retiredViews_.empty())self.retiredViews_.clear();
            if(!self.retiredSamplers_.empty())self.retiredSamplers_.clear();
        }
    } drawScope(*this);
    if(draw.fogDepthSnapshot)snapshotFogDepth(draw);
    const unsigned command=captureFrame_?captureCommand_++:0;
    unsigned captureFlags=draw.fragmentFlags,captureTextureMask=0,captureResolvedMask=0;
    static const bool probe=std::getenv("DARK_EFFECT_PROBE")!=nullptr;
    if(probe && draw.fragmentName=="XREngine_RadialBlurInvert") {
        static unsigned reports=0;
        if(reports<4) {
            Native::traceOwnedWorldDraw(draw,1,reports++,true);
            std::fprintf(stderr,"[DarknessEffect] viewport=%u,%u,%u,%u target=%08X textures=%u,%u,%u,%u\n",
                draw.viewport[0],draw.viewport[1],draw.viewport[2],draw.viewport[3],draw.targets[0],
                draw.textureIds[0],draw.textureIds[1],draw.textureIds[2],draw.textureIds[3]);
        }
    }
    using Clock=std::chrono::steady_clock;
    const bool profile=Native::profileEngineCpu;
    Clock::time_point phase{};
    if(profile)phase=Clock::now();
    // Task-54 smoke-evidence ordinal: deterministic per draw() call while an
    // explicit inspection is active; stays zero on normal runs.
    unsigned smokeOrdinal=0;
    if(inspectFrame_) {
        smokeOrdinal=smokeDrawOrdinal_++;
        if(inspection_<=2)
            Native::traceOwnedWorldDraw(draw,inspection_,smokeOrdinal);
    }
    unsigned otherWorldPass=0;
    if(captureFrame_ && otherWorldProbe_) {
        if(draw.fragmentName=="WClientMod_OW1_1" && !otherWorldPhase_) {
            otherWorldPass=1;otherWorldPhase_=1;
            otherWorldSurface_=draw.surfaceKey(0);otherWorldGrainDraw_=smokeOrdinal;
        } else if(otherWorldPhase_==2 && draw.material==Native::WorldMaterial::fixed &&
                  draw.fragmentName=="MRenderXenon_Attrib_TexEnvMode01" &&
                  draw.textureObjects[0].key()==otherWorldMask_) {
            // Track only the copy consuming this inspection's grain resolve,
            // not every fixed-function textured draw in the game.
            otherWorldPass=2;otherWorldPhase_=3;otherWorldCopyDraw_=smokeOrdinal;
        } else if(draw.fragmentName=="WClientMod_OW1_2" && otherWorldPhase_ && otherWorldPhase_<5) {
            otherWorldPass=3;otherWorldPhase_=5;
        } else if(draw.fragmentName=="XREngine_Final5" && otherWorldPhase_ && otherWorldPhase_<6) {
            otherWorldPass=4;otherWorldPhase_=6;
        }
    }
    if(otherWorldBypass_ && (draw.fragmentName=="WClientMod_OW1_1" || draw.fragmentName=="WClientMod_OW1_2")) {
        // Diagnostic reproduction of the previous release's missing two passes.
        // Leave the original resolves and half-size fixed copy in place. That
        // copy can still alter the upper-left quarter; this is not a clean
        // pass-through or a proposed brightness correction. No retained resource,
        // render binding, shader, constant, draw, or guest exposure value changes.
        if(otherWorldPass)captureOtherWorldDraw(draw,command,smokeOrdinal,otherWorldPass,false,true);
        if(captureFrame_) {
            // Reason13 is an intentional diagnostic skip, distinct from a
            // rendered success (0) and ordinary rejected draws (1..12).
            Native::traceWorldDrawResult(inspection_,command,smokeOrdinal,13,draw.fragmentFlags,draw.textureMask,0);
            Native::traceWorldGpu(inspection_,command,smokeOrdinal,otherWorldPass,"bypass","ow-bypass",
                draw.surfaceKey(0),0,0,0,0,0,0,"",nullptr,0,"diagnostic-bypass");
        }
        if(otherWorldBypassLogs_<8) {
            ++otherWorldBypassLogs_;
            std::fprintf(stderr,"[OtherWorldProbeBypass] present=%llu command=%u draw=%u program=%s reason=13\n",
                static_cast<unsigned long long>(presentCount_),command,smokeOrdinal,draw.fragmentName.c_str());
        }
        return true;
    }
    auto timing=[&](double& sum){
        if(!profile)return;
        const auto now=Clock::now();sum+=std::chrono::duration<double,std::milli>(now-phase).count();phase=now;
    };
    // Page-in pacing: defer fresh decode/upload past the per-frame budget.
    // Callers return rejected(12); the draw reappears via later snapshots.
    auto budgetFor=[&](size_t estimate) {
        if (frameUploadBytes_ > 0 && frameUploadBytes_ + estimate > kFrameUploadBudgetBytes) {
            ++budgetDeferred_;
            return false;
        }
        return true;
    };
    auto rejected=[&](unsigned step) {
        const auto& geometry=repeat?*repeat:draw.geometry;
        if(captureFrame_)Native::traceWorldDrawResult(inspection_,command,smokeOrdinal,step,captureFlags,captureTextureMask,captureResolvedMask);
        static std::set<std::string> reports;
        const auto key=draw.fragmentName+":"+std::to_string(draw.fragmentFlags)+":"+std::to_string(step);
        if(reports.size()<64 && reports.insert(key).second) {
            std::fprintf(stderr,"[EngineWorldRejectReason] step=%u program=%s flags=%u material=%u vptr=%p formats=%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u modes=%u,%u,%u,%u,%u,%u,%u,%u coords=%u,%u,%u,%u,%u,%u,%u,%u weights=%u normal=%u tangents=%u normalize=%u color=%u\n",step,
            draw.fragmentName.c_str(),draw.fragmentFlags,unsigned(draw.material),static_cast<const void*>(geometry.vertices.get()),
            geometry.vertices?geometry.vertices->formats[0]:0,geometry.vertices?geometry.vertices->formats[1]:0,
            geometry.vertices?geometry.vertices->formats[2]:0,geometry.vertices?geometry.vertices->formats[3]:0,
            geometry.vertices?geometry.vertices->formats[4]:0,geometry.vertices?geometry.vertices->formats[5]:0,
            geometry.vertices?geometry.vertices->formats[6]:0,geometry.vertices?geometry.vertices->formats[7]:0,
            geometry.vertices?geometry.vertices->formats[8]:0,geometry.vertices?geometry.vertices->formats[9]:0,
            geometry.vertices?geometry.vertices->formats[10]:0,geometry.vertices?geometry.vertices->formats[11]:0,
            geometry.vertices?geometry.vertices->formats[12]:0,geometry.vertices?geometry.vertices->formats[13]:0,
            geometry.vertices?geometry.vertices->formats[14]:0,geometry.vertices?geometry.vertices->formats[15]:0,
            draw.options.modes[0],draw.options.modes[1],draw.options.modes[2],draw.options.modes[3],
            draw.options.modes[4],draw.options.modes[5],draw.options.modes[6],draw.options.modes[7],
            draw.options.coordinates[0],draw.options.coordinates[1],draw.options.coordinates[2],draw.options.coordinates[3],
            draw.options.coordinates[4],draw.options.coordinates[5],draw.options.coordinates[6],draw.options.coordinates[7],
            draw.options.weights,unsigned(draw.options.normal),unsigned(draw.options.tangents),unsigned(draw.options.normalizeNormal),unsigned(draw.options.vertexColor));
            if(step==4) {
                std::fprintf(stderr,"[EngineWorldTargetEvidence] attributes=%08X geometry=%u color=%08X depth=%08X colorKey=%016llX depthKey=%016llX viewport=%u,%u,%u,%u\n",
                    word(draw.attributes.data()+92),unsigned(bool(geometry)),draw.targets[0],draw.targets[4],
                    static_cast<unsigned long long>(draw.surfaceKey(0)),static_cast<unsigned long long>(draw.surfaceKey(4)),
                    draw.viewport[0],draw.viewport[1],draw.viewport[2],draw.viewport[3]);
            }
            if(step==1 && draw.fragmentName=="XREngine_ShadowProj" && draw.fragmentFlags==8) {
                std::fprintf(stderr,"[EngineShadowEvidence] viewport=%u,%u,%u,%u targets=%08X,%08X,%08X,%08X,%08X textureMask=%04X depthRange=%g,%g,%g,%g program=%s flags=%u\n",
                    unsigned(draw.viewport[0]),unsigned(draw.viewport[1]),unsigned(draw.viewport[2]),unsigned(draw.viewport[3]),
                    unsigned(draw.targets[0]),unsigned(draw.targets[1]),unsigned(draw.targets[2]),unsigned(draw.targets[3]),unsigned(draw.targets[4]),
                    unsigned(draw.textureMask),
                    double(draw.depthRange[0]),double(draw.depthRange[1]),double(draw.depthRange[2]),double(draw.depthRange[3]),
                    draw.fragmentName.c_str(),unsigned(draw.fragmentFlags));
                for(unsigned slot=0;slot<2;++slot) {
                    const auto& texture=draw.textureObjects[slot];
                    const auto& sampled=draw.samplers[slot];
                    const auto& cpu=draw.textures[slot];
                    const bool hasCpu=cpu!=nullptr;
                    const auto found=resolved_.find(texture.key());
                    const bool hasResolved=found!=resolved_.end();
                    unsigned resolvedWidth=0,resolvedHeight=0,srvFormat=0,srvDim=0;
                    if(hasResolved) {
                        resolvedWidth=unsigned(found->second.width);resolvedHeight=unsigned(found->second.height);
                        if(found->second.view) {
                            D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
                            found->second.view->GetDesc(&desc);
                            srvFormat=unsigned(desc.Format);srvDim=unsigned(desc.ViewDimension);
                        }
                    }
                    std::fprintf(stderr,"[EngineShadowEvidence] slot=%u texId=%u object=%08X storage=%08X key=%016llX size=%ux%u format=%u exponent=%d faces=%u mipLevels=%u firstMip=%u sampler=%u,%u,%u,%u,%u,%u addr=%u,%u,%u anisotropy=%u minLevel=%u maxLevel=%u border=%u bias=%g cpu=%u cpuSize=%ux%u cpuFaces=%u cpuFirstMip=%u cpuMips=%u resolved=%u resolvedSize=%ux%u srvFormat=%u srvDim=%u\n",
                        slot,unsigned(draw.textureIds[slot]),
                        unsigned(texture.object),unsigned(texture.storage),static_cast<unsigned long long>(texture.key()),
                        unsigned(texture.width),unsigned(texture.height),unsigned(texture.format),texture.exponent,
                        unsigned(texture.faces),unsigned(texture.mipLevels),unsigned(texture.firstMip),
                        unsigned(sampled.valid),unsigned(sampled.minLinear),unsigned(sampled.magLinear),unsigned(sampled.mipLinear),
                        unsigned(sampled.baseOnly),unsigned(sampled.lodValid),
                        unsigned(sampled.address[0]),unsigned(sampled.address[1]),unsigned(sampled.address[2]),
                        unsigned(sampled.anisotropy),unsigned(sampled.minLevel),unsigned(sampled.maxLevel),
                        unsigned(sampled.border),double(sampled.bias),
                        unsigned(hasCpu),hasCpu?unsigned(cpu->width):0u,hasCpu?unsigned(cpu->height):0u,
                        hasCpu?unsigned(cpu->faces):0u,hasCpu?unsigned(cpu->firstMip):0u,hasCpu?unsigned(cpu->mips.size()):0u,
                        unsigned(hasResolved),resolvedWidth,resolvedHeight,srvFormat,srvDim);
                }
                for(unsigned env=0;env<10;++env)
                    std::fprintf(stderr,"[EngineShadowEvidence] env%u=%g,%g,%g,%g\n",env,
                        double(draw.fragmentConstants[env][0]),double(draw.fragmentConstants[env][1]),
                        double(draw.fragmentConstants[env][2]),double(draw.fragmentConstants[env][3]));
            }
        }
        return false;
    };
    for (unsigned m=0;m<5;++m) if (queryPending_[m]) {
        D3D11_QUERY_DATA_PIPELINE_STATISTICS stats{};
        if (context_->GetData(queries_[m].Get(),&stats,sizeof(stats),D3D11_ASYNC_GETDATA_DONOTFLUSH)==S_OK) {
            std::fprintf(stderr,"[EngineWorldGPU] material=%u draw=%llu IAvertices=%llu IAtriangles=%llu VS=%llu clipperIn=%llu clipperOut=%llu PS=%llu\n",
                m,queryOrdinals_[m],stats.IAVertices,stats.IAPrimitives,stats.VSInvocations,stats.CInvocations,stats.CPrimitives,stats.PSInvocations);
            queryPending_[m]=false;
        }
    }
    const char* fallback=draw.material==Native::WorldMaterial::motion?"XRShader_MotionMap":
        draw.material==Native::WorldMaterial::ndsp?"XRShader_FP20_NDSP":"";
    // Avoid a per-draw heap allocation: build the permutation key on the stack
    // and use the transparent fragment cache for lookup. Fragment names are
    // bounded (original 96-byte names) so a fixed buffer cannot overflow.
    // Consecutive draws usually repeat the previous material: then reuse the
    // cached key/program instead of reformatting and rehashing the key.
    const char* effectiveName=draw.fragmentName.empty()?fallback:draw.fragmentName.c_str();
    const std::string_view effectiveView=draw.fragmentName.empty()?std::string_view(fallback):std::string_view(draw.fragmentName);
    if(!motionBlur_ && !inspectFrame_ && !captureFrame_ && !diagnostics_ &&
       !activeHistogram_.source && !draw.screenFog && draw.targets[0] &&
       draw.surfaceBindings[0].completed && draw.fragmentName=="XRShader_MotionMap") {
        const uint32_t earlyFlags=word(draw.attributes.data()+92);
        if(!(earlyFlags&4u) && !(earlyFlags&0x4000u)) {
            motionMapSkipped_=true;
            motionMapColorKey_=draw.surfaceKey(0);
            shortPathDraw_=nullptr;
            return true;
        }
    }
    const unsigned fragmentFlags=Native::graphicsFragmentFlags(effectiveView,draw.fragmentFlags,bloom_,motionBlur_);
    captureFlags=fragmentFlags;
    const FragmentProgram* frag = nullptr;
    bool fragFound = false;
    uint64_t fragHash=uint64_t(fragmentFlags)*0x9E3779B97F4A7C15ull^uint64_t(effectiveView.size());
    if(!effectiveView.empty()) {
        uint64_t head=0,tail=0;
        const size_t n=effectiveView.size();
        std::memcpy(&head,effectiveView.data(),(std::min)(n,size_t(8)));
        if(n>8)std::memcpy(&tail,effectiveView.data()+n-8,8);
        fragHash^=head*0xBF58476D1CE4E5B9ull+tail*0x94D049BB133111EBull;
    }
    fragHash^=fragHash>>30;
    fragHash*=0xBF58476D1CE4E5B9ull;
    auto& fm=fragmentMemo_[size_t(fragHash^(fragHash>>27))&255u];
    if(fm.valid && fm.flags==fragmentFlags && fm.name.size()==effectiveView.size() &&
       (effectiveView.empty() || std::memcmp(fm.name.data(),effectiveView.data(),effectiveView.size())==0)) {
        frag=fm.program;fragFound=fm.found;
    } else {
        char fragmentKey[128]{};
        const int fragmentKeyLength=std::snprintf(fragmentKey,sizeof(fragmentKey),"%s:%u",
            effectiveName,fragmentFlags);
        if(fragmentKeyLength<=0 || size_t(fragmentKeyLength)>=sizeof(fragmentKey)) return rejected(1);
        lastFragmentKey_.assign(fragmentKey,size_t(fragmentKeyLength));
        const auto found=fragments_.find(std::string_view(lastFragmentKey_));
        fragFound = found != fragments_.end();
        frag = fragFound ? &found->second : nullptr;
        fm.name.assign(effectiveView);fm.flags=fragmentFlags;
        fm.program=frag;fm.found=fragFound;fm.valid=true;
    }
    if(draw.material!=Native::WorldMaterial::depth && !fragFound) return rejected(1);
    const uint16_t fragFeatures=fragFound?frag->features:0u;
    const bool shadowProjector=(fragFeatures&kFeatShadowProj8)!=0;
    if(shadowProjector) {
        // Fractional PCF coordinates require a valid logical texel pitch.
        for(unsigned axis=0;axis<2;++axis)
            if(!std::isfinite(draw.fragmentConstants[9][axis]) || draw.fragmentConstants[9][axis]<=0)
                return rejected(11);
    }
    if(fragFound)captureTextureMask=frag->textures;
    std::array<ID3D11ShaderResourceView*,16> views{};std::array<ID3D11SamplerState*,16> samplers{};
    uint16_t promptSlots = 0;
    // Selecting a later slot can evict an earlier slot from either cache.
    // The caches then park what they give up in retiredViews_/retiredSamplers_
    // (drawScope), so each selection lives until the context has acquired its
    // own reference.
    bool anyNonZeroExponent=false;
    std::array<Native::EngineVector,16> scales;
    auto setSlotScale=[&](unsigned s,int exp) {
        if(exp==0) {
            if(displayMemoCheck)displayMemoChecked("exponent",1.0f==std::exp2(0.0f));
            return;
        }
        if(!anyNonZeroExponent) {
            for(auto& sc:scales)sc.fill(1);
            anyNonZeroExponent=true;
        }
        scales[s].fill(exponentScale(exp));
        if(displayMemoCheck)displayMemoChecked("exponent",scales[s][0]==std::exp2(float(exp)));
    };
    struct ColorLookup {float inverseLookupScale;uint32_t logicalLookupMask;uint32_t padding[2];};
    ColorLookup colorLookup{1.0f/float(scale_),0,{0,0}};
    static_assert(sizeof(colorLookup)==sizeof(uploadedColorLookup_));
    const bool bloomFilter=(fragFeatures&kFeatBloomFilter)!=0;
    std::optional<FlatPostQuad> postQuad;bool postQuadChecked=false;
    const auto checkedPostQuad=[&]() -> const FlatPostQuad* {
        if(!postQuadChecked) {postQuad=flatPostQuad(draw,scale_,repeat);postQuadChecked=true;}
        return postQuad?&*postQuad:nullptr;
    };
    struct BloomControl {float renderScale;uint32_t snap;uint32_t clamp;uint32_t preciseShrink;};
    BloomControl bloomControl{float(scale_),0,0,0};
    bool hasAtlasMax=false;
    Native::EngineVector atlasMax{};
    static_assert(sizeof(bloomControl)==sizeof(uploadedBloom_));
    struct ShadowControl {uint32_t scale;uint32_t padding[3];};
    ShadowControl shadowControl{1,{0,0,0}};
    static_assert(sizeof(shadowControl)==sizeof(uploadedShadow_));
    // Some geometric programs share the engine's "post" submission bucket.
    // Restrict enhanced filtering to known surface programs, not that bucket:
    // final composition, color LUTs, video, GUI and blur keep their own filters.
    const bool surfaceFiltering=(fragFeatures&kFeatSurfaceFiltering)!=0;
    const unsigned anisotropy=Native::graphicsSettings().anisotropyLevels;
    const bool spatialColorCubeCopy=(fragFeatures&kFeatCCFuserSpatial)!=0;
    const unsigned colorLookupSlots=(scale_==1 || !fragFound)?0u:unsigned(frag->colorLookupSlotMask);
    const auto unboundTexture=[&](unsigned slot) {
        const auto& texture=draw.textureObjects[slot];
        return !draw.textureIds[slot] && !texture.object && !texture.storage && !draw.textures[slot];
    };
    const bool radialBlur=(fragFeatures&kFeatRadialBlur)!=0;
    const bool unmaskedRadialBlur=radialBlur && unboundTexture(1) && unboundTexture(2) && unboundTexture(3);
    if(fragFound) for(unsigned texMask=frag->textures;texMask;texMask&=texMask-1) {
        const unsigned slot=unsigned(std::countr_zero(texMask));
        const auto& texture=draw.textureObjects[slot];
        // Every use below requires texture.object; most textures are not resolve destinations.
        Surface* resolvedSurface=nullptr;
        if(texture.object && (resolvedFilter_&resolvedBit(texture.key()))) {
            if(auto it=resolved_.find(texture.key());it!=resolved_.end())resolvedSurface=&it->second;
        }
        if(displayMemoCheck && texture.object) {
            const auto found=resolved_.find(texture.key());
            displayMemoChecked("resolved",resolvedSurface==(found!=resolved_.end()?&found->second:nullptr));
        }
        // Retail RenderDeathScene0 (8235F390 -> 822968A8) explicitly binds
        // texture zero in the three RadialBlurInvert mask slots. Keep those
        // SRVs null: their zero samples select the shader's unmasked result.
        // A named/resource-backed texture without pixels is still a failure.
        if(radialBlur && slot>=1 && slot<=3 && unboundTexture(slot))
            continue;
        const bool cube=(frag->cubes&(1u<<slot))!=0;
        unsigned firstMip=0;
        unsigned textureModMips=0;
        bool usedImageFast=false;
        if(resolvedSurface) {
            if(cube!=(texture.faces==6) || texture.width!=resolvedSurface->width || texture.height!=resolvedSurface->height) return rejected(2);
            views[slot]=resolvedSurface->view.Get();
            captureResolvedMask|=1u<<slot;
        } else {
            const ColorImage* rawImg=draw.textures[slot].get();
            if(rawImg && !draw.subtitle && !textureMods_) {
                if(rawImg->gpuImgLink.owner==instanceId_) {
                    if(rawImg->promptOrigin==0 || promptSource_==Native::PromptRenderSource::Controller) {
                        auto* const entry=static_cast<Image*>(rawImg->gpuImgLink.entry);
                        if(displayMemoCheck) {
                            const auto found=images_.find(rawImg);
                            displayMemoChecked("imageFast",found!=images_.end() && &found->second==entry &&
                                entry->view.Get() && entry->source.get()==rawImg);
                        }
                        if(rawImg->faces!=(cube?6u:1u))return rejected(3);
                        views[slot]=entry->view.Get();
                        firstMip=rawImg->firstMip;
                        recordFastImageHit(*entry);
                        usedImageFast=true;
                    }
                } else {
                    const auto& fast=imageFast_[fastPtrHash(rawImg,kImageFastShift)];
                    if(fast.key==rawImg && fast.view &&
                       (fast.promptOrigin==0 || promptSource_==Native::PromptRenderSource::Controller)) {
                        if(displayMemoCheck) {
                            const auto found=images_.find(rawImg);
                            displayMemoChecked("imageFast",found!=images_.end() && found->second.view.Get()==fast.view &&
                                fast.faces==rawImg->faces && fast.firstMip==rawImg->firstMip &&
                                fast.promptOrigin==rawImg->promptOrigin);
                        }
                        if(fast.faces!=(cube?6u:1u))return rejected(3);
                        views[slot]=fast.view;
                        firstMip=fast.firstMip;
                        recordFastImageHit(*fast.entry);
                        usedImageFast=true;
                    }
                }
            }
            if(!usedImageFast) {
                // Owned prompt origin selects a cached icon without mutating the
                // draw snapshot. Controller source, unknown origins, cubemaps and
                // resolved render-targets keep the original image. Replacement
                // icons have their own complete mip chain, so the sampler uses
                // that chain rather than the original texture's resident LODs.
                // Refer to the draw's image; copy only a substitute. Copying the
                // shared pointer would touch its reference count on every draw.
                std::shared_ptr<const ColorImage> substitute;
                const std::shared_ptr<const ColorImage>* effectiveImage = &draw.textures[slot];
                bool promptSubstituted = false;
                bool subtitleSubstituted = false;
                ID3D11SamplerState* subtitleSampler = nullptr;
                if(draw.subtitle && slot==0 && (*effectiveImage) && !cube &&
                   draw.material==Native::WorldMaterial::fixed && (fragFeatures&kFeatTexEnv01Any)) {
                    const auto height=subtitleRenderHeight_?subtitleRenderHeight_:draw.viewport[3]*scale_;
                    const auto factor=Native::subtitleFontRasterScale(height,Native::graphicsSettings().subtitleScalePercent);
                    const bool failed=std::any_of(failedSubtitles_.begin(),failedSubtitles_.end(),
                        [&](const auto& entry){return entry.factor==factor && entry.source.lock()==(*effectiveImage);});
                    if(!failed)if(auto replacement=Native::subtitleFontReplacementFor(draw.textureIds[slot],(*effectiveImage),factor)) {
                        try {
                            Native::WorldSampler fontSampler;
                            fontSampler.valid=true;fontSampler.minLinear=fontSampler.magLinear=true;
                            fontSampler.address.fill(2);fontSampler.anisotropy=1;
                            fontSampler.minLevel=fontSampler.maxLevel=0;fontSampler.baseOnly=true;
                            subtitleSampler=sampler(fontSampler);
                            if(auto* view=image(replacement)) {
                                views[slot]=view;substitute=std::move(replacement);effectiveImage=&substitute;subtitleSubstituted=true;
                            }
                        } catch(const std::exception&) {} // Optional font resources may retain the original bitmap.
                        if(!subtitleSubstituted) {
                            failedSubtitles_[failedSubtitleNext_++%failedSubtitles_.size()]={ownerOf(*effectiveImage),factor};
                            std::fprintf(stderr,"[SubtitleFont] GPU atlas unavailable id=%u factor=%u; retaining original\n",
                                draw.textureIds[slot],factor);
                        }
                    }
                }
                if (!subtitleSubstituted && promptSource_!=Native::PromptRenderSource::Controller && (*effectiveImage) && (*effectiveImage)->faces == 1 && !cube && (*effectiveImage)->promptOrigin) {
                    if (auto icon = Prompts::replacementFor(draw.textureIds[slot], (*effectiveImage),
                            promptSource_==Native::PromptRenderSource::PlayStation?Prompts::Source::PlayStation:Prompts::Source::KeyboardMouse, draw.promptContext == Native::PromptRenderContext::Gameplay ?
                                Prompts::Context::Gameplay : Prompts::Context::Menu)) {
                        substitute = std::move(icon);
                        effectiveImage = &substitute;
                        promptSubstituted = true;
                        promptSlots |= uint16_t(1u << slot);
                        static std::atomic<unsigned> promptLogs{0};
                        if (promptLogs++ < 8)
                            std::fprintf(stderr, "[PromptSubstitute] program=%s slot=%u id=%u origin=%u\n",
                                lastFragmentKey_.c_str(), slot, draw.textureIds[slot],
                                unsigned(draw.textures[slot]->promptOrigin));
                    }
                }
                // Optional packs bind only owned ordinary surface images. Logical
                // resources, shader constants, render targets, UI/video, prompts,
                // subtitles, cubes and explicit partial-residency samplers retain
                // their original interpretation. File/hash/GPU creation is owned
                // by the worker; this lookup returns an original-path miss until ready.
                const auto& authoredSampler=draw.samplers[slot];
                if(textureMods_ && surfaceFiltering && draw.material!=Native::WorldMaterial::post &&
                   draw.material!=Native::WorldMaterial::fixed && !draw.subtitle && !cube && (*effectiveImage) &&
                   !promptSubstituted && !subtitleSubstituted && authoredSampler.valid && authoredSampler.minLevel==0 &&
                   (authoredSampler.baseOnly || authoredSampler.maxLevel==0 || authoredSampler.maxLevel>=(*effectiveImage)->mips.size())) {
                    if(auto replacement=textureMods_->request((*effectiveImage));replacement.view) {
                        views[slot]=replacement.view.Get(); retiredViews_.push_back(replacement.view);
                        textureModMips=replacement.mipLevels;
                        static std::atomic<unsigned> modLogs{0};
                        if(modLogs++<64)std::fprintf(stderr,"[TextureMods] bound slot=%u id=%u logical=%ux%u physical=%ux%u mips=%u\n",
                            slot,draw.textureIds[slot],(*effectiveImage)->width,(*effectiveImage)->height,replacement.width,replacement.height,replacement.mipLevels);
                    }
                }
                if(!(*effectiveImage) || (*effectiveImage)->faces!=(cube?6u:1u) ||
                   (!views[slot] && !(views[slot]=(!promptSubstituted && !subtitleSubstituted && !textureModMips?slotImage(slot,*effectiveImage):image(*effectiveImage))))) {
                    static std::set<uint32_t> missing;
                    if(missing.size()<64 && missing.insert(draw.textureIds[slot]).second) std::fprintf(stderr,"[EngineWorldMissingTexture] program=%s slot=%u id=%u object=%08X storage=%08X format=%u size=%ux%u faces=%u\n",
                        lastFragmentKey_.c_str(),slot,draw.textureIds[slot],texture.object,texture.storage,texture.format,texture.width,texture.height,texture.faces);
                    return rejected(3);
                }
                if (promptSubstituted || subtitleSubstituted) {
                    firstMip = 0;
                    if(subtitleSubstituted) {
                        samplers[slot]=subtitleSampler;
                    } else samplers[slot]=(cube || draw.material==Native::WorldMaterial::post ||
                        draw.material==Native::WorldMaterial::fixed)?cubeSampler_.Get():wrapSampler_.Get();
                    setSlotScale(slot,texture.exponent);
                    continue;
                }
            }
        }
        if(!usedImageFast && !resolvedSurface)firstMip=draw.textures[slot]->firstMip;
        auto captured=draw.samplers[slot];
        if(textureModMips && !captured.baseOnly && captured.maxLevel>0)
            captured.maxLevel=uint8_t(textureModMips-1);
        // These original filters cover logical texels, whereas a physical
        // bilinear fetch covers just two high-resolution pixels. In particular
        // ShrinkTexture8 otherwise leaves gaps between its sixteen taps.
        // Only recognized bloom consumers of linear-clamped resolved color
        // data use this view. Scene, LUT, CPU, point and damage paths retain
        // their captured sampling and high-resolution detail.
        const bool bloomInput=(bloomFilter && slot==0) ||
            ((fragFeatures&kFeatFinal5) && (fragmentFlags&8) && slot==1);
        if(slot==0 && (fragFeatures&kFeatGaussClamped) && resolvedSurface &&
           !cube && texture.mipLevels==1 && texture.firstMip==0 &&
           captured.valid && captured.minLinear && captured.magLinear && captured.anisotropy==1 &&
           captured.address[0]==2 && captured.address[1]==2 && captured.bias==0 &&
           captured.minLevel==0 && (captured.maxLevel==0 || captured.baseOnly)) {
            std::optional<FlatPostQuad> boundaryQuad;
            const auto* quad=checkedPostQuad();
            if(!quad) {
                boundaryQuad=flatPostQuad(draw,scale_,repeat,true);
                if(boundaryQuad)quad=&*boundaryQuad;
            }
            if(quad)if(const auto maximum=bloomAtlasMaximum(draw,*quad)) {
                hasAtlasMax=true;
                atlasMax=*maximum;
                bloomControl.clamp=1;
                if(captureFrame_)std::fprintf(stderr,
                    "[BloomAtlasClamp] inspection=%u draw=%u source=%ux%u active=%ux%u originalMax=%g,%g nativeMax=%g,%g centerClamped=1 uniformDepthBoundary=%u\n",
                    inspection_,smokeOrdinal,texture.width,texture.height,quad->rectangle[2],quad->rectangle[3],
                    double(draw.fragmentConstants[4][0]),double(draw.fragmentConstants[4][1]),
                    double((*maximum)[0]),double((*maximum)[1]),unsigned(bool(boundaryQuad)));
            }
        }
        const bool preciseShrink=scale_==1 && bloomFilter && !(fragFeatures&kFeatGaussClamped) &&
            texture.format==6 && resolvedSurface && resolvedSurface->format==DXGI_FORMAT_R8G8B8A8_UNORM;
        if((scale_>1 || preciseShrink) && bloomInput && resolvedSurface &&
           !cube && texture.faces==1 && texture.mipLevels==1 && texture.firstMip==0 &&
           captured.valid && captured.minLinear && captured.magLinear && captured.anisotropy==1 &&
           captured.address[0]==2 && captured.address[1]==2 && captured.bias==0 &&
           captured.minLevel==0 && (captured.maxLevel==0 || captured.baseOnly) &&
           (texture.format==6 || texture.format==26 || texture.format==54)) {
            if(preciseShrink)bloomControl.preciseShrink=1;
            else {
                views[slot]=logicalBloomView(*resolvedSurface);
                if(bloomFilter)bloomControl.snap=1;
            }
        }
        if(scale_>1 && slot==0 && (fragFeatures&kFeatTexEnv01Flags0) &&
           draw.material==Native::WorldMaterial::fixed &&
           resolvedSurface && !cube && texture.faces==1 &&
           texture.mipLevels==1 && texture.firstMip==0 &&
           captured.valid && captured.minLinear && captured.magLinear && captured.anisotropy==1 &&
           captured.address[0]==2 && captured.address[1]==2 && captured.bias==0 &&
           captured.minLevel==0 && (captured.maxLevel==0 || captured.baseOnly) &&
           (texture.format==6 || texture.format==26 || texture.format==54) &&
           !blurRectEmpty(resolvedSurface->logicalBlurRegion)) {
            if(const auto* quad=checkedPostQuad();quad && blurCopyFootprint(*quad,
               resolvedSurface->logicalBlurRegion,texture.width,texture.height,scale_)) {
                colorLookup.logicalLookupMask|=1u;
                colorLookup.padding[0]=texture.width;colorLookup.padding[1]=texture.height;
                if(captureFrame_) {
                    const auto& region=resolvedSurface->logicalBlurRegion;
                    std::fprintf(stderr,"[LogicalBlurCopy] inspection=%u present=%llu command=%u draw=%u scale=%u key=%016llX size=%ux%u region=%u,%u,%u,%u\n",
                        inspection_,static_cast<unsigned long long>(presentCount_),command,smokeOrdinal,scale_,
                        static_cast<unsigned long long>(texture.key()),texture.width,texture.height,
                        region[0],region[1],region[2],region[3]);
                }
            }
        }
        if(scale_>1 && spatialColorCubeCopy && slot==(fragmentFlags==2?0u:1u) &&
           draw.textures[slot] && draw.textures[slot]->width==324 && draw.textures[slot]->height==18) {
            // This pass copies original 324x18 color-cube texels into a scaled
            // render target. Linear wrapping blends the opposite LUT edges
            // into its first physical pixels, tinting dark scenes at 2x/3x.
            // Append copies its source cube in slot0; its fractional RGB
            // lookup in slot1 keeps the original interpolation.
            captured.minLinear=captured.magLinear=captured.mipLinear=false;
            captured.anisotropy=1;captured.baseOnly=true;
        }
        if((colorLookupSlots&(1u<<slot)) && resolvedSurface &&
           texture.width==324 && texture.height==18 && texture.faces==1 && texture.mipLevels==1 && texture.firstMip==0 &&
           captured.valid && captured.minLinear && captured.magLinear && captured.anisotropy==1 &&
           captured.bias==0 && captured.minLevel==0 && (captured.maxLevel==0 || captured.baseOnly)) {
            // These original shaders use a fixed 18^3 color table, flattened
            // into 324x18 texels. The supported CCFuser copy/lerp/append/gamma
            // chain retains each logical texel in a constant scale-by-scale
            // block. A lookup must interpolate neighboring logical colors,
            // rather than acquire the flat intervals of physical block
            // filtering. Name and dimensions identify that data convention;
            // unknown consumers, CPU images and other sampler/LOD paths keep
            // their original coordinates. Verify the resource actually bound,
            // even when an owned CPU image is also present in the snapshot.
            D3D11_TEXTURE2D_DESC desc{};resolvedSurface->texture->GetDesc(&desc);
            if(desc.Width==324*scale_ && desc.Height==18*scale_ && desc.ArraySize==1 && desc.MipLevels==1)
                colorLookup.logicalLookupMask|=1u<<slot;
        }
        if(captured.valid) {
            if(captured.maxLevel<firstMip)return rejected(3);
            captured.minLevel=(std::max)(captured.minLevel,uint8_t(firstMip));
            // A completed resolve may be a depth/comparison texture or screen
            // data. Only owned 2D surface images with verified linear filters
            // are eligible. Preserve point sampling and explicit base-only
            // fetches as well as addressing, signed bias and resident LODs.
            // Original keeps the captured preference. Explicit 2x/4x/8x/16x
            // selections override it: the game's ordinary world maps already
            // request 16x, so taking the maximum makes every selection 16x.
            if((lowSurfaceDetail_ || anisotropy>1) && surfaceFiltering && !cube &&
               !resolvedSurface && draw.textures[slot] &&
               captured.minLinear && captured.magLinear && !captured.baseOnly) {
                captured.anisotropy=lowSurfaceDetail_?1:uint8_t(anisotropy);
                static const bool lighterTextures=[] {
                    const char* value=std::getenv("DARK_MATERIAL_MIP_BIAS");
                    return value && std::string_view(value)=="1";
                }();
                if (lighterTextures && texture.mipLevels>1 && captured.mipLinear)
                    captured.bias=(std::min)(captured.bias+1.0f,15.0f);
            }
            if(shadowProjector && slot==0) {
                captured.minLinear=captured.magLinear=captured.mipLinear=false;
                captured.anisotropy=1;
            }
            samplers[slot]=slotSampler(slot,captured);
        }
        else if(firstMip || captured.lodValid) {
            Native::WorldSampler fallback;
            fallback.minLinear=fallback.magLinear=fallback.mipLinear=!(shadowProjector && slot==0);
            fallback.address.fill(cube || draw.material==Native::WorldMaterial::post ||
                draw.material==Native::WorldMaterial::fixed?2:0);
            fallback.minLevel=uint8_t(firstMip);fallback.maxLevel=15;
            if(captured.lodValid) {
                if(captured.maxLevel<firstMip)return rejected(3);
                fallback.minLevel=(std::max)(fallback.minLevel,captured.minLevel);
                fallback.maxLevel=captured.maxLevel;fallback.baseOnly=captured.baseOnly;
                fallback.bias=captured.bias;
            }
            // Keep existing fallback addressing/filtering without sampling an
            // uninitialized prefix or discarding independently valid LOD limits.
            samplers[slot]=slotSampler(slot,fallback);
        } else if(shadowProjector && slot==0) {
            Native::WorldSampler pointFallback;
            pointFallback.minLinear=pointFallback.magLinear=pointFallback.mipLinear=false;
            pointFallback.address.fill(cube || draw.material==Native::WorldMaterial::post ||
                draw.material==Native::WorldMaterial::fixed?2:0);
            pointFallback.maxLevel=15;
            samplers[slot]=slotSampler(slot,pointFallback);
        } else samplers[slot]=(cube || draw.material==Native::WorldMaterial::post ||
            draw.material==Native::WorldMaterial::fixed)?cubeSampler_.Get():wrapSampler_.Get();
        if(shadowProjector && slot==0 && scale_>1 && resolvedSurface) {
            // Only a completed native atlas contains additional caster pixels.
            // CPU textures retain the guest pitch even if their dimensions
            // differ. Check the resource bound, not an optional CPU snapshot.
            D3D11_TEXTURE2D_DESC atlas{};resolvedSurface->texture->GetDesc(&atlas);
            if(atlas.Width==texture.width*scale_ && atlas.Height==texture.height*scale_ &&
               atlas.ArraySize==1 && atlas.MipLevels==1)
                shadowControl.scale=scale_;
        }
        // Fetch scaling belongs to the binding, including CPU-owned images.
        setSlotScale(slot,texture.exponent);
    }
    timing(profileTextures_);
    Native::setRenderSamplePhase(Native::RenderSamplePhase::geometry);
    const auto* a=draw.attributes.data();const auto flags=word(a+92);
    const auto& g=repeat?*repeat:draw.geometry; const auto count=g.indexCount;
    if (!g || ((flags&(2|0x4000)) && !draw.targets[4])) return rejected(4);
    if (!count) return rejected(5);
    const bool storedIndices = (g.indices->address != 0 || g.indices->id != 0);
    const auto ibGen=ibRing_.generation();
    Indices* idxPtr = nullptr;
    if(g.indices->gpuIdxLink.owner==instanceId_) {
        idxPtr=static_cast<Indices*>(g.indices->gpuIdxLink.entry);
        if(displayMemoCheck) {
            auto it=indices_.find(g.indices.get());
            displayMemoChecked("idxFast",it!=indices_.end() && &it->second==idxPtr);
        }
    } else if(lastIdxKey_ == g.indices.get())idxPtr = lastIdxVal_;
    if(!idxPtr) {
        if(const auto& ixf=idxFast_[fastPtrHash(g.indices.get(),kIdxFastShift)];
           ixf.key==g.indices.get() && (!ixf.ringGeneration || ixf.ringGeneration==ibGen)) {
            if(displayMemoCheck) {
                auto it=indices_.find(g.indices.get());
                Indices* expected=(it!=indices_.end())?&it->second:nullptr;
                if(!expected)if(auto it2=immediateIndicesMap_.find(g.indices.get());it2!=immediateIndicesMap_.end())expected=&it2->second;
                displayMemoChecked("idxFast",ixf.val==expected);
            }
            idxPtr=ixf.val;
        }
    }
    if(!idxPtr) {
        if(storedIndices) {
            if(auto it=indices_.find(g.indices.get());it!=indices_.end())idxPtr=&it->second;
        } else {
            if(auto it=immediateIndicesMap_.find(g.indices.get());it!=immediateIndicesMap_.end())idxPtr=&it->second;
            else if(auto it2=indices_.find(g.indices.get());it2!=indices_.end())idxPtr=&it2->second;
        }
    }
    const bool staleIdx = idxPtr && idxPtr->ringGeneration && idxPtr->ringGeneration!=ibGen;
    Indices* const validIdxPtr = staleIdx ? nullptr : idxPtr;
    const uint32_t indexSize = validIdxPtr ? validIdxPtr->indexSize : uint32_t(g.indices->indices.size());
    if (g.firstIndex>indexSize || count>indexSize-g.firstIndex) return rejected(5);
    const bool storedUpload = (g.vertices->address != 0 || g.vertices->id != 0);
    const auto vbGen=vbRing_.generation();
    Geometry* geomPtr = nullptr;
    if(g.vertices->gpuGeomLink.owner==instanceId_) {
        geomPtr=static_cast<Geometry*>(g.vertices->gpuGeomLink.entry);
        if(displayMemoCheck) {
            auto it=geometry_.find(g.vertices.get());
            displayMemoChecked("geomFast",it!=geometry_.end() && &it->second==geomPtr);
        }
    } else if(lastGeomKey_ == g.vertices.get())geomPtr = lastGeomVal_;
    if(!geomPtr) {
        if(const auto& gf=geomFast_[fastPtrHash(g.vertices.get(),kGeomFastShift)];
           gf.key==g.vertices.get() && (!gf.ringGeneration || gf.ringGeneration==vbGen)) {
            if(displayMemoCheck) {
                auto it=geometry_.find(g.vertices.get());
                Geometry* expected=(it!=geometry_.end())?&it->second:nullptr;
                if(!expected)if(auto it2=immediateGeometry_.find(g.vertices.get());it2!=immediateGeometry_.end())expected=&it2->second;
                displayMemoChecked("geomFast",gf.val==expected);
            }
            geomPtr=gf.val;
        }
    }
    if(!geomPtr) {
        if(storedUpload) {
            if(auto it=geometry_.find(g.vertices.get());it!=geometry_.end())geomPtr=&it->second;
        } else {
            if(auto it=immediateGeometry_.find(g.vertices.get());it!=immediateGeometry_.end())geomPtr=&it->second;
            else if(auto it2=geometry_.find(g.vertices.get());it2!=geometry_.end())geomPtr=&it2->second;
        }
    }
    const bool staleGeom = geomPtr && geomPtr->ringGeneration && geomPtr->ringGeneration!=vbGen;
    Geometry* const validGeomPtr = staleGeom ? nullptr : geomPtr;
    const auto& formats=validGeomPtr?validGeomPtr->formats:g.vertices->formats;const auto& options=draw.options;
    // A missing normal stream is dead prologue data when no live output can
    // consume R9 and no skinning/tangent/normalize stage can observe it. The
    // shader still compiles with USE_NORMAL; missing slots already decode to
    // finite (0,0,0,1). Anything else keeps the original strict rejection.
    const bool missingNormal=options.normal && !formats[9];
    const bool deadNormal=missingNormal && !options.weights && !options.tangents &&
        !options.normalizeNormal && normalIndependentDrawModes(options);
    if ((missingNormal && !deadNormal) || (options.vertexColor && !formats[10]) ||
        (options.weights && (!formats[12] || !formats[13])) ||
        (options.weights>4 && (!formats[14] || !formats[15]))) return rejected(6);
    for (unsigned s=0;s<8;++s) {
        if(options.modes[s]==7 && s!=0)return rejected(7);
        const bool textureInput=options.modes[s]==0 || options.modes[s]==7 || options.modes[s]==13 || options.modes[s]==22;
        const bool tangentInput=options.tangents && (s==2 || s==3);
        if((textureInput || tangentInput) && options.coordinates[s]>=8)return rejected(7);
        // Original82871600 links an absent tangent semantic to constant zero
        // XYZ (cache record13), rather than a different UV stream. Tangents
        // consume XYZ only; decodeWorldVertices already owns that default.
        // The original unmasked RadialBlurInvert quad has only UV0. UV1
        // feeds its three null masks exclusively, so this absent semantic
        // cannot affect the result; decodeWorldVertices supplies finite zeros.
        const bool deadMaskCoordinate=unmaskedRadialBlur && s==1 &&
            options.modes[s]==0 && options.coordinates[s]==1;
        if(textureInput && !formats[options.coordinates[s]+1] && !deadMaskCoordinate)return rejected(7);
    }
    geomPtr=validGeomPtr;
    if(staleGeom) {
        if(lastGeomKey_==g.vertices.get()) {lastGeomKey_=nullptr;lastGeomVal_=nullptr;}
        if(auto& e=geomFast_[fastPtrHash(g.vertices.get(),kGeomFastShift)];e.key==g.vertices.get())e={};
        immediateGeometry_.erase(g.vertices.get());
    }
    if (!geomPtr) {
        // Index bytes are budgeted separately at their own miss below.
        // Transient immediate snapshots bypass the budget (see header).
        const size_t estimate=size_t(g.vertices->vertexCount)*sizeof(Native::WorldVertex);
        if (storedUpload && !budgetFor(estimate)) return rejected(12);
        Geometry native;native.source=ownerOf(g.vertices);native.formats=formats;
        std::vector<Native::WorldVertex> vertices;
        const auto decodeStart=Clock::now();
        if (!Native::decodeWorldVertices(*g.vertices,vertices)) return rejected(8);
        native.metadata=worldVertexMetadata(vertices,formats);
        const size_t decodedBytes=vertices.size()*sizeof(Native::WorldVertex);
        const double decodeMs=millisBetween(decodeStart,Clock::now());
        if (decodeMs > worstDecodeMs_) { worstDecodeMs_=decodeMs; worstDecodeBytes_=decodedBytes; }
        workTotals_.decodeMs+=decodeMs;
        const auto uploadStart=Clock::now();
        if(!storedUpload && vbRing_.enabled() && decodedBytes<=vbRing_.maxSingleUpload()) {
            const auto alloc=vbRing_.write(vertices.data(),UINT(decodedBytes),16);
            native.rawBuffer=alloc.buffer;native.vbOffset=alloc.offset;native.ringGeneration=alloc.generation;
            geomPtr=&immediateGeometry_.emplace(g.vertices.get(),std::move(native)).first->second;
            ++vertexUploads_;
            noteWorstUpload(millisBetween(uploadStart,Clock::now()),decodedBytes,"vertex-ring");
        } else {
            StaticBufferArena::Allocation arenaAlloc{};
            if(useStaticArena && storedUpload)
                arenaAlloc=vbArena_.allocate(device_.Get(),context_.Get(),vertices.data(),UINT(decodedBytes));
            if(arenaAlloc.buffer) {
                native.rawBuffer=arenaAlloc.buffer;
                native.vbOffset=0;
                native.baseVertex=INT(arenaAlloc.byteOffset/sizeof(Native::WorldVertex));
                if (packedWorldVerticesEnabled())
                    uploadPackedVertices(native.rawBuffer,UINT(native.baseVertex),vertices);
                native.arenaPage=arenaAlloc.pageIndex;
                native.arenaBytes=arenaAlloc.alignedBytes;
            } else {
                D3D11_BUFFER_DESC b{};b.ByteWidth=UINT(decodedBytes);b.BindFlags=D3D11_BIND_VERTEX_BUFFER;b.Usage=D3D11_USAGE_IMMUTABLE;
                if(!storedUpload)
                    native.transientCapacity=transientBuffers_.upload(vertices.data(),b.ByteWidth,b.BindFlags,native.buffer);
                else {
                    D3D11_SUBRESOURCE_DATA data{vertices.data(),0,0};check(device_->CreateBuffer(&b,&data,&native.buffer),"world VB");
                }
                native.rawBuffer=native.buffer.Get();
            }
            const size_t bytes=native.bytes();
            // Evict only the least recently used resource. Clearing the whole
            // cache at128 entries reuploaded the opening level every frame.
            while (!geometry_.empty() && geometryBytes_+bytes>256*1024*1024) {
                auto oldest=std::min_element(geometry_.begin(),geometry_.end(),[](const auto& l,const auto& r){return l.second.used<r.second.used;});
                if(lastGeomKey_==oldest->first) {lastGeomKey_=nullptr;lastGeomVal_=nullptr;}
                if(auto& e=geomFast_[fastPtrHash(oldest->first,kGeomFastShift)];e.key==oldest->first)e={};
                if(oldest->second.source && oldest->second.source->gpuGeomLink.owner==instanceId_) {
                    oldest->second.source->gpuGeomLink.owner=0;oldest->second.source->gpuGeomLink.entry=nullptr;
                }
                if(oldest->second.arenaPage!=UINT32_MAX) {
                    if(boundVB_==oldest->second.rawBuffer) {boundVB_=nullptr;boundVBOffset_=0;}
                    releaseVertexAllocation(oldest->second.arenaPage,oldest->second.arenaBytes);
                } else {
                    transientBuffers_.recycle(oldest->second.buffer,oldest->second.transientCapacity,D3D11_BIND_VERTEX_BUFFER);
                }
                geometryBytes_-=oldest->second.bytes();geometry_.erase(oldest);++staticEvictionGen_;
            }
            geometryBytes_+=bytes;++vertexUploads_;
            if (storedUpload) frameUploadBytes_+=bytes;
            const auto emplaced=geometry_.emplace(g.vertices.get(),std::move(native)).first;
            geomPtr=&emplaced->second;
            if(emplaced->second.source) {
                emplaced->second.source->gpuGeomLink.entry=geomPtr;
                emplaced->second.source->gpuGeomLink.owner=instanceId_;
            }
            if(!storedUpload)immediateVertices_.push_back(g.vertices.get());
            noteWorstUpload(millisBetween(uploadStart,Clock::now()),bytes,geomPtr->arenaPage!=UINT32_MAX?"vertex-arena":geomPtr->transientCapacity?"vertex-transient":"vertex");
        }
    }
    geomFast_[fastPtrHash(g.vertices.get(),kGeomFastShift)]={g.vertices.get(),geomPtr,geomPtr->ringGeneration};
    lastGeomKey_=g.vertices.get();lastGeomVal_=geomPtr;
    if(geometryBytes_>192u*1024u*1024u)geomPtr->used=++resourceUse_;
    const auto clipMask=draw.clipPlanes.enabledMask();
    if(clipMask)for(unsigned plane=0;plane<draw.clipPlanes.planes.size();++plane)
        if(clipMask&(1u<<plane))for(float coefficient:draw.clipPlanes.planes[plane])
            if(!std::isfinite(coefficient))return rejected(11);
    const unsigned userClip=clipMask?(draw.clipPlanes.cullOnly()?2u:1u):0u;
    static const bool depthPositionOnly=std::getenv("DARK_FULL_DEPTH_VERTEX")==nullptr;
    const bool positionOnly=depthPositionOnly && !userClip && !fragFound;
    const unsigned rasterVariant=positionOnly?3u:userClip?userClip:fragFound?frag->rasterVariant:0u;
    WorldVertexShaderD3D11* shaderPtr = nullptr;
    for(const auto& m : shaderMemo_) {
        if(m.valid && m.rasterVariant==rasterVariant && draw.options == m.options) {
            shaderPtr = m.shader; break;
        }
    }
    if(!shaderPtr) {
        const auto key=shaderKey(draw.options,rasterVariant);auto& shader=cacheEntry(shaders_,std::string_view(key.data(),key.size()));
        if (!shader) {
            const auto createStart=Clock::now();
            shader=std::make_unique<WorldVertexShaderD3D11>(device_.Get(),draw.options,true,userClip,positionOnly,materialMask(rasterVariant));
            workTotals_.vertexShaderCreateMs+=millisBetween(createStart,Clock::now());
            workTotals_.vertexShaderCompileMs+=shader->compileMs();
            vertexShaderCompileCount_+=shader->compiled();
        }
        shaderPtr = shader.get();
        auto& slot=shaderMemo_[shaderMemoCursor_&31u];
        ++shaderMemoCursor_;
        slot.options=draw.options;slot.rasterVariant=rasterVariant;slot.shader=shaderPtr;slot.valid=true;
    }
    timing(profileGeometry_);
    Native::setRenderSamplePhase(Native::RenderSamplePhase::constants);
    const bool useRing=constantRing_.enabled();
    const uint64_t ringGenStart=useRing?constantRing_.generation():0;
    ConstantRingBuffer::BatchGuard ringBatch(useRing?&constantRing_:nullptr,16384);
    ConstantRingBuffer::Slice vsBindSlice{};
    if (!shaderPtr->bind(context_.Get(),draw.constants,{},&geomPtr->metadata.indexBounds,
                      bindingsValid_ && boundVertex_==shaderPtr,
                      useRing?&constantRing_:nullptr,&vsBindSlice)) return rejected(10);
    boundVertex_=shaderPtr;
    timing(profileBinding_);
    Native::setRenderSamplePhase(Native::RenderSamplePhase::states);
    std::array<Native::EngineVector,2> viewportValues{draw.depthRange,Native::EngineVector{1,0,0,0}};
    // Enlarge only owned, flat UI rectangles. The original constants and
    // immutable geometry remain shared with any subsequent draw unchanged.
    if(promptSlots && promptSource_==Native::PromptRenderSource::KeyboardMouse && draw.material==Native::WorldMaterial::fixed && !(flags&6) &&
       !options.weights && !options.positionConversion && options.modes[0]!=7 &&
       g.vertices->vertexCount==4 && count==6) {
        std::vector<Native::WorldVertex> vertices;
        if(Native::decodeWorldVertices(*g.vertices,vertices) && vertices.size()==4) {
            std::array<Native::EngineVector,4> clip{};
            for(size_t vertex=0;vertex<4;++vertex) for(unsigned row=0;row<4;++row)
                for(unsigned column=0;column<4;++column)
                    clip[vertex][row] += draw.constants.vectors[row][column] *
                        (vertices[vertex].position[column]+draw.constants.vectors[7][column]);
            std::array<float,4> bounds{-1,-1,1,1};
            if(flags&0x20) {
                const auto leftTop=word(a+112),rightBottom=word(a+116);
                const float width=float(draw.viewport[2]),height=float(draw.viewport[3]);
                if(width>0 && height>0) {
                    bounds={2*(float(leftTop&65535)-draw.viewport[0])/width-1,
                        1-2*(float(rightBottom>>16)-draw.viewport[1])/height,
                        2*(float(rightBottom&65535)-draw.viewport[0])/width-1,
                        1-2*(float(leftTop>>16)-draw.viewport[1])/height};
                } else bounds={0,0,0,0};
            }
            viewportValues[1]=Prompts::promptQuadTransform(clip,
                std::span<const uint16_t>(g.indices->indices).subspan(g.firstIndex,count),bounds);
        }
    }
    bool needVsViewportBind=false;
    if(useRing) {
        if(!viewportUploaded_ || !vsViewportSlice_.valid(constantRing_.generation()) ||
           !equalBytes32(uploadedViewport_.data(),viewportValues.data())) {
            vsViewportSlice_=constantRing_.write(viewportValues.data(),sizeof(uploadedViewport_));
            ++worldConstantUpdates;
            uploadedViewport_=viewportValues;viewportUploaded_=true;vsViewportBound_=false;
        }
        needVsViewportBind=!bindingsValid_ || !vsViewportBound_;
    } else {
        if(!viewportUploaded_ || !equalBytes32(uploadedViewport_.data(),viewportValues.data())) {
            updateConstants(context_.Get(),viewportConstants_.Get(),viewportValues.data(),sizeof(uploadedViewport_));
            uploadedViewport_=viewportValues;viewportUploaded_=true;
        }
        if(!bindingsValid_) {
            ID3D11Buffer* viewportBuffer=viewportConstants_.Get();context_->VSSetConstantBuffers(2,1,&viewportBuffer);
        }
    }
    if(!bindingsValid_) {
        pixelBuffersBound_=false;clipBufferBound_=false;
        psFragmentBound_=false;psScalesBound_=false;psAlphaBound_=false;vsViewportBound_=false;
    }
    if(userClip) {
        ClipConstants clipValues{};clipValues.control[0]=clipMask;
        // Disabled slots may retain stale nonfinite engine coefficients. They
        // are neither validated nor uploaded, and emit a constant +1 distance.
        for(unsigned plane=0;plane<clipValues.planes.size();++plane)
            if(clipMask&(1u<<plane))clipValues.planes[plane]=draw.clipPlanes.planes[plane];
        if(!clipConstants_) {
            D3D11_BUFFER_DESC buffer{};buffer.ByteWidth=sizeof(ClipConstants);
            buffer.BindFlags=D3D11_BIND_CONSTANT_BUFFER;buffer.Usage=D3D11_USAGE_DYNAMIC;
            buffer.CPUAccessFlags=D3D11_CPU_ACCESS_WRITE;
            check(device_->CreateBuffer(&buffer,nullptr,&clipConstants_),"user clip constants");
        }
        if(!clipUploaded_ || std::memcmp(&uploadedClip_,&clipValues,sizeof(clipValues))) {
            updateConstants(context_.Get(),clipConstants_.Get(),&clipValues,sizeof(clipValues));
            uploadedClip_=clipValues;clipUploaded_=true;
        }
        if(!clipBufferBound_) {
            ID3D11Buffer* clipBuffer=clipConstants_.Get();context_->VSSetConstantBuffers(3,1,&clipBuffer);
            clipBufferBound_=true;
        }
    }
    idxPtr=validIdxPtr;
    if(staleIdx) {
        if(lastIdxKey_==g.indices.get()) {lastIdxKey_=nullptr;lastIdxVal_=nullptr;}
        if(auto& e=idxFast_[fastPtrHash(g.indices.get(),kIdxFastShift)];e.key==g.indices.get())e={};
        immediateIndicesMap_.erase(g.indices.get());
    }
    Native::setRenderSamplePhase(Native::RenderSamplePhase::indices);
    if(!idxPtr) {
        const auto& indices=g.indices->indices;
        const size_t bytes=indices.size()*sizeof(uint16_t);
        if(bytes>UINT_MAX)return rejected(5);
        if (storedIndices && !budgetFor(bytes)) return rejected(12);
        const auto uploadStart=Clock::now();
        Indices native;native.source=ownerOf(g.indices);native.indexSize=uint32_t(indices.size());
        native.maximum=*std::max_element(indices.begin(),indices.end());
        native.eyeLayers=WorldEyeGlow::layeredIndices(indices);
        if(!storedIndices && ibRing_.enabled() && bytes<=ibRing_.maxSingleUpload()) {
            const auto alloc=ibRing_.write(indices.data(),UINT(bytes),16);
            native.rawBuffer=alloc.buffer;native.ibOffset=alloc.offset;native.ringGeneration=alloc.generation;
            idxPtr=&immediateIndicesMap_.emplace(g.indices.get(),std::move(native)).first->second;
            ++indexUploads_;
            noteWorstUpload(millisBetween(uploadStart,Clock::now()),bytes,"index-ring");
        } else {
            StaticBufferArena::Allocation arenaAlloc{};
            if(useStaticArena && storedIndices)
                arenaAlloc=ibArena_.allocate(device_.Get(),context_.Get(),indices.data(),UINT(bytes));
            if(arenaAlloc.buffer) {
                native.rawBuffer=arenaAlloc.buffer;
                native.ibOffset=0;
                native.baseIndex=arenaAlloc.byteOffset/sizeof(uint16_t);
                native.arenaPage=arenaAlloc.pageIndex;
                native.arenaBytes=arenaAlloc.alignedBytes;
            } else {
                D3D11_BUFFER_DESC ib{};ib.ByteWidth=UINT(bytes);ib.BindFlags=D3D11_BIND_INDEX_BUFFER;ib.Usage=D3D11_USAGE_IMMUTABLE;
                if(!storedIndices)
                    native.transientCapacity=transientBuffers_.upload(indices.data(),ib.ByteWidth,ib.BindFlags,native.buffer);
                else {
                    D3D11_SUBRESOURCE_DATA data{indices.data(),0,0};check(device_->CreateBuffer(&ib,&data,&native.buffer),"world IB");
                }
                native.rawBuffer=native.buffer.Get();
            }
            const size_t allocationBytes=native.bytes();
            while(!indices_.empty() && indexBytes_+allocationBytes>64*1024*1024) {
                auto oldest=std::min_element(indices_.begin(),indices_.end(),[](const auto& l,const auto& r){return l.second.used<r.second.used;});
                if(lastIdxKey_==oldest->first) {lastIdxKey_=nullptr;lastIdxVal_=nullptr;}
                if(auto& e=idxFast_[fastPtrHash(oldest->first,kIdxFastShift)];e.key==oldest->first)e={};
                if(oldest->second.source && oldest->second.source->gpuIdxLink.owner==instanceId_) {
                    oldest->second.source->gpuIdxLink.owner=0;oldest->second.source->gpuIdxLink.entry=nullptr;
                }
                if(oldest->second.arenaPage!=UINT32_MAX) {
                    if(boundIB_==oldest->second.rawBuffer) {boundIB_=nullptr;boundIBOffset_=0;boundIBFormat_=DXGI_FORMAT_UNKNOWN;}
                    ibArena_.release(oldest->second.arenaPage,oldest->second.arenaBytes);
                } else {
                    transientBuffers_.recycle(oldest->second.buffer,oldest->second.transientCapacity,D3D11_BIND_INDEX_BUFFER);
                }
                indexBytes_-=oldest->second.bytes();indices_.erase(oldest);++staticEvictionGen_;
            }
            const auto emplaced=indices_.emplace(g.indices.get(),std::move(native)).first;indexBytes_+=allocationBytes;++indexUploads_;
            idxPtr=&emplaced->second;
            if(emplaced->second.source) {
                emplaced->second.source->gpuIdxLink.entry=idxPtr;
                emplaced->second.source->gpuIdxLink.owner=instanceId_;
            }
            if(!storedIndices)immediateIndices_.push_back(g.indices.get());
            if (storedIndices) frameUploadBytes_+=allocationBytes;
            noteWorstUpload(millisBetween(uploadStart,Clock::now()),allocationBytes,idxPtr->arenaPage!=UINT32_MAX?"index-arena":idxPtr->transientCapacity?"index-transient":"index");
        }
    }
    idxFast_[fastPtrHash(g.indices.get(),kIdxFastShift)]={g.indices.get(),idxPtr,idxPtr->ringGeneration};
    lastIdxKey_=g.indices.get();lastIdxVal_=idxPtr;
    if(indexBytes_>48u*1024u*1024u)idxPtr->used=++resourceUse_;
    // Most complete immutable index buffers fit this vertex stream. Keep the
    // subset fallback for shared IBs whose other draws use a larger VB.
    if(idxPtr->maximum>=geomPtr->metadata.count) {
        bool validSub=false,foundSub=false;
        for(const auto& sr:idxPtr->subrangeMax_) {
            if(sr.valid && sr.first==g.firstIndex && sr.count==count) {
                foundSub=true;validSub=sr.maxIdx<geomPtr->metadata.count;break;
            }
        }
        if(!foundSub) {
            const auto& indices=g.indices->indices;
            const uint16_t subMax=*std::max_element(indices.begin()+g.firstIndex,indices.begin()+g.firstIndex+count);
            idxPtr->subrangeMax_[idxPtr->subrangeNext_++&15u]={g.firstIndex,count,subMax,true};
            validSub=subMax<geomPtr->metadata.count;
        }
        if(!validSub)return rejected(9);
    }
    Native::setRenderSamplePhase(Native::RenderSamplePhase::states);
    auto width=draw.viewport[0]+draw.viewport[2],height=draw.viewport[1]+draw.viewport[3];
    // Allocation history can leave the two attachments at different extents.
    // D3D11 requires a matching pair; retain the union before obtaining views
    // so neither attachment shrinks or loses pixels from an earlier viewport.
    // The two targets usually repeat from draw to draw: remember their map
    // nodes (surfaceMemo_) instead of hashing the keys again for each use.
    auto knownSurface=[&](unsigned memo,uint64_t key) -> Surface* {
        auto& entry=surfaceMemo_[memo];
        if(displayMemoCheck && entry.surface && entry.key==key) {
            const auto found=surfaces_.find(key);
            displayMemoChecked("surface",found!=surfaces_.end() && &found->second==entry.surface);
        }
        if(entry.surface && entry.key==key)return entry.surface;
        const auto found=surfaces_.find(key);
        if(found==surfaces_.end())return nullptr;
        entry={key,&found->second};
        return entry.surface;
    };
    auto retainExtent=[&](unsigned memo,uint64_t key) {
        if(const auto* found=knownSurface(memo,key)) {
            width=(std::max)(width,found->width);height=(std::max)(height,found->height);
        }
    };
    // surface() returns an existing large enough entry as it is.
    auto targetSurface=[&](unsigned memo,uint64_t key,bool depthTarget) -> Surface& {
        if(auto* known=knownSurface(memo,key);known && known->texture && known->width>=width && known->height>=height)return *known;
        auto& created=surface(key,width,height,depthTarget);
        surfaceMemo_[memo]={key,&created};
        return created;
    };
    // A textured/alpha-tested shadow caster needs its pixel shader even when
    // the original draw binds only depth. Fragment presence does not imply a
    // color attachment; preserve that separation through allocation/binding.
    const bool hasColor=draw.targets[0] && draw.material!=Native::WorldMaterial::depth;
    const uint64_t depthKey=draw.targets[4]?draw.surfaceKey(4):0,colorKey=hasColor?draw.surfaceKey(0):0;
    if(draw.targets[4])retainExtent(1,depthKey);
    if(hasColor)retainExtent(0,colorKey);
    Surface* const depthSurface=draw.targets[4]?&targetSurface(1,depthKey,true):nullptr;
    Surface* const colorSurface=hasColor?&targetSurface(0,colorKey,false):nullptr;
    auto* depth=depthSurface?depthSurface->depth.Get():nullptr;
    ID3D11RenderTargetView* color=colorSurface?colorSurface->color.Get():nullptr;
    if(!bindingsValid_ || boundColor_!=color || boundDepth_!=depth) {
        if(!bindingsValid_) {
            boundViews_.fill(nullptr);context_->PSSetShaderResources(0,16,boundViews_.data());
        } else {
            unsigned first=16,last=0;
            for(unsigned i=0;i<16;++i)if(boundViews_[i]) {if(first==16)first=i;last=i;boundViews_[i]=nullptr;}
            if(first<16)context_->PSSetShaderResources(first,last-first+1,boundViews_.data()+first);
        }
        context_->OMSetRenderTargets(color?1:0,color?&color:nullptr,depth);
        boundColor_=color;boundDepth_=depth;
    }
    // The three state objects depend only on attribute bytes 92..147, the
    // render scale and the sample count (stateMemo_). Consecutive draws mostly
    // repeat them; the descriptors and cache entries of the last draw then stand.
    const bool statesKnown=stateMemo_.valid && stateMemo_.scale==scale_ && stateMemo_.samples==sampleCount_ &&
        equalBytes56(stateMemo_.attributes.data(),a+92);
    std::optional<StateMemo> checkedStates;
    if(displayMemoCheck && statesKnown)checkedStates=stateMemo_;
    if(!statesKnown || displayMemoCheck) {
        stateMemo_.valid=false;
        // Original82248680 selects ALWAYS when testing is off while retaining
        // independent depth writes (82248118). D3D11 disables writes as well when
        // DepthEnable is false; DV5 needs those writes to mask its second pass.
        D3D11_DEPTH_STENCIL_DESC ds{};ds.DepthEnable=(flags&6)!=0;ds.DepthWriteMask=(flags&4)?D3D11_DEPTH_WRITE_MASK_ALL:D3D11_DEPTH_WRITE_MASK_ZERO;
        ds.DepthFunc=(flags&2)?WorldRenderState::depthComparison(a[96]):D3D11_COMPARISON_ALWAYS;
        if(ds.DepthEnable && ds.DepthFunc==D3D11_COMPARISON_EQUAL && !(flags&0x40000))
            ds.DepthWriteMask=D3D11_DEPTH_WRITE_MASK_ZERO;
        ds.StencilEnable=(flags&0x4000)!=0;ds.StencilReadMask=a[125];ds.StencilWriteMask=a[126];
        ds.FrontFace=WorldRenderState::stencilFace(a+120);ds.BackFace=(flags&0x80)?WorldRenderState::stencilFace(a+122):ds.FrontFace;
        if(depthStates_.size()>512)depthStates_.clear();
        auto& depthState=depthStates_.entry(ds);
        if(!depthState)check(device_->CreateDepthStencilState(&ds,&depthState),"world depth state");
        D3D11_BLEND_DESC blend{};blend.RenderTarget[0].RenderTargetWriteMask=UINT8(((flags&0x100000)?7:0)|((flags&0x1000000)?8:0));
        blend.AlphaToCoverageEnable=(flags&1)!=0;
        if (flags&8) {
            constexpr D3D11_BLEND factors[]{D3D11_BLEND_ZERO,D3D11_BLEND_ZERO,D3D11_BLEND_ONE,D3D11_BLEND_SRC_COLOR,D3D11_BLEND_INV_SRC_COLOR,
                D3D11_BLEND_SRC_ALPHA,D3D11_BLEND_INV_SRC_ALPHA,D3D11_BLEND_DEST_ALPHA,D3D11_BLEND_INV_DEST_ALPHA,
                D3D11_BLEND_DEST_COLOR,D3D11_BLEND_INV_DEST_COLOR,D3D11_BLEND_SRC_ALPHA_SAT};
            if (a[144]>=std::size(factors) || a[145]>=std::size(factors)) return rejected(11);
            auto& rt=blend.RenderTarget[0];rt.BlendEnable=TRUE;rt.SrcBlend=factors[a[144]];rt.DestBlend=factors[a[145]];
            auto alpha=[](D3D11_BLEND f) {return f==D3D11_BLEND_SRC_COLOR?D3D11_BLEND_SRC_ALPHA:f==D3D11_BLEND_INV_SRC_COLOR?D3D11_BLEND_INV_SRC_ALPHA:
                f==D3D11_BLEND_DEST_COLOR?D3D11_BLEND_DEST_ALPHA:f==D3D11_BLEND_INV_DEST_COLOR?D3D11_BLEND_INV_DEST_ALPHA:f;};
            rt.SrcBlendAlpha=alpha(rt.SrcBlend);rt.DestBlendAlpha=alpha(rt.DestBlend);rt.BlendOp=rt.BlendOpAlpha=D3D11_BLEND_OP_ADD;
        }
        if(blendStates_.size()>512)blendStates_.clear();
        auto& blendState=blendStates_.entry(blend);
        if(!blendState)check(device_->CreateBlendState(&blend,&blendState),"world blend state");
        D3D11_RASTERIZER_DESC raster{};raster.FillMode=D3D11_FILL_SOLID;raster.CullMode=(flags&0x800)?D3D11_CULL_BACK:D3D11_CULL_NONE;
        // Original822482CC sets face=1 (CW front) when culling is enabled
        // without0x1000, and face=0 (CCW front) with0x1000. Disabling culling
        // clears both cull and face bits, also defining the stencil front side.
        raster.FrontCounterClockwise=!(flags&0x800) || (flags&0x1000)!=0;
        raster.DepthClipEnable=TRUE;raster.ScissorEnable=(flags&0x20)!=0;raster.MultisampleEnable=sampleCount_>1;
        if(!WorldRenderState::depthBias(flags,std::bit_cast<float>(word(a+100)),
            std::bit_cast<float>(word(a+104)),scale_,raster))return rejected(11);
        if(rasterStates_.size()>512)rasterStates_.clear();
        auto& rasterState=rasterStates_.entry(raster);
        if(!rasterState)check(device_->CreateRasterizerState(&raster,&rasterState),"world raster state");
        stateMemo_.depth=ds;stateMemo_.blend=blend;stateMemo_.raster=raster;
        stateMemo_.depthState=depthState.Get();stateMemo_.blendState=blendState.Get();stateMemo_.rasterState=rasterState.Get();
        std::memcpy(stateMemo_.attributes.data(),a+92,stateMemo_.attributes.size());
        stateMemo_.scale=scale_;stateMemo_.samples=sampleCount_;stateMemo_.valid=true;
    }
    if(displayMemoCheck && statesKnown)displayMemoChecked("states",
        !std::memcmp(&checkedStates->depth,&stateMemo_.depth,sizeof(stateMemo_.depth)) &&
        !std::memcmp(&checkedStates->blend,&stateMemo_.blend,sizeof(stateMemo_.blend)) &&
        !std::memcmp(&checkedStates->raster,&stateMemo_.raster,sizeof(stateMemo_.raster)) &&
        checkedStates->depthState==stateMemo_.depthState && checkedStates->blendState==stateMemo_.blendState &&
        checkedStates->rasterState==stateMemo_.rasterState);
    // Copies: the fog verification replays draws from inside this one, and
    // each replayed draw rewrites stateMemo_.
    const D3D11_DEPTH_STENCIL_DESC ds=stateMemo_.depth;const D3D11_RASTERIZER_DESC raster=stateMemo_.raster;
    const UINT8 colorWriteMask=stateMemo_.blend.RenderTarget[0].RenderTargetWriteMask;
    auto* const depthState=stateMemo_.depthState;auto* const blendState=stateMemo_.blendState;auto* const rasterState=stateMemo_.rasterState;
    if(!bindingsValid_ || boundDepthState_!=depthState || boundStencil_!=a[124]) {
        context_->OMSetDepthStencilState(depthState,a[124]);boundDepthState_=depthState;boundStencil_=a[124];
    }
    if(!bindingsValid_ || boundBlend_!=blendState) {
        context_->OMSetBlendState(blendState,nullptr,~0u);boundBlend_=blendState;
    }
    if(!bindingsValid_ || boundRaster_!=rasterState) {context_->RSSetState(rasterState);boundRaster_=rasterState;}
    const auto leftTop=word(a+112),rightBottom=word(a+116);
    D3D11_RECT rect{LONG((leftTop&65535)*scale_),LONG((leftTop>>16)*scale_),LONG((rightBottom&65535)*scale_),LONG((rightBottom>>16)*scale_)};
    if(!bindingsValid_ || !equalBytes16(&boundScissor_,&rect)) {context_->RSSetScissorRects(1,&rect);boundScissor_=rect;}
    D3D11_VIEWPORT viewport{float(draw.viewport[0]*scale_),float(draw.viewport[1]*scale_),float(draw.viewport[2]*scale_),float(draw.viewport[3]*scale_),0,1};
    if(!bindingsValid_ || std::memcmp(&boundViewport_,&viewport,sizeof(viewport))) {context_->RSSetViewports(1,&viewport);boundViewport_=viewport;}
    // Intel Gen9.5 D3D11 drivers can drop depth-only, depth-write-disabled
    // draws (e.g. DepthFunc=ALWAYS) when no pixel shader is bound, causing
    // active D3D11_QUERY_OCCLUSION queries to report zero samples. Binding a
    // zero-output pixel shader preserves hardware occlusion counting without
    // writing color or altering depth/stencil behavior.
    const unsigned alphaFunction=(flags&1)?8u:unsigned(a[97]);
    const bool useOpaque=fragFound && alphaFunction==8u && frag->opaqueShader && !draw.screenFog;
    const bool additiveRgbOnly=stateMemo_.blend.RenderTarget[0].BlendEnable &&
        stateMemo_.blend.RenderTarget[0].SrcBlend==D3D11_BLEND_ONE &&
        stateMemo_.blend.RenderTarget[0].DestBlend==D3D11_BLEND_ONE &&
        stateMemo_.blend.RenderTarget[0].BlendOp==D3D11_BLEND_OP_ADD &&
        colorWriteMask==7u && !activeHistogram_.source;
    const auto keepsStencil=[](const D3D11_DEPTH_STENCILOP_DESC& face) {
        return face.StencilFailOp==D3D11_STENCIL_OP_KEEP && face.StencilDepthFailOp==D3D11_STENCIL_OP_KEEP &&
            face.StencilPassOp==D3D11_STENCIL_OP_KEEP;
    };
    const bool useFastUnit=useOpaque && !anyNonZeroExponent && frag->fastUnitShader &&
        (!frag->fastUnitRequiresAdditiveRgb || additiveRgbOnly) &&
        (!frag->distanceLimitedLight || (ds.DepthWriteMask==D3D11_DEPTH_WRITE_MASK_ZERO &&
            (!ds.StencilEnable || !ds.StencilWriteMask || (keepsStencil(ds.FrontFace) && keepsStencil(ds.BackFace)))));
    auto* pixel=!fragFound?((activeHistogram_.source && activeHistogram_.query)?occlusionNullPixel_.Get():nullptr):
        (useFastUnit?frag->fastUnitShader.Get():useOpaque?frag->opaqueShader.Get():frag->shader.Get());
    if(!bindingsValid_ || boundPixel_!=pixel) {context_->PSSetShader(pixel,nullptr,0);boundPixel_=pixel;}
    static constexpr std::array<Native::EngineVector,16> kUnitScales=[]{
        std::array<Native::EngineVector,16> u{};
        for(auto& v:u)v={1.0f,1.0f,1.0f,1.0f};
        return u;
    }();
    if(fragFound) {
        struct AlphaTest {uint32_t function;float reference;uint32_t eyeFade;float eyeProjection;Native::EngineVector eyeRay;};
        const float eye=(fragFeatures&kFeatEyeGlow)?eyeProjection(draw,g):0.0f;
        const auto ray=eye?WorldEyeGlow::ray(draw,scale_):Native::EngineVector{};
        const AlphaTest alpha{alphaFunction,alphaFunction==8u?0.0f:float((unsigned(a[98])<<8)|a[99])/255.0f,
            unsigned(eye!=0)|(ray[0]!=0?2u:0u),eye?eye:1.0f,ray};
        boundEyeProjection_=eye;
        static_assert(sizeof(alpha)==sizeof(uploadedAlpha_));
        unsigned fragBlocks=frag->fragmentConstantBlocks;
        if(useRing) {
            if(!useOpaque) {
                if(!pixelConstantsUploaded_ || !psAlphaSlice_.valid(constantRing_.generation()) ||
                   !equalBytes32(uploadedAlpha_.data(),&alpha)) {
                    psAlphaSlice_=constantRing_.write(&alpha,sizeof(alpha));
                    ++worldConstantUpdates;
                    std::memcpy(uploadedAlpha_.data(),&alpha,sizeof(alpha));
                    psAlphaBound_=false;
                }
            }
            const auto materialColor=(bloom_ && (fragFeatures&kFeatDarknessArm))?
                darknessArmBloomColor(draw,bloom_):draw.fragmentConstants[0];
            const auto& fragmentConstants=draw.fragmentConstants;
            if(fragBlocks>0) {
                const size_t copyCount=(std::min)(size_t(fragBlocks)*16u,fragmentConstants.size());
                bool dirtyFrag=!pixelConstantsUploaded_ || fragBlocks>uploadedFragmentBlocks_ ||
                    !psFragmentSlice_.valid(constantRing_.generation()) ||
                    !equalBytes16(&uploadedFragment_[0],&materialColor);
                if(!dirtyFrag && copyCount>1u) {
                    if(!hasAtlasMax || copyCount<=4u) {
                        dirtyFrag=!equalVectorsSimd(uploadedFragment_.data()+1,fragmentConstants.data()+1,unsigned(copyCount-1u));
                    } else {
                        dirtyFrag=!equalVectorsSimd(uploadedFragment_.data()+1,fragmentConstants.data()+1,3u) ||
                                  !equalBytes16(&uploadedFragment_[4],&atlasMax) ||
                                  (copyCount>5u && !equalVectorsSimd(uploadedFragment_.data()+5,fragmentConstants.data()+5,unsigned(copyCount-5u)));
                    }
                }
                if(dirtyFrag) {
                    std::copy_n(fragmentConstants.begin(),copyCount,uploadedFragment_.begin());
                    if(size_t(fragBlocks)*16u>copyCount)
                        std::fill(uploadedFragment_.begin()+copyCount,uploadedFragment_.begin()+size_t(fragBlocks)*16u,Native::EngineVector{});
                    uploadedFragment_[0]=materialColor;
                    if(hasAtlasMax && copyCount>4u)uploadedFragment_[4]=atlasMax;
                    uploadedFragmentBlocks_=fragBlocks;
                    psFragmentSlice_=constantRing_.write(uploadedFragment_.data(),fragBlocks*256u);
                    ++worldConstantUpdates;
                    psFragmentBound_=false;
                }
            }
            if(!useFastUnit) {
                if(!anyNonZeroExponent) {
                    if(!psUnitScalesSlice_.valid(constantRing_.generation())) {
                        psUnitScalesSlice_=constantRing_.write(kUnitScales.data(),sizeof(kUnitScales));
                        ++worldConstantUpdates;
                        uploadedScales_=kUnitScales;
                    }
                    if(!psScalesIsUnit_ || !psScalesSlice_.valid(constantRing_.generation()) ||
                       psScalesSlice_.firstConstant!=psUnitScalesSlice_.firstConstant) {
                        psScalesSlice_=psUnitScalesSlice_;
                        psScalesIsUnit_=true;
                        psScalesBound_=false;
                    }
                } else if(!pixelConstantsUploaded_ || !psScalesSlice_.valid(constantRing_.generation()) ||
                          psScalesIsUnit_ ||
                          std::memcmp(uploadedScales_.data(),scales.data(),sizeof(scales))) {
                    psScalesSlice_=constantRing_.write(scales.data(),sizeof(scales));
                    ++worldConstantUpdates;
                    uploadedScales_=scales;
                    psScalesIsUnit_=false;
                    psScalesBound_=false;
                }
            }
            if(constantRing_.generation()!=ringGenStart) {
                // Rare wrap (once per ~16 MiB): refresh any slice checked before DISCARD.
                const uint64_t gen=constantRing_.generation();
                if(!vsBindSlice.valid(gen)) {
                    shaderPtr->bind(context_.Get(),draw.constants,{},&geomPtr->metadata.indexBounds,
                                    true,&constantRing_,&vsBindSlice);
                }
                if(!vsViewportSlice_.valid(gen)) {
                    vsViewportSlice_=constantRing_.write(viewportValues.data(),sizeof(uploadedViewport_));
                    ++worldConstantUpdates;
                    vsViewportBound_=false;
                    needVsViewportBind=true;
                }
                if(!useOpaque && !psAlphaSlice_.valid(gen)) {
                    psAlphaSlice_=constantRing_.write(&alpha,sizeof(alpha));
                    ++worldConstantUpdates;
                    psAlphaBound_=false;
                }
                if(fragBlocks>0 && !psFragmentSlice_.valid(gen)) {
                    psFragmentSlice_=constantRing_.write(uploadedFragment_.data(),fragBlocks*256u);
                    ++worldConstantUpdates;
                    psFragmentBound_=false;
                }
                if(!useFastUnit && !psScalesSlice_.valid(gen)) {
                    if(!anyNonZeroExponent) {
                        if(!psUnitScalesSlice_.valid(gen)) {
                            psUnitScalesSlice_=constantRing_.write(kUnitScales.data(),sizeof(kUnitScales));
                            ++worldConstantUpdates;
                        }
                        psScalesSlice_=psUnitScalesSlice_;
                        psScalesIsUnit_=true;
                    } else {
                        psScalesSlice_=constantRing_.write(scales.data(),sizeof(scales));
                        ++worldConstantUpdates;
                        psScalesIsUnit_=false;
                    }
                    psScalesBound_=false;
                }
            }
            ringBatch.finish();
            if(vsBindSlice.numConstants!=0)constantRing_.bindVS(0,vsBindSlice);
            if(needVsViewportBind || !vsViewportBound_) {
                constantRing_.bindVS(2,vsViewportSlice_);vsViewportBound_=true;
            }
            const bool want0=(fragBlocks>0) && !psFragmentBound_;
            const bool want1=!useFastUnit && !psScalesBound_;
            const bool want2=!useOpaque && !psAlphaBound_;
            if(want0 || want1 || want2) {
                const UINT firstC[3]{psFragmentSlice_.firstConstant,psScalesSlice_.firstConstant,psAlphaSlice_.firstConstant};
                const UINT numC[3]{psFragmentSlice_.numConstants,psScalesSlice_.numConstants,psAlphaSlice_.numConstants};
                const bool slotValid[3]{
                    fragBlocks>0 && psFragmentSlice_.valid(constantRing_.generation()),
                    !useFastUnit && psScalesSlice_.valid(constantRing_.generation()),
                    !useOpaque && psAlphaSlice_.valid(constantRing_.generation())
                };
                const unsigned first=want0?0u:(want1?1u:2u);
                const unsigned last=want2?2u:(want1?1u:0u);
                bool contiguous=true;
                for(unsigned s=first;s<=last;++s)contiguous&=slotValid[s];
                if(contiguous) {
                    constantRing_.bindPSRange(first,last-first+1u,firstC+first,numC+first);
                    for(unsigned s=first;s<=last;++s) {
                        if(s==0)psFragmentBound_=true;else if(s==1)psScalesBound_=true;else psAlphaBound_=true;
                    }
                } else {
                    if(want0) {constantRing_.bindPS(0,psFragmentSlice_);psFragmentBound_=true;}
                    if(want1) {constantRing_.bindPS(1,psScalesSlice_);psScalesBound_=true;}
                    if(want2) {constantRing_.bindPS(2,psAlphaSlice_);psAlphaBound_=true;}
                }
            }
        } else {
            if(!pixelConstantsUploaded_ || !equalBytes32(uploadedAlpha_.data(),&alpha)) {
                updateConstants(context_.Get(),alphaTestConstants_.Get(),&alpha,sizeof(alpha));
                std::memcpy(uploadedAlpha_.data(),&alpha,sizeof(alpha));
            }
            const auto materialColor=(bloom_ && (fragFeatures&kFeatDarknessArm))?
                darknessArmBloomColor(draw,bloom_):draw.fragmentConstants[0];
            const auto& fragmentConstants=draw.fragmentConstants;
            bool dirtyNonRing=!pixelConstantsUploaded_ || !equalBytes16(&uploadedFragment_[0],&materialColor);
            if(!dirtyNonRing) {
                if(!hasAtlasMax) {
                    dirtyNonRing=!equalVectorsSimd(uploadedFragment_.data()+1,fragmentConstants.data()+1,255u);
                } else {
                    dirtyNonRing=!equalVectorsSimd(uploadedFragment_.data()+1,fragmentConstants.data()+1,3u) ||
                                 !equalBytes16(&uploadedFragment_[4],&atlasMax) ||
                                 !equalVectorsSimd(uploadedFragment_.data()+5,fragmentConstants.data()+5,251u);
                }
            }
            if(dirtyNonRing) {
                std::copy(fragmentConstants.begin(),fragmentConstants.end(),uploadedFragment_.begin());
                uploadedFragment_[0]=materialColor;
                if(hasAtlasMax)uploadedFragment_[4]=atlasMax;
                updateConstants(context_.Get(),fragmentConstants_.Get(),uploadedFragment_.data(),sizeof(uploadedFragment_));
            }
            if(!anyNonZeroExponent)scales=kUnitScales;
            if(!pixelConstantsUploaded_ || std::memcmp(uploadedScales_.data(),scales.data(),sizeof(scales))) {
                updateConstants(context_.Get(),textureScales_.Get(),scales.data(),sizeof(scales));
                uploadedScales_=scales;
            }
        }
        if(!pixelConstantsUploaded_ || !equalBytes16(uploadedColorLookup_.data(),&colorLookup)) {
            updateConstants(context_.Get(),colorLookupConstants_.Get(),&colorLookup,sizeof(colorLookup));
            std::memcpy(uploadedColorLookup_.data(),&colorLookup,sizeof(colorLookup));
        }
        if(!pixelConstantsUploaded_ || !equalBytes16(uploadedBloom_.data(),&bloomControl)) {
            updateConstants(context_.Get(),bloomConstants_.Get(),&bloomControl,sizeof(bloomControl));
            std::memcpy(uploadedBloom_.data(),&bloomControl,sizeof(bloomControl));
        }
        if(!pixelConstantsUploaded_ || !equalBytes16(uploadedShadow_.data(),&shadowControl)) {
            updateConstants(context_.Get(),shadowConstants_.Get(),&shadowControl,sizeof(shadowControl));
            std::memcpy(uploadedShadow_.data(),&shadowControl,sizeof(shadowControl));
        }
        pixelConstantsUploaded_=true;
        if(!pixelBuffersBound_) {
            if(useRing) {
                ID3D11Buffer* tailBuffers[]{colorLookupConstants_.Get(),bloomConstants_.Get(),shadowConstants_.Get()};
                context_->PSSetConstantBuffers(3,3,tailBuffers);
            } else {
                ID3D11Buffer* buffers[]{fragmentConstants_.Get(),textureScales_.Get(),alphaTestConstants_.Get(),colorLookupConstants_.Get(),bloomConstants_.Get(),shadowConstants_.Get()};
                context_->PSSetConstantBuffers(0,6,buffers);
            }
            pixelBuffersBound_=true;
        }
        if(!bindingsValid_) {
            context_->PSSetShaderResources(0,16,views.data());boundViews_=views;
            context_->PSSetSamplers(0,16,samplers.data());boundSamplers_=samplers;
        } else {
            uint16_t dirtySrv=0,dirtySmp=0;
            for(unsigned texMask=frag->textures;texMask;texMask&=texMask-1) {
                const unsigned i=unsigned(std::countr_zero(texMask));
                if(boundViews_[i]!=views[i]) {boundViews_[i]=views[i];dirtySrv|=uint16_t(1u<<i);}
                if(boundSamplers_[i]!=samplers[i]) {boundSamplers_[i]=samplers[i];dirtySmp|=uint16_t(1u<<i);}
            }
            auto flushDirtySlotRuns=[](uint16_t mask,auto&& emit) {
                while(mask) {
                    const unsigned start=unsigned(std::countr_zero(mask));
                    unsigned end=start;
                    while(end<15u) {
                        const uint32_t rest=uint32_t(mask)>>(end+1u);
                        if(!rest)break;
                        const unsigned gap=unsigned(std::countr_zero(rest));
                        if(gap>=4u)break;
                        end+=1u+gap;
                    }
                    const uint32_t keep=(end<15u)?(~((1u<<(end+1u))-1u)):0u;
                    mask=uint16_t(mask&keep);
                    emit(start,end-start+1u);
                }
            };
            flushDirtySlotRuns(dirtySrv,[&](unsigned first,unsigned count) {
                context_->PSSetShaderResources(first,count,boundViews_.data()+first);
            });
            flushDirtySlotRuns(dirtySmp,[&](unsigned first,unsigned count) {
                context_->PSSetSamplers(first,count,boundSamplers_.data()+first);
            });
        }
    } else {
        if(useRing) {
            if(constantRing_.generation()!=ringGenStart) {
                const uint64_t gen=constantRing_.generation();
                if(!vsBindSlice.valid(gen)) {
                    shaderPtr->bind(context_.Get(),draw.constants,{},&geomPtr->metadata.indexBounds,
                                    true,&constantRing_,&vsBindSlice);
                }
                if(!vsViewportSlice_.valid(gen)) {
                    vsViewportSlice_=constantRing_.write(viewportValues.data(),sizeof(uploadedViewport_));
                    ++worldConstantUpdates;
                    vsViewportBound_=false;
                    needVsViewportBind=true;
                }
            }
            ringBatch.finish();
            if(vsBindSlice.numConstants!=0)constantRing_.bindVS(0,vsBindSlice);
            if(needVsViewportBind || !vsViewportBound_) {constantRing_.bindVS(2,vsViewportSlice_);vsViewportBound_=true;}
        }
    }
    // Opt-in, bounded inspection of the actual context bindings. Captured
    // guest samplers alone cannot establish which filtering reached a draw.
    static const bool anisotropyProbe=std::getenv("DARK_AF_PROBE")!=nullptr;
    if(anisotropyProbe && captureFrame_ && surfaceFiltering && smokeOrdinal<1024) {
        for(unsigned slot=0;slot<16;++slot)if(captureTextureMask&(1u<<slot)) {
            Ptr<ID3D11SamplerState> actualSampler;
            context_->PSGetSamplers(slot,1,actualSampler.GetAddressOf());
            Ptr<ID3D11ShaderResourceView> actualView;
            context_->PSGetShaderResources(slot,1,actualView.GetAddressOf());
            if(!actualSampler || !actualView)continue;
            D3D11_SAMPLER_DESC samplerDesc{};actualSampler->GetDesc(&samplerDesc);
            D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};actualView->GetDesc(&viewDesc);
            Ptr<ID3D11Resource> resource;actualView->GetResource(&resource);
            Ptr<ID3D11Texture2D> texture;resource.As(&texture);
            if(!texture)continue;
            D3D11_TEXTURE2D_DESC textureDesc{};texture->GetDesc(&textureDesc);
            std::fprintf(stderr,"[AnisotropyProbe] inspection=%u draw=%u program=%s slot=%u id=%u selected=%u guest=%u filter=%u actual=%u lod=%g,%g bias=%g size=%ux%u levels=%u viewDim=%u firstMip=%u viewMips=%u resolved=%u\n",
                inspection_,smokeOrdinal,effectiveName,slot,draw.textureIds[slot],anisotropy,
                unsigned(draw.samplers[slot].anisotropy),unsigned(samplerDesc.Filter),samplerDesc.MaxAnisotropy,
                double(samplerDesc.MinLOD),double(samplerDesc.MaxLOD),double(samplerDesc.MipLODBias),
                textureDesc.Width,textureDesc.Height,textureDesc.MipLevels,unsigned(viewDesc.ViewDimension),
                viewDesc.ViewDimension==D3D11_SRV_DIMENSION_TEXTURE2D?viewDesc.Texture2D.MostDetailedMip:0,
                viewDesc.ViewDimension==D3D11_SRV_DIMENSION_TEXTURE2D?viewDesc.Texture2D.MipLevels:0,
                unsigned((captureResolvedMask&(1u<<slot))!=0));
        }
    }
    static const bool fogVerifyMode=[]{const char* value=std::getenv("DARK_SCREEN_FOG_VERIFY");return value && *value=='1';}();
    const bool fogVerify=(draw.screenFog&4)!=0 && !fogVerifyReplay_;
    static constexpr std::array<Native::EngineVector,1> identityQuad{Native::EngineVector{1,0,0,0}};
    const bool canDefer=deferOut!=nullptr && repeatShortPath==1 && !draw.screenFog && !fogVerify && !fogVerifyOpen_ &&
        !fogVerifyMode && !promptSlots && !diagnostics_ && !inspectFrame_ && !captureFrame_ &&
        !(fragFeatures&kFeatEyeGlow) && (count%3u)==0 &&
        !((fragFeatures&kFeatGaussClamped) && (draw.viewport[2]%8 || draw.viewport[3]%8)) &&
        !std::memcmp(&viewportValues[1],identityQuad.data(),sizeof(identityQuad)) &&
        (!hasColor || !colorWriteMask || (blurRectEmpty(colorSurface->logicalBlurRegion) &&
         !((fragFeatures&kFeatGaussClamped) && bloomControl.snap)));
    if(!bindingsValid_) {
        context_->GSSetShader(nullptr,nullptr,0);context_->HSSetShader(nullptr,nullptr,0);context_->DSSetShader(nullptr,nullptr,0);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    }
    ID3D11Buffer* vb=geomPtr->rawBuffer;UINT offset=geomPtr->vbOffset;
    auto* ib=idxPtr->rawBuffer;UINT ibOffset=idxPtr->ibOffset;
    if(!canDefer) {
        bindWorldVertices(vb,offset);
        if(!bindingsValid_ || boundIB_!=ib || boundIBOffset_!=ibOffset || boundIBFormat_!=DXGI_FORMAT_R16_UINT) {
            context_->IASetIndexBuffer(ib,DXGI_FORMAT_R16_UINT,ibOffset);
            boundIB_=ib;boundIBOffset_=ibOffset;boundIBFormat_=DXGI_FORMAT_R16_UINT;
        }
    }
    // Task-54 bounded smoke evidence. Explicit-inspection only: the
    // inspectFrame_ gate skips all hashing/allocation/logging on normal
    // runs. Separated from acceptance: every rejection above already
    // returned, so only accepted blended draws of the two candidate smoke
    // programs are described, and nothing below mutates renderer state.
    if(inspectFrame_ && inspection_<=16 &&
        (draw.fragmentName=="XRUtil_RenderSurface" || draw.fragmentName=="XRShader_FP20_NDSEATP") &&
        (flags&8)) {
        if(smokeRecords_<128) {
            smokeEvidence(draw,flags,smokeOrdinal);
            ++smokeRecords_;
        } else if(!smokeTruncated_) {
            smokeTruncated_=true;
            std::fprintf(stderr,"[SmokeEvidenceTruncated] inspection=%u frame=%llu records=128\n",
                inspection_,presentCount_);
        }
    }
    timing(profileStates_);
    Native::setRenderSamplePhase(Native::RenderSamplePhase::submit);
    const unsigned material=unsigned(draw.material);const auto ordinal=++drawOrdinals_[material];
    const bool inspectLighting=diagnostics_ && draw.material==Native::WorldMaterial::ndsp && (ordinal==64 || ordinal==512);
    const auto beforeLighting=inspectLighting?readSurface(draw,0):std::vector<uint8_t>{};
    const bool measure=diagnostics_ && !queryPending_[material] && (ordinal==1 || ordinal==64 || ordinal==512 || ordinal==1024);
    if (measure) {
        D3D11_QUERY_DESC desc{D3D11_QUERY_PIPELINE_STATISTICS,0};
        if (!queries_[material]) check(device_->CreateQuery(&desc,&queries_[material]),"world pipeline query");
    }
    const bool captureProjector=captureFrame_ && draw.fragmentName=="XREngine_ShadowProj";
    unsigned shadowPass=0;
    if(captureProjector) {
        shadowPass=captureShadowPasses_++;
        captureShadow(draw,command,smokeOrdinal,shadowPass,false,views);
    }
    const bool captureReflection=captureFrame_ && reflectionProbe_ && captureReflectionPasses_<4 &&
        (draw.fragmentName=="VBOp_FP20_Water" || draw.fragmentName=="VBOp_FP20_Water2");
    const unsigned reflectionPass=captureReflection?captureReflectionPasses_++:0;
    if(captureReflection)captureReflectionDraw(draw,command,smokeOrdinal,reflectionPass,false);
    if(otherWorldPass)captureOtherWorldDraw(draw,command,smokeOrdinal,otherWorldPass,false);
    // One final-composite readback per explicit inspected frame. Ordinary
    // rendering never queries or copies these resources. All texture bytes
    // share the existing 128 MiB cap and the native two-frame limit.
    const bool captureFinal=captureFrame_ && !captureFinalComposite_ && draw.fragmentName=="XREngine_Final5";
    if(captureFinal) {
        captureFinalComposite_=true;
        captureFinalCompositeDraw(draw,command,smokeOrdinal,false);
    }
    // MSAA diagnostic readbacks may draw depth/stencil transfer helpers. Only
    // the native geometry belongs in this material's pipeline statistics.
    if(measure)context_->Begin(queries_[material].Get());
    // Screen-space depth fog: this draw stands for its whole run. If the pass
    // cannot be set up, its own geometry is still drawn as captured.
    if(fogVerifyMode && !fogVerifyReplay_) {
        const bool fogDraw=color && draw.fragmentName=="XREngine_DepthFog";
        if(fogDraw && !fogVerifyOpen_)beginFogVerify(draw);
        fogVerifyOpen_=fogDraw;
        if(fogDraw && fogVerifySampled_ && draw.fogVerifyStay && !(draw.screenFog&4) && fogVerifyStay_.size()<4096)fogVerifyStay_.push_back(draw);
    }
    const GpuPassBucket drawBucket=(draw.material==Native::WorldMaterial::depth || colorWriteMask==0)
        ?GpuPassBucket::DepthPrepass:(fragFound?frag->bucket:GpuPassBucket::OtherWorld);
    lastDrawBucket_=drawBucket;
    if(gpuPassProfiler_.active() && drawBucket==GpuPassBucket::DepthPrepass) {
        if(draw.material==Native::WorldMaterial::depth) {
            if(fragFound)++depthPrepassProfile_.depthMatWithFrag;
            else ++depthPrepassProfile_.depthMatNoFrag;
        } else {
            if(!fragFound)++depthPrepassProfile_.colorMask0NoFrag;
            else if(alphaFunction==8u && !stateMemo_.blend.AlphaToCoverageEnable && !draw.screenFog && !frag->hasShaderDiscard) {
                ++depthPrepassProfile_.colorMask0FragOpaque;
                ++colorMask0FragNames_[draw.fragmentName];
            } else {
                ++depthPrepassProfile_.colorMask0FragAlphaOrClip;
            }
            if(ds.StencilEnable)++depthPrepassProfile_.colorMask0Stencil;
            if(activeHistogram_.source && activeHistogram_.query)++depthPrepassProfile_.colorMask0Hist;
        }
    }
    bool screenFog=draw.screenFog && !fogVerify && drawScreenFog(draw,fragmentFlags,ds,a[124],raster,color,false);
    if(!screenFog && !canDefer) {
        if(gpuPassProfiler_.sampling()) {
            gpuPassProfiler_.enterBucket(drawBucket,1);
            if(drawBucket==GpuPassBucket::OtherWorld)gpuPassProfiler_.noteOtherWorld(effectiveView,1);
        }
        context_->DrawIndexed(count,idxPtr->baseIndex+g.firstIndex,geomPtr->baseVertex);
    }
    if(fogVerify) {
        if(fogVerifySampled_ && color) {
            finishFogVerify(draw,fragmentFlags,ds,a[124],raster,color);
            screenFog=true; // Bindings are stale either way.
        }
        fogVerifyOpen_=false;
    }
    if(measure) {context_->End(queries_[material].Get());queryPending_[material]=true;queryOrdinals_[material]=ordinal;}
    if(hasColor) {
        auto& output=*colorSurface;output.resolveDirty=bool(output.multisample);
        if(colorWriteMask || screenFog) {
            output.cleanColor=false;
            if(motionMapSkipped_ && colorKey==motionMapColorKey_)motionMapSkipped_=false;
        }
        if(colorWriteMask &&
           (!blurRectEmpty(output.logicalBlurRegion) || ((fragFeatures&kFeatGaussClamped) && bloomControl.snap))) {
            // Prompt replacement can enlarge the rasterized quad. Its original
            // geometry bounds are no longer a conservative write footprint.
            const auto* quad=viewportValues[1][3]!=0?nullptr:checkedPostQuad();
            BlurRect written=quad?quad->rectangle:BlurRect{draw.viewport[0],draw.viewport[1],
                draw.viewport[0]+draw.viewport[2],draw.viewport[1]+draw.viewport[3]};
            if(flags&0x20)written=blurRectIntersection(written,
                {leftTop&65535,leftTop>>16,rightBottom&65535,rightBottom>>16});
            invalidateBlurRect(output.logicalBlurRegion,written);
            // Repeated logical cells require full color writes, an affine flat
            // quad and no conditional coverage, blending, bias or user clipping.
            if(quad && (fragFeatures&kFeatGaussClamped) && bloomControl.snap &&
               !(flags&(1u|6u|8u|0x800u|0x4000u|0x40000u)) && a[97]==8 &&
               colorWriteMask==15 && !blurRectEmpty(written))
                output.logicalBlurRegion=written;
        }
    }
    if(depth) {
        auto& output=*depthSurface;
        const bool wroteDepth=ds.DepthWriteMask!=D3D11_DEPTH_WRITE_MASK_ZERO;
        const bool wroteStencil=(ds.StencilEnable && ds.StencilWriteMask!=0) || screenFog;
        if(wroteDepth)output.cleanDepth=false;
        if(wroteStencil)output.cleanStencil=false;
        output.resolveDirty|=bool(output.multisample) && wroteDepth;
        output.stencilDirty|=bool(output.multisample) && wroteStencil;
    }
    if(otherWorldPass)captureOtherWorldDraw(draw,command,smokeOrdinal,otherWorldPass,true);
    if(captureFinal)captureFinalCompositeDraw(draw,command,smokeOrdinal,true);
    if(captureReflection)captureReflectionDraw(draw,command,smokeOrdinal,reflectionPass,true);
    if(captureProjector && shadowPass<8)captureShadow(draw,command,smokeOrdinal,shadowPass,true,views);
    if(captureFrame_)Native::traceWorldDrawResult(inspection_,command,smokeOrdinal,0,fragmentFlags,captureTextureMask,captureResolvedMask);
    bindingsValid_=!screenFog;
    if (inspectLighting) {
        const auto after=readSurface(draw,0);size_t changed=0,nonfinite=0;
        if (after.size()==beforeLighting.size()) for(size_t i=0;i+8<=after.size();i+=8) {
            if (std::memcmp(beforeLighting.data()+i,after.data()+i,6)) ++changed;
            for(unsigned channel=0;channel<3;++channel) {
                uint16_t half;std::memcpy(&half,after.data()+i+channel*2,2);
                if ((half&0x7C00)==0x7C00) ++nonfinite;
            }
        }
        std::fprintf(stderr,"[EngineWorldPixels] litDraw=%llu changedRgbPixels=%zu nonfiniteRgbChannels=%zu surface=%08X\n",
            ordinal,changed,nonfinite,draw.targets[0]);
    }
    bool inspectProgram=diagnostics_ && presentCount_==60;
    if(!inspectProgram && inspectFrame_ && inspectedPrograms_.size()<64) {
        const auto inspectionKey=draw.fragmentName+":"+std::to_string(draw.fragmentFlags)+":"+std::to_string(draw.targets[0]);
        inspectProgram=inspectedPrograms_.insert(inspectionKey).second;
    }
    if(inspectProgram && hasColor) {
        const auto pixels=readSurface(draw,0);size_t nonzero=0,nonfinite=0;double sum[3]{};float maximum[3]{};
        auto halfFloat=[](uint16_t h){const unsigned e=(h>>10)&31,m=h&1023;return std::ldexp(float(e?1024+m:m),int(e?e:1)-25)*(h&0x8000?-1:1);};
        for(size_t p=0;p+8<=pixels.size();p+=8) {
            uint16_t rgba[4]{};std::memcpy(rgba,pixels.data()+p,8);if(rgba[0] || rgba[1] || rgba[2])++nonzero;
            for(unsigned c=0;c<3;++c){if((rgba[c]&0x7c00)==0x7c00){++nonfinite;continue;}
                const auto value=halfFloat(rgba[c]);sum[c]+=value;maximum[c]=(std::max)(maximum[c],value);}
        }
        std::fprintf(stderr,"[EngineWorldPassPixels] inspection=%u frame=%llu program=%s flags=%u target=%08X nonzero=%zu nonfinite=%zu mean=%g,%g,%g max=%g,%g,%g constant0=%g,%g,%g,%g\n",
            inspection_,presentCount_,draw.fragmentName.c_str(),draw.fragmentFlags,draw.targets[0],nonzero,nonfinite,sum[0]/(pixels.size()/8),sum[1]/(pixels.size()/8),sum[2]/(pixels.size()/8),maximum[0],maximum[1],maximum[2],
            draw.fragmentConstants[0][0],draw.fragmentConstants[0][1],draw.fragmentConstants[0][2],draw.fragmentConstants[0][3]);
    }
    // Next: a repeat of this WorldDraw needs only its geometry, unless this
    // draw depended on its geometry beyond the buffers (prompt quad, blur
    // footprint) or left bindings stale (fog).
    // A later element may be a quad even when this anchor was a triangle.
    // Substituted prompts must prepare their own geometry-dependent transform.
    if(repeatShortPath && bindingsValid_ && !promptSlots && !screenFog && !fogVerify && !fogVerifyOpen_ && !measure && !inspectLighting &&
       // An unmatched anchor may be followed by an atlas quad, or vice versa.
       // Reclassify both directions, including scale1 where bloomSnap is off.
       !((fragFeatures&kFeatGaussClamped) && (draw.viewport[2]%8 || draw.viewport[3]%8)) &&
       !inspectFrame_ && !captureFrame_ && equalBytes16(&viewportValues[1],identityQuad.data()) &&
       (!hasColor || !colorWriteMask || (blurRectEmpty(colorSurface->logicalBlurRegion) &&
        !((fragFeatures&kFeatGaussClamped) && bloomControl.snap)))) {
        shortPathDraw_=&draw;shortPathFormats_=g.vertices->formats;
        shortPathBucket_=drawBucket;
        shortPathEyeGlow_=(fragFeatures&kFeatEyeGlow)!=0;
    }
    if(canDefer) {
        const bool isStatic=geomPtr->ringGeneration==0 && idxPtr->ringGeneration==0 &&
            (g.vertices->address || g.vertices->id) && (g.indices->address || g.indices->id);
        *deferOut={true,isStatic,vb,offset,geomPtr->baseVertex,ib,ibOffset,
                   idxPtr->baseIndex+g.firstIndex,count,g.indices->indices.data()+g.firstIndex};
    }
    timing(profileSubmit_);++profileDraws_;++workTotals_.draws;
    Native::recordWorldSubmission(draw.material);return true;
}
void WorldRendererD3D11::resetRunBatchCache() noexcept {
    if(batchIbArena_.owns(boundIB_)) {
        boundIB_=nullptr;boundIBOffset_=0;boundIBFormat_=DXGI_FORMAT_UNKNOWN;
    }
    batchIbArena_.clear();
    std::fill(runCacheBuckets_.begin(),runCacheBuckets_.end(),RunCacheBucket{});
    runKeyPool_.clear();
    runCallPool_.clear();
    runCacheEvictionGen_=staticEvictionGen_;
    batchIbArenaFullMisses_=0;
    ++runCacheResets_;
}
bool WorldRendererD3D11::drawWorldRun(const Native::WorldDraw& draw,const Native::WorldGeometry* anchorRepeat,
                                      const SimpleMesh* repeats,size_t repeatCount,bool anchorContinues) {
    auto logReject=[&](const Native::WorldDraw& d) {
        static unsigned failures=0;
        if(failures++<20)
            std::fprintf(stderr,"[EngineWorldDrawRejected] material=%u program=%s flags=%u\n",
                unsigned(d.material),d.fragmentName.c_str(),d.fragmentFlags);
    };
    if(!repeatBatchDraw || repeatShortPath!=1 || inspectFrame_ || captureFrame_ || diagnostics_ || !repeatCount) {
        bool lastOk=this->draw(draw,anchorRepeat,anchorContinues);
        if(!lastOk)logReject(draw);
        for(size_t r=0;r<repeatCount;++r) {
            const bool ok=this->draw(draw,&repeats[r].repeat,lastOk);
            if(!ok)logReject(draw);
            lastOk=ok;
        }
        return lastOk;
    }
    if(runCacheEvictionGen_!=staticEvictionGen_)resetRunBatchCache();
    DeferredDraw anchor{};
    bool lastOk=anchorContinues?drawImpl(draw,anchorRepeat,true,nullptr):drawImpl(draw,anchorRepeat,false,&anchor);
    if(!lastOk)logReject(draw);
    const unsigned material=unsigned(draw.material);
    const Native::WorldGeometry& anchorG=anchorRepeat?*anchorRepeat:draw.geometry;
    bool cacheEligible=runBatchCacheEnabled && !anchorContinues && lastOk && anchor.deferred && anchor.isStatic &&
        shortPathDraw_==&draw && bindingsValid_ && !shortPathEyeGlow_ && !draw.options.weights &&
        repeatCount<=512u && geometryBytes_<=192u*1024u*1024u && indexBytes_<=48u*1024u*1024u &&
        anchorG.vertices && anchorG.indices && !runCacheBuckets_.empty();
    uint64_t runHash=0;
    size_t cacheBucket=0;
    RunCacheSlot* promoteSlot=nullptr;
    const uint32_t curEvictionGen=uint32_t(staticEvictionGen_);
    if(cacheEligible) {
        auto mix64=[](uint64_t x) noexcept -> uint64_t {
            x^=x>>30;x*=0xBF58476D1CE4E5B9ull;x^=x>>27;x*=0x94D049BB133111EBull;x^=x>>31;
            return x;
        };
        uint64_t fmt0=0,fmt1=0;
        std::memcpy(&fmt0,shortPathFormats_.data(),8);
        std::memcpy(&fmt1,shortPathFormats_.data()+8,8);
        uint64_t h=mix64(uint64_t(repeatCount)^fmt0^(fmt1*0x9E3779B97F4A7C15ull));
        auto foldGeom=[&](const Native::WorldGeometry& g) noexcept {
            h^=mix64(reinterpret_cast<uintptr_t>(g.vertices.get()));
            h=mix64(h+reinterpret_cast<uintptr_t>(g.indices.get()));
            h^=mix64((uint64_t(g.firstIndex)<<32)|uint64_t(g.indexCount));
        };
        foldGeom(anchorG);
        for(size_t r=0;r<repeatCount;++r) {
            if(r+2<repeatCount)
                _mm_prefetch(reinterpret_cast<const char*>(&repeats[r+2]),_MM_HINT_T0);
            const auto& g=repeats[r].repeat;
            if(!g.vertices || !g.indices) {cacheEligible=false;break;}
            foldGeom(g);
        }
        if(cacheEligible) {
            runHash=h;
            cacheBucket=size_t(h)&(kRunCacheBuckets-1u);
            auto& bucket=runCacheBuckets_[cacheBucket];
            for(unsigned w=0;w<2u;++w) {
                auto& s=bucket.ways[w];
                if(s.state==2 && s.hash==h && s.evictionGen==curEvictionGen &&
                   s.repeatCount==uint16_t(repeatCount)) {
                    const RunKeyItem* keys=runKeyPool_.data()+s.keyBegin;
                    bool keysMatch=equalBytes16(&keys[0],shortPathFormats_.data()) &&
                        keys[1].vertices==anchorG.vertices.get() &&
                        keys[1].indices==anchorG.indices.get() &&
                        keys[1].firstIndex==anchorG.firstIndex &&
                        keys[1].indexCount==anchorG.indexCount;
                    if(keysMatch) {
                        for(size_t r=0;r<repeatCount;++r) {
                            const auto& g=repeats[r].repeat;
                            const auto& k=keys[2u+r];
                            if(k.vertices!=g.vertices.get() || k.indices!=g.indices.get() ||
                               k.firstIndex!=g.firstIndex || k.indexCount!=g.indexCount) {
                                keysMatch=false;break;
                            }
                        }
                    }
                    if(keysMatch) {
                        Native::setRenderSamplePhase(Native::RenderSamplePhase::submit);
                        if(gpuPassProfiler_.sampling()) {
                            gpuPassProfiler_.enterBucket(shortPathBucket_,uint32_t(repeatCount));
                            if(shortPathBucket_==GpuPassBucket::OtherWorld)
                                gpuPassProfiler_.noteOtherWorld(draw.fragmentName,uint32_t(repeatCount));
                        }
                        const uint32_t callEnd=s.callBegin+uint32_t(s.callCount);
                        for(uint32_t ci=s.callBegin;ci<callEnd;++ci) {
                            const auto& c=runCallPool_[ci];
                            bindWorldVertices(c.vb,c.vbOffset);
                            if(!bindingsValid_ || boundIB_!=c.ib || boundIBOffset_!=c.ibOffset || boundIBFormat_!=c.ibFormat) {
                                context_->IASetIndexBuffer(c.ib,c.ibFormat,c.ibOffset);
                                boundIB_=c.ib;boundIBOffset_=c.ibOffset;boundIBFormat_=c.ibFormat;
                            }
                            context_->DrawIndexed(c.indexCount,c.startIndex,c.baseVertex);
                            ++repeatBatchCalls_;
                            if(c.isContiguous)++repeatBatchContiguous_;
                            if(c.isRebased) {++repeatBatchRebased_;repeatBatchIndices_+=c.indexCount;}
                        }
                        drawOrdinals_[material]+=repeatCount;
                        profileDraws_+=repeatCount;
                        workTotals_.draws+=repeatCount;
                        shortPathDraws_+=repeatCount;
                        repeatBatchDraws_+=repeatCount;
                        ++runCacheHits_;
                        Native::recordWorldSubmissions(draw.material,repeatCount);
                        if((++repeatBatchRuns_&0x3FFFFu)==0x10000u)
                            std::fprintf(stderr,"[RepeatBatch] runs=%llu draws=%llu calls=%llu contiguous=%llu rebased=%llu rebasedIndices=%llu cacheHits=%llu promotes=%llu resets=%llu\n",
                                static_cast<unsigned long long>(repeatBatchRuns_),static_cast<unsigned long long>(repeatBatchDraws_),
                                static_cast<unsigned long long>(repeatBatchCalls_),static_cast<unsigned long long>(repeatBatchContiguous_),
                                static_cast<unsigned long long>(repeatBatchRebased_),static_cast<unsigned long long>(repeatBatchIndices_),
                                static_cast<unsigned long long>(runCacheHits_),static_cast<unsigned long long>(runCachePromotes_),
                                static_cast<unsigned long long>(runCacheResets_));
                        return true;
                    }
                }
            }
            for(unsigned w=0;w<2u;++w) {
                auto& s=bucket.ways[w];
                if(s.state==1 && s.hash==h && s.evictionGen==curEvictionGen &&
                   s.repeatCount==uint16_t(repeatCount)) {
                    promoteSlot=&s;
                    break;
                }
            }
        }
    }
    pendingBatch_.clear();
    pendingVB_=nullptr;pendingVBOffset_=0;pendingIndices_=0;pendingContiguous_=true;
    bool allStaticShort=cacheEligible;
    if(promoteSlot)runCallsScratch_.clear();
    size_t fallbackShortBatch=0;
    auto flushFallbackCounters=[&] {
        if(!fallbackShortBatch)return;
        drawOrdinals_[material]+=fallbackShortBatch;
        profileDraws_+=fallbackShortBatch;
        workTotals_.draws+=fallbackShortBatch;
        shortPathDraws_+=fallbackShortBatch;
        repeatBatchDraws_+=fallbackShortBatch;
        Native::recordWorldSubmissions(draw.material,fallbackShortBatch);
        fallbackShortBatch=0;
    };
    auto flushBatch=[&] {
        flushFallbackCounters();
        const size_t n=pendingBatch_.size();
        if(!n)return;
        Native::setRenderSamplePhase(Native::RenderSamplePhase::submit);
        if(gpuPassProfiler_.sampling()) {
            gpuPassProfiler_.enterBucket(lastDrawBucket_,uint32_t(n));
            if(lastDrawBucket_==GpuPassBucket::OtherWorld)
                gpuPassProfiler_.noteOtherWorld(draw.fragmentName,uint32_t(n));
        }
        ID3D11Buffer* vb=pendingVB_;
        UINT vbOffset=pendingVBOffset_;
        bindWorldVertices(vb,vbOffset);
        if(n==1 || pendingContiguous_) {
            ID3D11Buffer* ib=pendingBatch_[0].ib;
            const UINT ibOffset=pendingBatch_[0].ibOffset;
            if(!bindingsValid_ || boundIB_!=ib || boundIBOffset_!=ibOffset || boundIBFormat_!=DXGI_FORMAT_R16_UINT) {
                context_->IASetIndexBuffer(ib,DXGI_FORMAT_R16_UINT,ibOffset);
                boundIB_=ib;boundIBOffset_=ibOffset;boundIBFormat_=DXGI_FORMAT_R16_UINT;
            }
            context_->DrawIndexed(pendingIndices_,pendingBatch_[0].baseIndex,pendingBatch_[0].baseVertex);
            if(n>1)++repeatBatchContiguous_;
            if(promoteSlot && allStaticShort) {
                if(runCallsScratch_.size()<16u)
                    runCallsScratch_.push_back({vb,vbOffset,pendingBatch_[0].baseVertex,ib,ibOffset,
                        pendingBatch_[0].baseIndex,pendingIndices_,DXGI_FORMAT_R16_UINT,n>1,false});
                else allStaticShort=false;
            }
        } else {
            bool emittedToArena=false;
            if(promoteSlot && allStaticShort && batchIbArena_.enabled()) {
                if(runCallsScratch_.size()<16u && batchIbArena_.canAllocate(pendingIndices_*4u)) {
                    rebaseScratch_.resize(pendingIndices_);
                    uint32_t* dst=rebaseScratch_.data();
                    for(const auto& d:pendingBatch_) {
                        rebaseIndicesU16ToU32Simd(dst,d.srcIndices,d.count,uint32_t(d.baseVertex));
                        dst+=d.count;
                    }
                    const auto alloc=batchIbArena_.allocate(device_.Get(),context_.Get(),rebaseScratch_.data(),pendingIndices_*4u);
                    if(alloc.buffer) {
                        const UINT startIndex=alloc.byteOffset>>2;
                        if(!bindingsValid_ || boundIB_!=alloc.buffer || boundIBOffset_!=0 || boundIBFormat_!=DXGI_FORMAT_R32_UINT) {
                            context_->IASetIndexBuffer(alloc.buffer,DXGI_FORMAT_R32_UINT,0);
                            boundIB_=alloc.buffer;boundIBOffset_=0;boundIBFormat_=DXGI_FORMAT_R32_UINT;
                        }
                        context_->DrawIndexed(pendingIndices_,startIndex,0);
                        ++repeatBatchRebased_;
                        repeatBatchIndices_+=pendingIndices_;
                        runCallsScratch_.push_back({vb,vbOffset,0,alloc.buffer,0,startIndex,pendingIndices_,
                            DXGI_FORMAT_R32_UINT,false,true});
                        emittedToArena=true;
                    } else {
                        ++batchIbArenaFullMisses_;
                        allStaticShort=false;
                    }
                } else {
                    if(runCallsScratch_.size()<16u)++batchIbArenaFullMisses_;
                    allStaticShort=false;
                }
            }
            if(!emittedToArena && batchIbRing_.enabled()) {
                uint32_t startIndex=0;
                if(uint32_t* dst=batchIbRing_.map(pendingIndices_,startIndex)) {
                    for(const auto& d:pendingBatch_) {
                        rebaseIndicesU16ToU32Simd(dst,d.srcIndices,d.count,uint32_t(d.baseVertex));
                        dst+=d.count;
                    }
                    batchIbRing_.unmap();
                    ID3D11Buffer* ringBuf=batchIbRing_.buffer();
                    if(!bindingsValid_ || boundIB_!=ringBuf || boundIBOffset_!=0 || boundIBFormat_!=DXGI_FORMAT_R32_UINT) {
                        context_->IASetIndexBuffer(ringBuf,DXGI_FORMAT_R32_UINT,0);
                        boundIB_=ringBuf;boundIBOffset_=0;boundIBFormat_=DXGI_FORMAT_R32_UINT;
                    }
                    context_->DrawIndexed(pendingIndices_,startIndex,0);
                    ++repeatBatchRebased_;
                    repeatBatchIndices_+=pendingIndices_;
                } else {
                    for(const auto& d:pendingBatch_) {
                        if(!bindingsValid_ || boundIB_!=d.ib || boundIBOffset_!=d.ibOffset || boundIBFormat_!=DXGI_FORMAT_R16_UINT) {
                            context_->IASetIndexBuffer(d.ib,DXGI_FORMAT_R16_UINT,d.ibOffset);
                            boundIB_=d.ib;boundIBOffset_=d.ibOffset;boundIBFormat_=DXGI_FORMAT_R16_UINT;
                        }
                        context_->DrawIndexed(d.count,d.baseIndex,d.baseVertex);
                    }
                }
            } else if(!emittedToArena) {
                for(const auto& d:pendingBatch_) {
                    if(!bindingsValid_ || boundIB_!=d.ib || boundIBOffset_!=d.ibOffset || boundIBFormat_!=DXGI_FORMAT_R16_UINT) {
                        context_->IASetIndexBuffer(d.ib,DXGI_FORMAT_R16_UINT,d.ibOffset);
                        boundIB_=d.ib;boundIBOffset_=d.ibOffset;boundIBFormat_=DXGI_FORMAT_R16_UINT;
                    }
                    context_->DrawIndexed(d.count,d.baseIndex,d.baseVertex);
                }
            }
        }
        ++repeatBatchCalls_;
        pendingBatch_.clear();
        pendingVB_=nullptr;pendingVBOffset_=0;pendingIndices_=0;pendingContiguous_=true;
    };
    if(anchor.deferred) {
        pendingBatch_.push_back(anchor);
        pendingVB_=anchor.vb;pendingVBOffset_=anchor.vbOffset;
        pendingIndices_=anchor.count;pendingContiguous_=true;
    }
    uint64_t vbGen=vbRing_.generation(),ibGen=ibRing_.generation();
    const Native::StoredGeometry* prevVertKey=nullptr;
    Geometry* prevGeomVal=nullptr;
    const Native::StoredGeometry* prevIdxKey=nullptr;
    Indices* prevIdxVal=nullptr;
    constexpr uint32_t kMaxRebaseSingle=2048u;
    constexpr uint32_t kMaxBatchIndices=65536u;
    for(size_t r=0;r<repeatCount;++r) {
        if(r+1<repeatCount) {
            const auto& nr=repeats[r+1].repeat;
            _mm_prefetch(reinterpret_cast<const char*>(nr.vertices.get()),_MM_HINT_T0);
            _mm_prefetch(reinterpret_cast<const char*>(nr.indices.get()),_MM_HINT_T0);
            if(r+2<repeatCount)
                _mm_prefetch(reinterpret_cast<const char*>(repeats[r+2].repeat.indices.get()),_MM_HINT_T0);
        }
        const auto& g=repeats[r].repeat;
        if(lastOk && shortPathDraw_==&draw && bindingsValid_ && !shortPathEyeGlow_ && g && boundVertex_ &&
           g.indexCount && (g.indexCount%3u)==0) {
            Native::setRenderSamplePhase(Native::RenderSamplePhase::geometry);
            const auto count=g.indexCount;
            Geometry* geomPtr=nullptr;
            if(g.vertices.get()==prevVertKey)geomPtr=prevGeomVal;
            else if(g.vertices->gpuGeomLink.owner==instanceId_)geomPtr=static_cast<Geometry*>(g.vertices->gpuGeomLink.entry);
            else if(lastGeomKey_==g.vertices.get())geomPtr=lastGeomVal_;
            else if(const auto& gf=geomFast_[fastPtrHash(g.vertices.get(),kGeomFastShift)];
                    gf.key==g.vertices.get() && (!gf.ringGeneration || gf.ringGeneration==vbGen))
                geomPtr=gf.val;
            else {
                if(auto it=geometry_.find(g.vertices.get());it!=geometry_.end())geomPtr=&it->second;
                else if(auto it2=immediateGeometry_.find(g.vertices.get());it2!=immediateGeometry_.end())geomPtr=&it2->second;
                if(geomPtr)geomFast_[fastPtrHash(g.vertices.get(),kGeomFastShift)]={g.vertices.get(),geomPtr,geomPtr->ringGeneration};
            }
            if(geomPtr && (!geomPtr->ringGeneration || geomPtr->ringGeneration==vbGen) && geomPtr->formats==shortPathFormats_) {
                Indices* idxPtr=nullptr;
                if(g.indices.get()==prevIdxKey)idxPtr=prevIdxVal;
                else if(g.indices->gpuIdxLink.owner==instanceId_)idxPtr=static_cast<Indices*>(g.indices->gpuIdxLink.entry);
                else if(lastIdxKey_==g.indices.get())idxPtr=lastIdxVal_;
                else if(const auto& ixf=idxFast_[fastPtrHash(g.indices.get(),kIdxFastShift)];
                        ixf.key==g.indices.get() && (!ixf.ringGeneration || ixf.ringGeneration==ibGen))
                    idxPtr=ixf.val;
                else {
                    if(auto it=indices_.find(g.indices.get());it!=indices_.end())idxPtr=&it->second;
                    else if(auto it2=immediateIndicesMap_.find(g.indices.get());it2!=immediateIndicesMap_.end())idxPtr=&it2->second;
                    if(idxPtr)idxFast_[fastPtrHash(g.indices.get(),kIdxFastShift)]={g.indices.get(),idxPtr,idxPtr->ringGeneration};
                }
                if(idxPtr && (!idxPtr->ringGeneration || idxPtr->ringGeneration==ibGen) &&
                   g.firstIndex<=idxPtr->indexSize && count<=idxPtr->indexSize-g.firstIndex &&
                   (!draw.options.weights || boundVertex_->indexBoundsValid(draw.constants,geomPtr->metadata.indexBounds))) {
                    bool idxValid=true;
                    if(idxPtr->maximum>=geomPtr->metadata.count) {
                        bool foundSub=false;
                        for(const auto& sr:idxPtr->subrangeMax_) {
                            if(sr.valid && sr.first==g.firstIndex && sr.count==count) {
                                foundSub=true;idxValid=sr.maxIdx<geomPtr->metadata.count;break;
                            }
                        }
                        if(!foundSub) {
                            const auto& indices=g.indices->indices;
                            const uint16_t subMax=*std::max_element(indices.begin()+g.firstIndex,indices.begin()+g.firstIndex+count);
                            idxPtr->subrangeMax_[idxPtr->subrangeNext_++&15u]={g.firstIndex,count,subMax,true};
                            idxValid=subMax<geomPtr->metadata.count;
                        }
                    }
                    if(idxValid) {
                        prevVertKey=g.vertices.get();prevGeomVal=geomPtr;
                        prevIdxKey=g.indices.get();prevIdxVal=idxPtr;
                        if(geomPtr->ringGeneration || idxPtr->ringGeneration ||
                           (!g.vertices->address && !g.vertices->id) ||
                           (!g.indices->address && !g.indices->id))
                            allStaticShort=false;
                        if(geometryBytes_>192u*1024u*1024u)geomPtr->used=++resourceUse_;
                        if(indexBytes_>48u*1024u*1024u)idxPtr->used=++resourceUse_;
                        ++fallbackShortBatch;
                        const DeferredDraw item{true,false,geomPtr->rawBuffer,geomPtr->vbOffset,geomPtr->baseVertex,
                            idxPtr->rawBuffer,idxPtr->ibOffset,idxPtr->baseIndex+g.firstIndex,count,
                            idxPtr->source->indices.data()+g.firstIndex};
                        const bool sameVB=!pendingBatch_.empty() && item.vb==pendingVB_ && item.vbOffset==pendingVBOffset_;
                        const bool isContig=sameVB && pendingContiguous_ &&
                            item.ib==pendingBatch_.back().ib && item.ibOffset==pendingBatch_.back().ibOffset &&
                            item.baseVertex==pendingBatch_.back().baseVertex &&
                            item.baseIndex==pendingBatch_.back().baseIndex+pendingBatch_.back().count;
                        const bool canAppend=pendingBatch_.empty() || isContig ||
                            (sameVB && pendingIndices_+item.count<=kMaxBatchIndices && item.count<=kMaxRebaseSingle &&
                             (pendingBatch_.size()>1 || pendingBatch_[0].count<=kMaxRebaseSingle));
                        if(!canAppend)flushBatch();
                        if(pendingBatch_.empty()) {
                            pendingVB_=item.vb;pendingVBOffset_=item.vbOffset;pendingContiguous_=true;
                        } else {
                            pendingContiguous_=isContig;
                        }
                        pendingBatch_.push_back(item);
                        pendingIndices_+=item.count;
                        lastOk=true;
                        continue;
                    }
                }
            }
        }
        allStaticShort=false;
        flushBatch();
        prevVertKey=nullptr;prevGeomVal=nullptr;
        prevIdxKey=nullptr;prevIdxVal=nullptr;
        lastOk=drawImpl(draw,&g,false,nullptr);
        if(!lastOk)logReject(draw);
        vbGen=vbRing_.generation();ibGen=ibRing_.generation();
    }
    flushBatch();
    if(allStaticShort && cacheEligible && runCacheEvictionGen_==staticEvictionGen_) {
        if(promoteSlot && !runCallsScratch_.empty() && runCallsScratch_.size()<=16u) {
            const uint32_t keyBegin=uint32_t(runKeyPool_.size());
            RunKeyItem fmtHdr{};
            static_assert(sizeof(RunKeyItem)>=16);
            std::memcpy(&fmtHdr,shortPathFormats_.data(),16);
            runKeyPool_.push_back(fmtHdr);
            runKeyPool_.push_back({anchorG.vertices.get(),anchorG.indices.get(),anchorG.firstIndex,anchorG.indexCount});
            for(size_t r=0;r<repeatCount;++r) {
                const auto& g=repeats[r].repeat;
                runKeyPool_.push_back({g.vertices.get(),g.indices.get(),g.firstIndex,g.indexCount});
            }
            const uint32_t callBegin=uint32_t(runCallPool_.size());
            runCallPool_.insert(runCallPool_.end(),runCallsScratch_.begin(),runCallsScratch_.end());
            promoteSlot->hash=runHash;
            promoteSlot->evictionGen=curEvictionGen;
            promoteSlot->keyBegin=keyBegin;
            promoteSlot->callBegin=callBegin;
            promoteSlot->repeatCount=uint16_t(repeatCount);
            promoteSlot->callCount=uint8_t(runCallsScratch_.size());
            promoteSlot->state=2;
            ++runCachePromotes_;
        } else if(!promoteSlot) {
            auto& bucket=runCacheBuckets_[cacheBucket];
            unsigned victim=2u;
            for(unsigned w=0;w<2u;++w) {
                if(bucket.ways[w].state==0 || bucket.ways[w].evictionGen!=curEvictionGen) {victim=w;break;}
            }
            if(victim==2u) {
                for(unsigned w=0;w<2u;++w)if(bucket.ways[w].state==1) {victim=w;break;}
            }
            if(victim==2u) {
                victim=bucket.victim&1u;
                bucket.victim^=1u;
            }
            bucket.ways[victim]={runHash,curEvictionGen,0,0,uint16_t(repeatCount),0,1};
        }
    }
    if(prevVertKey) {lastGeomKey_=prevVertKey;lastGeomVal_=prevGeomVal;}
    if(prevIdxKey) {lastIdxKey_=prevIdxKey;lastIdxVal_=prevIdxVal;}
    if((++repeatBatchRuns_&0x3FFFFu)==0x10000u)
        std::fprintf(stderr,"[RepeatBatch] runs=%llu draws=%llu calls=%llu contiguous=%llu rebased=%llu rebasedIndices=%llu cacheHits=%llu promotes=%llu resets=%llu\n",
            static_cast<unsigned long long>(repeatBatchRuns_),static_cast<unsigned long long>(repeatBatchDraws_),
            static_cast<unsigned long long>(repeatBatchCalls_),static_cast<unsigned long long>(repeatBatchContiguous_),
            static_cast<unsigned long long>(repeatBatchRebased_),static_cast<unsigned long long>(repeatBatchIndices_),
            static_cast<unsigned long long>(runCacheHits_),static_cast<unsigned long long>(runCachePromotes_),
            static_cast<unsigned long long>(runCacheResets_));
    return lastOk;
}
// Task-54 opt-in smoke evidence. Called only for accepted blended draws of
// XRUtil_RenderSurface / XRShader_FP20_NDSEATP while inspectFrame_ is set,
// at most 128 records per inspection and only for inspections 1..16 (see
// world_renderer.h). Reads owned snapshot data and CPU-side D3D11
// descriptors only: no guest-memory dereference, no GPU readback, no cache
// mutation. StoredGeometry carries no per-upload generation counter, so
// identity is reported via addresses/ids plus sampled content hashes.
void WorldRendererD3D11::smokeEvidence(const Native::WorldDraw& draw,uint32_t flags,unsigned ordinal) {
    const auto* a=draw.attributes.data();
    const uint32_t alphaFunc=a[97];
    const uint32_t alphaRefRaw=(uint32_t(a[98])<<8)|a[99];
    std::fprintf(stderr,
        "[SmokeEvidence] inspection=%u frame=%llu draw=%u program=%s flags=%u beFlags=%08X "
        "alphaFunc=%u alphaRefRaw=%u alphaRef=%g blendSrc=%u blendDst=%u depthTest=%u depthWrite=%u depthFunc=%u "
        "stencil=%u cull=%u writeRGB=%u writeA=%u targets=%08X,%08X,%08X,%08X,%08X viewport=%u,%u,%u,%u depthRange=%g,%g\n",
        inspection_,presentCount_,ordinal,
        draw.fragmentName.c_str(),draw.fragmentFlags,flags,
        alphaFunc,alphaRefRaw,double(float(alphaRefRaw)/255.0f),unsigned(a[144]),unsigned(a[145]),
        unsigned((flags&2)!=0),unsigned((flags&4)!=0),unsigned(a[96]),
        unsigned((flags&0x4000)!=0),unsigned((flags&0x800)!=0),
        unsigned((flags&0x100000)!=0),unsigned((flags&0x1000000)!=0),
        unsigned(draw.targets[0]),unsigned(draw.targets[1]),unsigned(draw.targets[2]),
        unsigned(draw.targets[3]),unsigned(draw.targets[4]),
        unsigned(draw.viewport[0]),unsigned(draw.viewport[1]),
        unsigned(draw.viewport[2]),unsigned(draw.viewport[3]),
        double(draw.depthRange[0]),double(draw.depthRange[1]));
    const auto& geometry=draw.geometry;
    const Native::StoredGeometry* stored=geometry.vertices.get();
    const Native::StoredGeometry* storedIndices=geometry.indices.get();
    if(!stored || !storedIndices) {
        std::fprintf(stderr,"[SmokeEvidenceGeometry] inspection=%u frame=%llu draw=%u missing\n",
            inspection_,presentCount_,ordinal);
        return;
    }
    std::fprintf(stderr,
        "[SmokeEvidenceGeometry] inspection=%u frame=%llu draw=%u vptr=%p vaddr=%08X vid=%u vcount=%u stride=%u "
        "iptr=%p iaddr=%08X iid=%u firstIndex=%u indexCount=%u "
        "formats=%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u "
        "modes=%u,%u,%u,%u,%u,%u,%u,%u coords=%u,%u,%u,%u,%u,%u,%u,%u "
        "weights=%u normal=%u tangents=%u normalize=%u color=%u conversionMask=%08X\n",
        inspection_,presentCount_,ordinal,
        static_cast<const void*>(stored),stored->address,stored->id,
        stored->vertexCount,stored->stride,
        static_cast<const void*>(storedIndices),storedIndices->address,storedIndices->id,
        geometry.firstIndex,geometry.indexCount,
        unsigned(stored->formats[0]),unsigned(stored->formats[1]),unsigned(stored->formats[2]),unsigned(stored->formats[3]),
        unsigned(stored->formats[4]),unsigned(stored->formats[5]),unsigned(stored->formats[6]),unsigned(stored->formats[7]),
        unsigned(stored->formats[8]),unsigned(stored->formats[9]),unsigned(stored->formats[10]),unsigned(stored->formats[11]),
        unsigned(stored->formats[12]),unsigned(stored->formats[13]),unsigned(stored->formats[14]),unsigned(stored->formats[15]),
        unsigned(draw.options.modes[0]),unsigned(draw.options.modes[1]),unsigned(draw.options.modes[2]),unsigned(draw.options.modes[3]),
        unsigned(draw.options.modes[4]),unsigned(draw.options.modes[5]),unsigned(draw.options.modes[6]),unsigned(draw.options.modes[7]),
        unsigned(draw.options.coordinates[0]),unsigned(draw.options.coordinates[1]),unsigned(draw.options.coordinates[2]),unsigned(draw.options.coordinates[3]),
        unsigned(draw.options.coordinates[4]),unsigned(draw.options.coordinates[5]),unsigned(draw.options.coordinates[6]),unsigned(draw.options.coordinates[7]),
        draw.options.weights,unsigned(draw.options.normal),unsigned(draw.options.tangents),
        unsigned(draw.options.normalizeNormal),unsigned(draw.options.vertexColor),stored->conversionMask);
    const auto& ownedIndices=storedIndices->indices;
    const uint32_t count=geometry.indexCount,first=geometry.firstIndex;
    const unsigned sampledIndices=count<64u?count:64u;
    uint64_t indexHash=14695981039346656037ull,vertexHash=14695981039346656037ull;
    unsigned hashedVertices=0;
    const size_t rawSize=stored->vertices.size();
    const uint32_t stride=stored->stride;
    for(unsigned n=0;n<sampledIndices;++n) {
        const uint16_t indexValue=ownedIndices[size_t(first)+n];
        indexHash=smokeHashBytes(&indexValue,sizeof(indexValue),indexHash);
        if(hashedVertices<32 && stride) {
            const uint64_t offset=uint64_t(indexValue)*stride;
            if(offset+stride<=rawSize) {
                vertexHash=smokeHashBytes(stored->vertices.data()+offset,stride,vertexHash);
                ++hashedVertices;
            }
        }
    }
    std::fprintf(stderr,
        "[SmokeEvidenceSample] inspection=%u frame=%llu draw=%u sampled=first%uIndices/%uVertices "
        "indexHash=%016llX vertexHash=%016llX\n",
        inspection_,presentCount_,ordinal,sampledIndices,hashedVertices,
        static_cast<unsigned long long>(indexHash),static_cast<unsigned long long>(vertexHash));
    const unsigned showVertices=sampledIndices<3u?sampledIndices:3u;
    std::vector<Native::WorldVertex> decoded;
    const auto selected=std::span<const uint16_t>(ownedIndices).subspan(first,showVertices);
    sampleWorldVertices(*stored,selected,decoded);
    for(unsigned n=0;n<showVertices;++n) {
        const uint16_t indexValue=ownedIndices[size_t(first)+n];
        if(n>=decoded.size())continue;
        const auto& v=decoded[n];
        std::fprintf(stderr,
            "[SmokeEvidenceVertex] inspection=%u frame=%llu draw=%u n=%u index=%u "
            "pos=%g,%g,%g,%g normal=%g,%g,%g,%g tex0=%g,%g,%g,%g color=%g,%g,%g,%g\n",
            inspection_,presentCount_,ordinal,n,unsigned(indexValue),
            double(v.position[0]),double(v.position[1]),double(v.position[2]),double(v.position[3]),
            double(v.normal[0]),double(v.normal[1]),double(v.normal[2]),double(v.normal[3]),
            double(v.tex[0][0]),double(v.tex[0][1]),double(v.tex[0][2]),double(v.tex[0][3]),
            double(v.color[0]),double(v.color[1]),double(v.color[2]),double(v.color[3]));
    }
    const uint64_t fragmentHash=smokeHashBytes(draw.fragmentConstants.data(),sizeof(draw.fragmentConstants));
    uint64_t constantHash=smokeHashBytes(draw.constants.vectors.data(),sizeof(draw.constants.vectors));
    constantHash=smokeHashBytes(draw.constants.references.data(),sizeof(draw.constants.references),constantHash);
    std::fprintf(stderr,
        "[SmokeEvidenceConstants] inspection=%u frame=%llu draw=%u fragmentHash=%016llX vertexHash=%016llX "
        "frag0=%g,%g,%g,%g frag1=%g,%g,%g,%g frag2=%g,%g,%g,%g frag3=%g,%g,%g,%g "
        "vert0=%g,%g,%g,%g vert1=%g,%g,%g,%g vert2=%g,%g,%g,%g vert3=%g,%g,%g,%g\n",
        inspection_,presentCount_,ordinal,
        static_cast<unsigned long long>(fragmentHash),static_cast<unsigned long long>(constantHash),
        double(draw.fragmentConstants[0][0]),double(draw.fragmentConstants[0][1]),
        double(draw.fragmentConstants[0][2]),double(draw.fragmentConstants[0][3]),
        double(draw.fragmentConstants[1][0]),double(draw.fragmentConstants[1][1]),
        double(draw.fragmentConstants[1][2]),double(draw.fragmentConstants[1][3]),
        double(draw.fragmentConstants[2][0]),double(draw.fragmentConstants[2][1]),
        double(draw.fragmentConstants[2][2]),double(draw.fragmentConstants[2][3]),
        double(draw.fragmentConstants[3][0]),double(draw.fragmentConstants[3][1]),
        double(draw.fragmentConstants[3][2]),double(draw.fragmentConstants[3][3]),
        double(draw.constants.vectors[0][0]),double(draw.constants.vectors[0][1]),
        double(draw.constants.vectors[0][2]),double(draw.constants.vectors[0][3]),
        double(draw.constants.vectors[1][0]),double(draw.constants.vectors[1][1]),
        double(draw.constants.vectors[1][2]),double(draw.constants.vectors[1][3]),
        double(draw.constants.vectors[2][0]),double(draw.constants.vectors[2][1]),
        double(draw.constants.vectors[2][2]),double(draw.constants.vectors[2][3]),
        double(draw.constants.vectors[3][0]),double(draw.constants.vectors[3][1]),
        double(draw.constants.vectors[3][2]),double(draw.constants.vectors[3][3]));
    for(unsigned slot=0;slot<16;++slot)if(draw.textureMask&(1u<<slot)) {
        const auto& texture=draw.textureObjects[slot];
        const auto& cpu=draw.textures[slot];
        const auto found=resolved_.find(texture.key());
        const bool hasResolved=found!=resolved_.end();
        unsigned srvFormat=0,srvDim=0,resolvedWidth=0,resolvedHeight=0;
        if(hasResolved) {
            resolvedWidth=found->second.width;resolvedHeight=found->second.height;
            if(found->second.view) {
                D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};
                found->second.view->GetDesc(&viewDesc);
                srvFormat=unsigned(viewDesc.Format);srvDim=unsigned(viewDesc.ViewDimension);
            }
        }
        const auto& sampled=draw.samplers[slot];
        std::fprintf(stderr,
            "[SmokeEvidenceTexture] inspection=%u frame=%llu draw=%u slot=%u texId=%u object=%08X storage=%08X "
            "format=%u size=%ux%u firstMip=%u mipLevels=%u cpu=%p cpuSize=%ux%u cpuFirstMip=%u cpuMips=%u "
            "resolved=%u resolvedSize=%ux%u srvFormat=%u srvDim=%u "
            "smp=%u,%u,%u,%u,%u,%u addr=%u,%u,%u aniso=%u min=%u max=%u border=%u bias=%g\n",
            inspection_,presentCount_,ordinal,slot,unsigned(draw.textureIds[slot]),
            texture.object,texture.storage,texture.format,texture.width,texture.height,
            texture.firstMip,texture.mipLevels,
            static_cast<const void*>(cpu.get()),cpu?cpu->width:0u,cpu?cpu->height:0u,
            cpu?cpu->firstMip:0u,cpu?static_cast<unsigned>(cpu->mips.size()):0u,
            unsigned(hasResolved),resolvedWidth,resolvedHeight,srvFormat,srvDim,
            unsigned(sampled.valid),unsigned(sampled.minLinear),unsigned(sampled.magLinear),
            unsigned(sampled.mipLinear),unsigned(sampled.baseOnly),unsigned(sampled.lodValid),
            unsigned(sampled.address[0]),unsigned(sampled.address[1]),unsigned(sampled.address[2]),
            sampled.anisotropy,sampled.minLevel,sampled.maxLevel,
            sampled.border,double(sampled.bias));
    }
}
void WorldRendererD3D11::printPerformance() {
    if(captureOriginalBC())
        std::fprintf(stderr,"[OriginalBC] uploads=%llu uploadBytes=%llu rgbaEquivalentBytes=%llu fallbacks=%llu retainedCpuBytes=%zu\n",
            bcUploads_,bcUploadBytes_,bcExpandedBytes_,bcFallbacks_,
            OriginalBCDetail::retainedBytes.load(std::memory_order_relaxed));
    std::fprintf(stderr,"[TransientGeometry] created=%llu reused=%llu evicted=%llu retainedEntries=%zu retainedKiB=%.2f fenceDeferred=%llu\n",
        transientBuffers_.created(),transientBuffers_.reused(),transientBuffers_.evicted(),transientBuffers_.retainedEntries(),double(transientBuffers_.retainedBytes())/1024,transientBuffers_.fenceDeferred());
    size_t expandedCpuBytesAvoided=0;
    for(const auto& [source,geometry]:geometry_)expandedCpuBytesAvoided+=size_t(geometry.metadata.count)*sizeof(Native::WorldVertex);
    std::fprintf(stderr,"[RenderCache] vertexUploads=%llu indexUploads=%llu vertexEntries=%zu indexEntries=%zu vertexMiB=%.2f indexMiB=%.2f depthStates=%zu blendStates=%zu rasterStates=%zu vertexMetadataKiB=%.2f expandedVertexCpuMiBAvoided=%.2f\n",
        vertexUploads_,indexUploads_,geometry_.size(),indices_.size(),double(geometryBytes_)/(1024*1024),double(indexBytes_)/(1024*1024),
        depthStates_.size(),blendStates_.size(),rasterStates_.size(),double(geometry_.size()*sizeof(WorldVertexMetadata))/1024,double(expandedCpuBytesAvoided)/(1024*1024));
    if(Native::profileEngineCpu)
        std::fprintf(stderr,"[RenderCPU] draws=%llu texturesMs=%.2f geometryMs=%.2f bindingMs=%.2f statesMs=%.2f submitMs=%.2f imageUploads=%llu imageMiB=%.2f samplers=%zu\n",
                     profileDraws_,profileTextures_,profileGeometry_,profileBinding_,profileStates_,profileSubmit_,imageUploads_,double(imageBytes_)/(1024*1024),samplerStates_.size());
    else
        std::fprintf(stderr,"[RenderCPU] draws=%llu timing=disabled imageUploads=%llu imageMiB=%.2f samplers=%zu\n",
                     profileDraws_,imageUploads_,double(imageBytes_)/(1024*1024),samplerStates_.size());
    if(Native::profileEngineCpu || Native::sampleRendererCpu) {
        uint64_t comparisons=0,plannedReadBytes=0,uploads=0,plansBuilt=0,referenceUploads=0;
        for(const auto& [key,shader]:shaders_)if(shader) {
            comparisons+=shader->constantCompareCalls();plannedReadBytes+=shader->constantCompareReadBytes();
            uploads+=shader->constantUploadCount();
            plansBuilt+=shader->constantPlansBuilt();referenceUploads+=shader->referenceUploadCount();
        }
        // Planned byte ranges precede memcmp's possible early exit; these are
        // equality-work bounds, rather than measured memory traffic or RSS.
        std::fprintf(stderr,"[RenderConstantRanges] vectorComparisons=%llu plannedReadMiB=%.2f fullReadMiB=%.2f vectorUploads=%llu rangePlans=%llu referenceUploads=%llu\n",
            comparisons,double(plannedReadBytes)/(1024*1024),double(comparisons)*4096/(1024*1024),uploads,plansBuilt,referenceUploads);
    }
    profileDraws_=0;profileTextures_=profileGeometry_=profileBinding_=profileStates_=profileSubmit_=0;
    std::fprintf(stderr,"[RenderClear] fullRegions=%llu partialRegions=%llu emptyRegions=%llu\n",fullClearRegions_,partialClearRegions_,emptyClearRegions_);
    std::fprintf(stderr,"[RenderBudget] deferred=%llu budgetMiB=%zu worstDecodeMs=%.3f worstDecodeBytes=%zu worstUploadMs=%.3f worstUploadBytes=%zu worstKind=%s\n",budgetDeferred_,kFrameUploadBudgetBytes/(1024*1024),worstDecodeMs_,worstDecodeBytes_,worstUploadMs_,worstUploadBytes_,worstUploadKind_);
    worstDecodeMs_=0;worstDecodeBytes_=0;worstUploadMs_=0;worstUploadBytes_=0;worstUploadKind_="";
    gpuPassProfiler_.reportAndReset();
    if(gpuPassProfiler_.active()) {
        if(!resolveProfile_.empty()) {
            std::vector<ResolveProfileEntry> sorted;
            sorted.reserve(resolveProfile_.size());
            for(const auto& [k,v]:resolveProfile_)sorted.push_back(v);
            std::sort(sorted.begin(),sorted.end(),[](const ResolveProfileEntry& a,const ResolveProfileEntry& b){
                return a.pixels>b.pixels;
            });
            std::fprintf(stderr,"[ResolveProfile]");
            const size_t limit=(std::min)(sorted.size(),size_t(8));
            for(size_t i=0;i<limit;++i) {
                const auto& e=sorted[i];
                std::fprintf(stderr," fmt=%u(d=%u,e=%u,f=%u,full=%u,clr=%u,size=%ux%u):n=%u,MP=%.2f",
                    e.destFmt,unsigned(e.depth),unsigned(e.expNonZero),unsigned(e.faces),
                    unsigned(e.fullRect),unsigned(e.clearFlags),unsigned(e.width),unsigned(e.height),
                    e.count,double(e.pixels)/1000000.0);
            }
            std::fputc('\n',stderr);
            resolveProfile_.clear();
        }
        const auto& dp=depthPrepassProfile_;
        if(dp.depthMatNoFrag || dp.depthMatWithFrag || dp.colorMask0NoFrag || dp.colorMask0FragOpaque || dp.colorMask0FragAlphaOrClip) {
            std::fprintf(stderr,"[DepthPrepassProfile] depthMatNoFrag=%llu depthMatWithFrag=%llu cm0NoFrag=%llu cm0FragOpaque=%llu cm0FragAlphaClip=%llu cm0Stencil=%llu cm0Hist=%llu",
                dp.depthMatNoFrag,dp.depthMatWithFrag,dp.colorMask0NoFrag,dp.colorMask0FragOpaque,
                dp.colorMask0FragAlphaOrClip,dp.colorMask0Stencil,dp.colorMask0Hist);
            if(!colorMask0FragNames_.empty()) {
                std::vector<std::pair<std::string,uint32_t>> topNames(colorMask0FragNames_.begin(),colorMask0FragNames_.end());
                std::sort(topNames.begin(),topNames.end(),[](const auto& a,const auto& b){return a.second>b.second;});
                const size_t nlimit=(std::min)(topNames.size(),size_t(4));
                for(size_t i=0;i<nlimit;++i)
                    std::fprintf(stderr," %s=%u",topNames[i].first.c_str(),topNames[i].second);
            }
            std::fputc('\n',stderr);
            depthPrepassProfile_={};
            colorMask0FragNames_.clear();
        }
    }
}
bool WorldRendererD3D11::applyImageBudget(size_t budget) {
    if(budget==imageBudget_)return false;
    imageBudget_=budget;
    while(!images_.empty() && imageBytes_>imageBudget_) {
        const auto oldest=imageVictims_.oldest(images_,orphanSweep_,false);
        imageMemo_.fill({});
        if(auto& e=imageFast_[fastPtrHash(oldest->first,kImageFastShift)];e.key==oldest->first)e={};
        if(oldest->second.source && oldest->second.source->gpuImgLink.owner==instanceId_) {
            oldest->second.source->gpuImgLink.owner=0;oldest->second.source->gpuImgLink.entry=nullptr;
        }
        imageBytes_-=oldest->second.bytes;images_.erase(oldest);
    }
    return true;
}
WorldRendererD3D11::~WorldRendererD3D11() {
    for(const auto& [k,e]:geometry_)
        if(e.source && e.source->gpuGeomLink.owner==instanceId_) {e.source->gpuGeomLink.owner=0;e.source->gpuGeomLink.entry=nullptr;}
    for(const auto& [k,e]:indices_)
        if(e.source && e.source->gpuIdxLink.owner==instanceId_) {e.source->gpuIdxLink.owner=0;e.source->gpuIdxLink.entry=nullptr;}
    for(const auto& [k,e]:images_)
        if(e.source && e.source->gpuImgLink.owner==instanceId_) {e.source->gpuImgLink.owner=0;e.source->gpuImgLink.entry=nullptr;}
}
void WorldRendererD3D11::refreshImageBudget() {
    if(!TextureBudgetPolicy::sampleDue(GetTickCount64(),nextImageBudgetSample_))return;
    MEMORYSTATUSEX memory{};memory.dwLength=sizeof(memory);
    const bool memorySuccess=GlobalMemoryStatusEx(&memory)!=0;
    const auto chosen=TextureBudgetPolicy::refreshBudget(imageBudget_,imageHardwareBudget_,memorySuccess,memory.ullAvailPhys);
    const auto previous=imageBudget_;
    if(!applyImageBudget(chosen))return;
    std::fprintf(stderr,"[TextureBudget] phase=refresh dedicatedBytes=%llu sharedBytes=%llu uma=%u memorySuccess=%u totalPhys=%llu availPhys=%llu memoryLoad=%lu hardwareCapMiB=%zu hostCapMiB=%zu previousMiB=%zu selectedMiB=%zu\n",
        static_cast<unsigned long long>(imageDedicatedBytes_),static_cast<unsigned long long>(imageSharedBytes_),
        unsigned(imageUnifiedMemory_),unsigned(memorySuccess),memory.ullTotalPhys,memory.ullAvailPhys,
        memory.dwMemoryLoad,imageHardwareBudget_/TextureBudgetPolicy::MiB,
        TextureBudgetPolicy::hostCap(memory.ullAvailPhys)/TextureBudgetPolicy::MiB,
        previous/TextureBudgetPolicy::MiB,imageBudget_/TextureBudgetPolicy::MiB);
}
void WorldRendererD3D11::beginFrame() {
    Native::setRenderSamplePhase(Native::RenderSamplePhase::frame);
    gpuPassProfiler_.beginFrame();
    frameUploadBytes_ = 0;
    transientBuffers_.beginFrame();
    imageMemo_.fill({});
    for(const auto& [k,v]:immediateGeometry_)
        if(auto& e=geomFast_[fastPtrHash(k,kGeomFastShift)];e.key==k)e={};
    immediateGeometry_.clear();
    for(const auto& [k,v]:immediateIndicesMap_)
        if(auto& e=idxFast_[fastPtrHash(k,kIdxFastShift)];e.key==k)e={};
    immediateIndicesMap_.clear();
    lastGeomKey_=nullptr;lastGeomVal_=nullptr;
    lastIdxKey_=nullptr;lastIdxVal_=nullptr;
    motionMapSkipped_=false;motionMapColorKey_=0;
    const auto graphics = Native::graphicsSettings();
    setSampleCount(Native::antialiasingSampleCount(graphics.antialiasing));
    bloom_ = graphics.bloom;
    motionBlur_ = graphics.motionBlur;
    invalidateBindings();
    // Orphans are resources that only these caches still hold. Walking every
    // entry of the three caches reads one shared reference count each, which
    // the engine thread keeps writing; the complete walk therefore runs every
    // 64th frame, and at once while the image cache is nearly full.
    const bool completeSweep=(orphanSweep_++&63)==0;
    if(completeSweep || imageBytes_>imageBudget_-imageBudget_/8) {
        for(auto it=images_.begin();it!=images_.end();) {
            if(it->second.source.use_count()==1) {
                if(auto& e=imageFast_[fastPtrHash(it->first,kImageFastShift)];e.key==it->first)e={};
                if(it->second.source && it->second.source->gpuImgLink.owner==instanceId_) {
                    it->second.source->gpuImgLink.owner=0;it->second.source->gpuImgLink.entry=nullptr;
                }
                imageBytes_-=it->second.bytes;it=images_.erase(it);
            } else ++it;
        }
    }
    // Discard orphan images before pressure trims live LRU entries. No raw
    // last-draw binding identity survives eviction at this boundary; snapshots
    // and COM bindings retain their independent lifetimes.
    refreshImageBudget();
    // Immediate geometry is owned by a single frame. Do not retain thousands
    // of obsolete snapshots or force scans of a full cache for every draw:
    // what draw() uploaded for it is checked every frame from its key lists.
    const auto immediate=[](const Native::StoredGeometry& source) {return !source.address && !source.id;};
    if(completeSweep) {
        immediateVertices_.clear();immediateIndices_.clear();
        for(auto it=geometry_.begin();it!=geometry_.end();) {
            const auto refs=it->second.source.use_count();
            if(refs==1 || (refs==2 && indices_.contains(it->first))) {
                if(auto& e=geomFast_[fastPtrHash(it->first,kGeomFastShift)];e.key==it->first)e={};
                if(it->second.source && it->second.source->gpuGeomLink.owner==instanceId_) {
                    it->second.source->gpuGeomLink.owner=0;it->second.source->gpuGeomLink.entry=nullptr;
                }
                if(it->second.source && (it->second.source->address || it->second.source->id))++staticEvictionGen_;
                if(it->second.arenaPage!=UINT32_MAX) {
                    if(boundVB_==it->second.rawBuffer) {boundVB_=nullptr;boundVBOffset_=0;}
                    releaseVertexAllocation(it->second.arenaPage,it->second.arenaBytes);
                } else {
                    transientBuffers_.recycle(it->second.buffer,it->second.transientCapacity,D3D11_BIND_VERTEX_BUFFER);
                }
                geometryBytes_-=it->second.bytes();it=geometry_.erase(it);
            } else {
                if(immediate(*it->second.source))immediateVertices_.push_back(it->first);
                ++it;
            }
        }
        for(auto it=indices_.begin();it!=indices_.end();) {
            const auto refs=it->second.source.use_count();
            if(refs==1 || (refs==2 && geometry_.contains(it->first))) {
                if(auto& e=idxFast_[fastPtrHash(it->first,kIdxFastShift)];e.key==it->first)e={};
                if(it->second.source && it->second.source->gpuIdxLink.owner==instanceId_) {
                    it->second.source->gpuIdxLink.owner=0;it->second.source->gpuIdxLink.entry=nullptr;
                }
                if(it->second.source && (it->second.source->address || it->second.source->id))++staticEvictionGen_;
                if(it->second.arenaPage!=UINT32_MAX) {
                    if(boundIB_==it->second.rawBuffer) {boundIB_=nullptr;boundIBOffset_=0;boundIBFormat_=DXGI_FORMAT_UNKNOWN;}
                    ibArena_.release(it->second.arenaPage,it->second.arenaBytes);
                } else {
                    transientBuffers_.recycle(it->second.buffer,it->second.transientCapacity,D3D11_BIND_INDEX_BUFFER);
                }
                indexBytes_-=it->second.bytes();it=indices_.erase(it);
            } else {
                if(immediate(*it->second.source))immediateIndices_.push_back(it->first);
                ++it;
            }
        }
    } else {
        // Vertices first, as in the complete walk: an object cached as both is
        // released by the second list once the first has let go of it.
        size_t kept=0;
        for(const auto* key:immediateVertices_) {
            const auto it=geometry_.find(key);
            if(it==geometry_.end())continue;
            if(it->second.source.use_count()==1+int(indices_.contains(key))) {
                if(auto& e=geomFast_[fastPtrHash(key,kGeomFastShift)];e.key==key)e={};
                if(it->second.source && it->second.source->gpuGeomLink.owner==instanceId_) {
                    it->second.source->gpuGeomLink.owner=0;it->second.source->gpuGeomLink.entry=nullptr;
                }
                if(it->second.arenaPage!=UINT32_MAX) {
                    if(boundVB_==it->second.rawBuffer) {boundVB_=nullptr;boundVBOffset_=0;}
                    releaseVertexAllocation(it->second.arenaPage,it->second.arenaBytes);
                } else {
                    transientBuffers_.recycle(it->second.buffer,it->second.transientCapacity,D3D11_BIND_VERTEX_BUFFER);
                }
                geometryBytes_-=it->second.bytes();geometry_.erase(it);
            } else immediateVertices_[kept++]=key;
        }
        immediateVertices_.resize(kept);
        kept=0;
        for(const auto* key:immediateIndices_) {
            const auto it=indices_.find(key);
            if(it==indices_.end())continue;
            if(it->second.source.use_count()==1+int(geometry_.contains(key))) {
                if(auto& e=idxFast_[fastPtrHash(key,kIdxFastShift)];e.key==key)e={};
                if(it->second.source && it->second.source->gpuIdxLink.owner==instanceId_) {
                    it->second.source->gpuIdxLink.owner=0;it->second.source->gpuIdxLink.entry=nullptr;
                }
                if(it->second.arenaPage!=UINT32_MAX) {
                    if(boundIB_==it->second.rawBuffer) {boundIB_=nullptr;boundIBOffset_=0;boundIBFormat_=DXGI_FORMAT_UNKNOWN;}
                    ibArena_.release(it->second.arenaPage,it->second.arenaBytes);
                } else {
                    transientBuffers_.recycle(it->second.buffer,it->second.transientCapacity,D3D11_BIND_INDEX_BUFFER);
                }
                indexBytes_-=it->second.bytes();indices_.erase(it);
            } else immediateIndices_[kept++]=key;
        }
        immediateIndices_.resize(kept);
    }
    if(runCacheEvictionGen_!=staticEvictionGen_ || runKeyPool_.size()>1048576u ||
       runCallPool_.size()>262144u || batchIbArenaFullMisses_>=256u)
        resetRunBatchCache();
}
ID3D11SamplerState* WorldRendererD3D11::sampler(const Native::WorldSampler& source) {
    D3D11_SAMPLER_DESC desc{};
    constexpr D3D11_TEXTURE_ADDRESS_MODE addresses[]{D3D11_TEXTURE_ADDRESS_WRAP,D3D11_TEXTURE_ADDRESS_MIRROR,
        D3D11_TEXTURE_ADDRESS_CLAMP,D3D11_TEXTURE_ADDRESS_MIRROR_ONCE,D3D11_TEXTURE_ADDRESS_CLAMP,
        D3D11_TEXTURE_ADDRESS_CLAMP,D3D11_TEXTURE_ADDRESS_BORDER,D3D11_TEXTURE_ADDRESS_BORDER};
    desc.AddressU=addresses[source.address[0]&7];desc.AddressV=addresses[source.address[1]&7];desc.AddressW=addresses[source.address[2]&7];
    desc.Filter=source.anisotropy>1?D3D11_FILTER_ANISOTROPIC:D3D11_FILTER((source.minLinear?16:0)|(source.magLinear?4:0)|(source.mipLinear?1:0));
    desc.MaxAnisotropy=source.anisotropy;desc.MipLODBias=source.bias;
    // Original 822569E0/82860880 preserves the residency minimum independently
    // of the mip filter. Base-only sampling must still honor that captured LOD.
    desc.MinLOD=source.minLevel;desc.MaxLOD=source.baseOnly?source.minLevel:source.maxLevel;
    desc.ComparisonFunc=D3D11_COMPARISON_NEVER;
    std::fill(std::begin(desc.BorderColor),std::end(desc.BorderColor),source.border?1.0f:0.0f);
    if(samplerStates_.size()>512)retireSamplerStates();
    auto& state=samplerStates_.entry(desc);
    if(!state)check(device_->CreateSamplerState(&desc,&state),"world sampler");
    return state.Get();
}
void WorldRendererD3D11::retireSamplerStates() {
    // Samplers already chosen for the draw in progress live until it returns.
    if(drawDepth_)samplerStates_.retire(retiredSamplers_);else samplerStates_.clear();
    for(auto& memo:samplerMemo_)memo.state=nullptr;
}
ID3D11SamplerState* WorldRendererD3D11::slotSampler(unsigned slot,const Native::WorldSampler& source) {
    auto& memo=samplerMemo_[slot];
    const auto& last=memo.source;
    static_assert(offsetof(Native::WorldSampler,valid)==0);
    static_assert(offsetof(Native::WorldSampler,border)==12);
    static_assert(offsetof(Native::WorldSampler,bias)==16);
    static_assert(sizeof(Native::WorldSampler)==20);
    uint64_t l0,r0;uint32_t l1,r1,lb,rb;
    std::memcpy(&l0,&last,8);std::memcpy(&r0,&source,8);
    std::memcpy(&l1,reinterpret_cast<const char*>(&last)+8,4);
    std::memcpy(&r1,reinterpret_cast<const char*>(&source)+8,4);
    std::memcpy(&lb,&last.bias,4);std::memcpy(&rb,&source.bias,4);
    if(memo.state && ((l0^r0)|(l1^r1)|(uint32_t(last.border)^uint32_t(source.border))|(lb^rb))==0) {
        if(displayMemoCheck) {
            // sampler() may empty the cache and with it this memo; compare first.
            auto* const expected=memo.state;
            auto* const fresh=sampler(source);
            if(memo.state)displayMemoChecked("sampler",fresh==expected);
            else {memo.source=source;memo.state=fresh;}
        }
        return memo.state;
    }
    // sampler() empties every memo when it empties the cache; record afterwards.
    auto* const state=sampler(source);
    memo.source=source;memo.state=state;
    return state;
}
ID3D11ShaderResourceView* WorldRendererD3D11::slotImage(unsigned slot,const std::shared_ptr<const ColorImage>& source) {
    if(!source)return nullptr;
    auto& memo=imageMemo_[slot];
    if(memo.source==source.get() && memo.entry) {
        auto* const entry=memo.entry;
        if(displayMemoCheck) {
            const auto found=images_.find(source.get());
            displayMemoChecked("image",found!=images_.end() && &found->second==entry);
        }
        recordFastImageHit(*entry);
        return entry->view.Get();
    }
    auto* const entry=cachedImage(source);
    memo={source.get(),entry};
    return entry?entry->view.Get():nullptr;
}
}
