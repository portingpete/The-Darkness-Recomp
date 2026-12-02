#pragma once
#include "bc_texture_fixtures.h"
#include "renderer/engine/texture_upload.h"
#include "renderer/engine/world_mesh.h"
#include "renderer/metal/engine_preview_metal.h"
#import <AppKit/AppKit.h>
#include <bit>
#include <cstdlib>
#include <string>

namespace DarkRecomp::MetalNativeBCRegression {
using namespace Native;
using namespace BCTextureFixtures;
inline constexpr unsigned extent=32;
inline constexpr uint16_t endpoints[8]{0xf800,0x07e0,0x001f,0xffe0,0xf81f,0x07ff,0xffff,0};
inline constexpr uint32_t pixels[8]{0xff0000ff,0xff00ff00,0xffff0000,0xff00ffff,
                                      0xffff00ff,0xffffff00,0xffffffff,0xff000000};
struct Environment {
    const char* name;
    std::string old;
    bool present=false;
    explicit Environment(const char* n):name(n) {if(const char* value=std::getenv(name)){old=value;present=true;}}
    ~Environment(){if(present)setenv(name,old.c_str(),1);else unsetenv(name);}
};
// Completed CImage uploads establish both original owned blocks and their
// native destination format. Every face/mip is a different endpoint color;
// solid0/1 components have exact hardware semantics without rounding leeway.
inline std::shared_ptr<ColorImage> authored(OriginalBCFormat format,unsigned faces,unsigned first) {
    Upload source(format,faces);
    const unsigned bytes=format==OriginalBCFormat::bc1?8:16;
    TextureUpload upload(0x7c00+unsigned(format)+faces,4,first,faces);
    for(unsigned mip=0;mip<4;++mip)for(unsigned face=0;face<faces;++face) {
        const unsigned w=std::max(1u,8u>>mip),count=((w+3)/4)*((w+3)/4);
        auto* blocks=source.memory.data()+source.allocation(mip,face)+16;
        for(unsigned block=0;block<count;++block) {
            auto* p=blocks+block*bytes;
            if(bytes==16)alphaBlock(p,255,255);
            colorBlock(p+(bytes==16?8:0),endpoints[(face+mip*2)%8],0,0);
        }
        require(upload.record(source.memory.data(),source.resource,source.image(mip,face),
                mip<first?0xfffffff0u:source.allocation(mip,face)+16,mip,face,mip<first),"Native BC fixture upload failed");
        if(mip>=first)require(upload.complete(mip,face),"Native BC fixture missing completion");
    }
    auto image=upload.finish(source.resource);
    require(image&&image->valid()&&image->originalBC.value,"Native BC fixture lacks completed authored proof");
    return image;
}
inline std::shared_ptr<StoredGeometry> geometry(EngineVector direction={1,0,0,0}) {
    auto g=std::make_shared<StoredGeometry>();g->vertexCount=4;g->stride=9*16;
    for(unsigned s=0;s<9;++s)g->formats[s]=4;
    g->vertices.resize(4*g->stride);g->indices={0,1,2,0,2,3};
    const EngineVector positions[4]{{-1,-1,.5f,1},{-1,1,.5f,1},{1,1,.5f,1},{1,-1,.5f,1}};
    std::array<EngineVector,8> tex{};tex[0]=tex[1]=tex[4]={.5f,.5f,0,1};
    tex[3]={-1,0,0,0};tex[5]=direction;
    // CubeWater: eye=-X makes Fresnel weight1, and TSU/TSV0 make
    // the reflected cube direction a positive multiple of TSN=direction.
    for(unsigned v=0;v<4;++v)for(unsigned stream=0;stream<9;++stream)for(unsigned lane=0;lane<4;++lane)
        be32(g->vertices.data()+v*g->stride+stream*16+lane*4,
             std::bit_cast<uint32_t>((stream?tex[stream-1]:positions[v])[lane]));
    return g;
}
inline WorldDraw draw(const std::shared_ptr<const ColorImage>& image,unsigned mip,EngineVector direction={1,0,0,0}) {
    auto g=geometry(direction);WorldDraw d;d.geometry={g,g,0,6};d.targets[0]=0x7c01;
    d.viewport={0,0,extent,extent};d.material=WorldMaterial::post;
    d.fragmentName=image->faces==6?"VBOp_FP20_CubeWater":"MRenderXenon_Attrib_TexEnvMode01";
    for(unsigned row=0;row<4;++row)d.constants.vectors[row][row]=1;
    d.constants.references[0][2]=10;d.constants.vectors[10]={1,1,1,1};
    for(unsigned s=0;s<8;++s)d.options.coordinates[s]=uint8_t(s);
    be32(d.attributes.data()+92,0x01100000);d.attributes[97]=8;
    for(auto& sampler:d.samplers) {
        sampler.valid=sampler.lodValid=sampler.baseOnly=true;sampler.address.fill(2);
        sampler.minLevel=sampler.maxLevel=uint8_t(mip);
    }
    d.textures[0]=image;
    d.textureObjects[0]={0x7c10,0x7c100000,image->width,image->height,
        image->originalBC.value?unsigned(image->originalBC.value->format):6u,0,image->faces,
        unsigned(image->mips.size()+1),image->firstMip};
    if(image->faces==6) {
        auto normal=std::make_shared<ColorImage>();normal->width=normal->height=1;
        normal->pixels={128,128,128,255};d.textures[1]=d.textures[2]=normal;
        auto black=std::make_shared<ColorImage>();black->width=black->height=1;
        black->pixels={0,0,0,255};d.textures[4]=black;
        d.textureObjects[4]={0x7c14,0x7c140000,1,1,6,0};
        // Normal maps are base-only; their one level must not inherit the
        // deliberately selected mip of the reflected environment cube.
        for(unsigned s:{1u,2u,4u})d.samplers[s].minLevel=d.samplers[s].maxLevel=0;
    }
    return d;
}
inline uint32_t sample(EnginePreviewMetal& renderer,const WorldDraw& draw) {
    auto clear=std::make_shared<WorldClear>();clear->targets=draw.targets;clear->viewport=draw.viewport;
    clear->flags=1;clear->color={0,0,0,1};
    auto resolve=std::make_shared<WorldResolve>();resolve->targets=draw.targets;resolve->viewport=draw.viewport;
    resolve->rectangle={0,0,extent,extent};resolve->destination={0x7c11,0x7c110000,extent,extent,6,0};
    SimpleMesh c,d,r,p;c.worldClear=clear;d.world=std::make_shared<WorldDraw>(draw);
    r.worldResolve=resolve;p.worldPresent=std::make_shared<WorldTexture>(resolve->destination);
    renderer.render({c,d,r,p});return renderer.readPixel(extent/2,extent/2);
}
inline void expectedPixel(uint32_t actual,uint32_t expected,const char* reason) {
    if(actual!=expected) {
        std::fprintf(stderr,"[NativeBC] %s actual=%08x expected=%08x\n",reason,actual,expected);
        throw std::runtime_error(reason);
    }
}
inline void cached(EnginePreviewMetal& renderer,const std::shared_ptr<const ColorImage>& image,uint32_t nativeFormat) {
    require(renderer.preloadImage(image),"Native BC preload rejected valid RGBA ownership");
    const auto info=renderer.imageInfo(image);
    require(info.cached&&info.nativeBCFormat==nativeFormat&&info.width==image->width&&info.height==image->height&&
            info.faces==image->faces&&info.mipCount==image->mips.size()+1&&info.allocatedBytes>0,
            "Actual resident Metal texture format/shape differs from proof or required fallback");
}
inline void run() {
    Environment nativeEnv("DARK_METAL_NATIVE_BC"),optimizeEnv("DARK_METAL_OPTIMIZE_TEXTURES");
    setenv("DARK_METAL_OPTIMIZE_TEXTURES","0",1);
    NSView* oldView=[[NSView alloc]initWithFrame:NSMakeRect(0,0,extent,extent)];
    NSView* bcView=[[NSView alloc]initWithFrame:NSMakeRect(0,0,extent,extent)];
    setenv("DARK_METAL_NATIVE_BC","0",1);EnginePreviewMetal rgba((__bridge void*)oldView,extent,extent);
    setenv("DARK_METAL_NATIVE_BC","1",1);EnginePreviewMetal native((__bridge void*)bcView,extent,extent);
    unsigned observations=0;
    constexpr EngineVector directions[6]{{1,0,0,0},{-1,0,0,0},{0,1,0,0},{0,-1,0,0},{0,0,1,0},{0,0,-1,0}};
    for(auto format:{OriginalBCFormat::bc1,OriginalBCFormat::bc3})for(unsigned faces:{1u,6u})for(unsigned first:{0u,2u}) {
        auto image=authored(format,faces,first);
        require(!native.imageInfo(image).cached,"imageInfo unexpectedly uploaded an uncached image");
        cached(rgba,image,0);cached(native,image,unsigned(format));
        for(unsigned mip=first;mip<4;++mip)for(unsigned face=0;face<faces;++face) {
            const auto command=draw(image,mip,directions[face]);const auto expected=pixels[(face+mip*2)%8];
            expectedPixel(sample(rgba,command),expected,"Authored RGBA mip/cube control");
            expectedPixel(sample(native,command),expected,"Original BC authored mip/cube upload");++observations;
        }
        if(first) {
            auto clamped=draw(image,0);clamped.samplers[0].baseOnly=false;clamped.samplers[0].maxLevel=3;
            expectedPixel(sample(native,clamped),pixels[(first*2)%8],"Missing leading BC levels were sampled instead of firstMip");
        }
        if(faces==1) {
            auto scaled=draw(image,first);scaled.textureObjects[0].exponent=-1;
            uint32_t half=0;const auto full=pixels[(first*2)%8];
            for(unsigned c=0;c<4;++c)if((full>>(8*c))&255)half|=128u<<(8*c);
            expectedPixel(sample(rgba,scaled),half,"RGBA per-binding exponent control");
            expectedPixel(sample(native,scaled),half,"Original BC changed the per-binding exponent");
        }
        auto copied=std::make_shared<ColorImage>(*image);require(!copied->originalBC.value,"Image copy retained BC proof");
        cached(native,copied,0);
        auto malformed=std::make_shared<ColorImage>(*image);
        auto invalid=std::make_shared<OriginalBCTexture>(*image->originalBC.value);invalid->width+=4;
        malformed->originalBC.value=invalid;cached(native,malformed,0);
        auto truncated=std::make_shared<ColorImage>(*image);
        invalid=std::make_shared<OriginalBCTexture>(*image->originalBC.value);invalid->levels.back().pop_back();
        truncated->originalBC.value=invalid;cached(native,truncated,0);
        auto transformed=std::make_shared<ColorImage>(*image);
        for(auto* level:{&transformed->pixels,&transformed->mips[0],&transformed->mips[1],&transformed->mips[2]})
            for(size_t pixel=0;pixel<level->size();pixel+=4) {
                (*level)[pixel]=0;(*level)[pixel+1]=255;(*level)[pixel+2]=0;(*level)[pixel+3]=255;
            }
        cached(native,transformed,0);
        expectedPixel(sample(native,draw(transformed,first)),0xff00ff00,"Transformed image reused stale original BC bytes");
    }
    // A genuine single-level CImage has no authored mip contract. Its normal
    // generated mip fallback must remain RGBA even though original bytes exist.
    Upload cimage(OriginalBCFormat::bc1);auto generated=std::make_shared<ColorImage>();
    require(!decodeUploadImage(cimage.memory.data(),cimage.image(0,0),cimage.allocation(0,0)+16,*generated)&&
            generated->originalBC.value&&!generated->authoredMips,"Generated-mip BC fallback fixture failed");
    require(native.preloadImage(generated)&&native.imageInfo(generated).nativeBCFormat==0,
            "Native BC path manufactured unauthored compressed mip levels");
    NativeTexture odd(OriginalBCFormat::bc1,6,1,false,false,0);auto nonaligned=std::make_shared<ColorImage>();
    require(!decodeWorldTextureImage(odd.memory.data(),odd.resource,*nonaligned)&&nonaligned->originalBC.value,
            "Nonaligned BC source fixture failed");cached(native,nonaligned,0);
    std::printf("[NativeBC] %u exact endpoint mip/cube pixels, firstMip/exponent and copy/transform/malformed/generated/extent fallbacks passed.\n",observations);
}
} // namespace DarkRecomp::MetalNativeBCRegression
inline void runMetalNativeBcTests(){DarkRecomp::MetalNativeBCRegression::run();}
