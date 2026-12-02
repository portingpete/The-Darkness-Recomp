#include "bc_texture_fixtures.h"
#include "renderer/engine/texture_upload.h"
#include <cstdio>
#include <type_traits>

using namespace DarkRecomp;
using namespace DarkRecomp::Native;
using namespace DarkRecomp::BCTextureFixtures;
static_assert(std::is_aggregate_v<ColorImage>,"Adding original BC ownership must preserve ColorImage aggregation");
namespace {
const OriginalBCTexture& original(const ColorImage& image) {
    require(image.valid(),"Original BC image lost its existing RGBA representation");
    require(image.originalBC.value&&image.originalBC.value->matches(image.width,image.height,image.faces,
            image.firstMip,image.mips.size()+1),"Original BC proof does not match its owned image");
    return *image.originalBC.value;
}
void nativeLayouts() {
    unsigned cases=0;
    for(auto format:{OriginalBCFormat::bc1,OriginalBCFormat::bc3})for(unsigned dimension:{8u,64u})
    for(unsigned faces:{1u,6u})for(bool tiled:{false,true})for(bool packed:{false,true})
    for(unsigned endian:{0u,1u,2u,3u})for(unsigned first:{0u,2u}) {
        NativeTexture f(format,dimension,faces,tiled,packed,endian,first);
        ColorImage image;
        require(!decodeWorldTextureImage(f.memory.data(),f.resource,image,first),"Native BC decode failed");
        require(original(image).levels==f.expected.levels,"Original mip/face blocks changed during untile/endian extraction");
        require(original(image).format==format&&image.firstMip==first,"Original BC format or resource mip index changed");
        ++cases;
    }
    std::printf("OriginalBC native layouts: %u exact block-chain comparisons.\n",cases);
}
void fallbackAndCopy() {
    NativeTexture f(OriginalBCFormat::bc3,8,1,true,true,1);
    ColorImage decoded;require(!decodeWorldTextureImage(f.memory.data(),f.resource,decoded),"Copy fixture decode failed");
    const auto proof=decoded.originalBC.value;const auto pixels=decoded.pixels;
    ColorImage copied=decoded;
    require(!copied.originalBC.value&&copied.pixels==pixels,"Copying an image retained original-block proof or changed RGBA");
    ColorImage assigned;assigned=decoded;
    require(!assigned.originalBC.value&&assigned.pixels==pixels,"Copy assignment retained original-block proof");
    ColorImage moved=std::move(decoded);
    require(moved.originalBC.value==proof&&moved.pixels==pixels&&!decoded.originalBC.value,
            "Moving unchanged ownership lost proof or retained it in the moved-from image");
    assigned=std::move(moved);
    require(assigned.originalBC.value==proof&&assigned.pixels==pixels,"Move assignment lost original blocks");
    auto shared=std::make_shared<const ColorImage>(std::move(assigned));auto reused=shared;
    require(reused->originalBC.value==proof,"Sharing an immutable image lost original blocks");
    f.fetch[3]^=2;be32(f.memory.data()+f.resource+40,f.fetch[3]);
    ColorImage swizzled;require(!decodeWorldTextureImage(f.memory.data(),f.resource,swizzled),"Swizzled RGBA fallback was rejected");
    require(!swizzled.originalBC.value,"Nonidentity component selectors retained unsupported BC proof");
    require(swizzled.valid(),"Swizzle fallback damaged the ordinary CPU image");
    for(int exponent:{-3,0,4}) {
        NativeTexture e(OriginalBCFormat::bc1,8,1,false,false,0,0,0xd10,exponent);
        ColorImage image;require(!decodeWorldTextureImage(e.memory.data(),e.resource,image),"Exponent fixture rejected");
        require(original(image).levels==e.expected.levels,"Binding exponent was baked into original BC blocks");
    }
    OriginalBCTexture invalid=*proof;invalid.levels.back().pop_back();
    require(!invalid.valid(),"Truncated original block storage was accepted");
}
std::shared_ptr<ColorImage> upload(Upload& f,unsigned first,std::shared_ptr<const ColorImage> seed={},unsigned end=0) {
    TextureUpload collector(42,4,first,f.expected.faces,std::move(seed),end);
    const unsigned stop=end?end:4;
    for(unsigned mip=0;mip<stop;++mip)for(unsigned face=0;face<f.expected.faces;++face) {
        const bool skipped=mip<first;
        require(collector.record(f.memory.data(),f.resource,f.image(mip,face),
                skipped?0xfffffff0u:f.allocation(mip,face)+16,mip,face,skipped),
                collector.error()?collector.error():"Upload record failed");
        if(!skipped)require(collector.complete(mip,face),"Upload completion witness failed");
    }
    auto result=collector.finish(f.resource);require(bool(result),collector.error()?collector.error():"Upload assembly failed");
    return result;
}
void uploadAndPrefix() {
    for(auto format:{OriginalBCFormat::bc1,OriginalBCFormat::bc3})for(unsigned faces:{1u,6u}) {
        Upload f(format,faces);const auto full=upload(f,0);
        require(original(*full).levels==f.expected.levels,"Completed CImage upload changed original face/mip blocks");
        const auto tail=upload(f,2);auto expected=f.expected;expected.firstMip=2;
        expected.levels[0].clear();expected.levels[1].clear();
        require(original(*tail).levels==expected.levels&&tail->pixels.empty()&&tail->mips[0].empty(),
                "Skipped leading levels were decoded, manufactured or rebased");
        const auto preserved=tail->originalBC.value;
        const auto merged=upload(f,0,tail,2);
        require(original(*merged).levels==f.expected.levels,"Fresh prefix did not preserve original encoded tail");
        require(tail->originalBC.value==preserved&&original(*tail).levels==expected.levels,
                "Prefix upload mutated an immutable queued generation");
        auto unproven=std::make_shared<ColorImage>(*tail);
        const auto rgbaOnly=upload(f,0,unproven,2);
        require(rgbaOnly->valid()&&!rgbaOnly->originalBC.value,"RGBA-only seed was used to invent original BC tail blocks");
    }
    Upload mismatched(OriginalBCFormat::bc3);
    be32(mismatched.memory.data()+mismatched.resource+32,0x90000u|6u|(1u<<6));
    const auto rgbaResource=upload(mismatched,0);
    require(rgbaResource->valid()&&!rgbaResource->originalBC.value,
            "Compressed CImage source was mistaken for a native BC destination");
}
void budgetFallback() {
    require(originalBCTextureOwnedBytes()==0,"Original BC ownership escaped earlier fixture lifetimes");
    {
        std::array<OriginalBCDetail::Reservation,4> held;
        for(auto& reservation:held)require(reservation.resize(OriginalBCTexture::maxBytes),"Cannot reserve bounded proof budget");
        Upload f(OriginalBCFormat::bc1);ColorImage rgba;
        require(!decodeUploadImage(f.memory.data(),f.image(0,0),f.allocation(0,0)+16,rgba)&&rgba.valid()&&!rgba.originalBC.value,
                "Optional BC budget exhaustion rejected or changed ordinary RGBA decode");
    }
    require(originalBCTextureOwnedBytes()==0,"Original BC budget reservation leaked");
}
void paletteAndAlpha() {
    Upload f(OriginalBCFormat::bc1);auto* block=f.memory.data()+f.allocation(0,0)+16;
    // A single4x4 CImage permits exact hand-written palette/alpha expectations.
    auto* h=f.memory.data()+f.image(0,0);be32(h+16,4);be32(h+20,4);be32(h+12,24);
    le32(f.memory.data()+f.allocation(0,0)+4,8);colorBlock(block,0xf800,0x07e0);
    ColorImage image;require(!decodeUploadImage(f.memory.data(),f.image(0,0),f.allocation(0,0)+16,image),"BC1 palette fixture rejected");
    constexpr std::array<std::array<uint8_t,4>,4> palette{{{255,0,0,255},{0,255,0,255},{170,85,0,255},{85,170,0,255}}};
    for(unsigned i=0;i<16;++i)for(unsigned c=0;c<4;++c)
        require(image.pixels[i*4+c]==palette[i%4][c],"BC1 authored endpoint/interpolation rounding changed");
    colorBlock(block,0,0xffff,0xffffffff);
    require(!decodeUploadImage(f.memory.data(),f.image(0,0),f.allocation(0,0)+16,image),"Transparent BC1 fixture rejected");
    require(std::all_of(image.pixels.begin(),image.pixels.end(),[](uint8_t b){return b==0;}),"BC1 transparent palette3 changed");
    Upload a(OriginalBCFormat::bc3);h=a.memory.data()+a.image(0,0);be32(h+16,4);be32(h+20,4);be32(h+12,32);
    le32(a.memory.data()+a.allocation(0,0)+4,16);block=a.memory.data()+a.allocation(0,0)+16;
    colorBlock(block+8,0,0xf800,0xffffffff);
    constexpr uint8_t alpha[2][8]{{255,0,218,182,145,109,72,36},{0,255,51,102,153,204,0,255}};
    for(unsigned mode=0;mode<2;++mode) {
        alphaBlock(block,mode?0:255,mode?255:0);
        require(!decodeUploadImage(a.memory.data(),a.image(0,0),a.allocation(0,0)+16,image),"BC3 alpha fixture rejected");
        for(unsigned i=0;i<16;++i)require(image.pixels[i*4]==170&&image.pixels[i*4+3]==alpha[mode][i%8],
                "BC3 four-color or alpha-palette rounding changed");
    }
}
}
int main() {
    try {nativeLayouts();fallbackAndCopy();uploadAndPrefix();paletteAndAlpha();budgetFallback();
        require(originalBCTextureOwnedBytes()==0,"Original BC ownership remained after all fixtures");
        std::puts("OriginalBC: owned blocks, completed uploads, immutable prefix merges, copy/move and CPU palette proof passed.");return 0;
    } catch(const std::exception& error) {std::fprintf(stderr,"OriginalBC: %s\n",error.what());return 1;}
}
