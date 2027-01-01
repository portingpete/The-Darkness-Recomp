#include "bc_texture_fixtures.h"
#include "renderer/engine/texture_bc5.h"
#include "renderer/engine/texture_upload.h"
#include <algorithm>
#include <cstdio>
#include <string_view>
#include <type_traits>

using namespace DarkRecomp;
using namespace DarkRecomp::Native;
using namespace DarkRecomp::BCTextureFixtures;
#if defined(__APPLE__)
static_assert(std::is_aggregate_v<ColorImage>,"Adding original BC ownership must preserve ColorImage aggregation");
#else
static_assert(std::is_nothrow_move_constructible_v<ColorImage>);
#endif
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
        if(captureOriginalBC()) {
            require(original(image).levels==f.expected.levels,"Original mip/face blocks changed during untile/endian extraction");
            require(original(image).format==format&&image.firstMip==first,"Original BC format or resource mip index changed");
        }
#if defined(_WIN32)
        ColorImage recovered;
        require(!recoverWorldTextureImage(f.memory.data(),f.resource,recovered,first) && recovered.worldValid(),
                "World-cache recovery failed");
        if(captureOriginalBC() && first==0) {
            require(recovered.blocksOnly && recovered.pixels.empty() &&
                    recovered.originalBC.value->levels==f.expected.levels,
                    "Recovery did not preserve the exact compact chain");
            ColorImage expanded;
            require(expandWorldImage(recovered,expanded),"Could not restore a CPU view");
            recovered=std::move(expanded);
        }
        require(recovered.valid() && recovered.pixels==image.pixels && recovered.mips==image.mips &&
                recovered.firstMip==image.firstMip && recovered.faces==image.faces &&
                recovered.sourceCodec==image.sourceCodec,"Recovered RGBA changed");
#endif
        ++cases;
    }
    std::printf("OriginalBC native layouts: %u exact block-chain comparisons.\n",cases);
}
#if defined(_WIN32)
void mipOutputIndependence() {
    // A level decoded first has no previous block data in its output buffer.
    // Every level in a full chain must match that independent starting point.
    for (unsigned code : {18u,20u,49u}) for (unsigned side : {33u,64u}) {
        const auto format = code == 18 ? OriginalBCFormat::bc1 : OriginalBCFormat::bc3;
        NativeTexture f(format,side,1,true,true,2,0,code == 49 ? 0x400u : 0xd10u);
        auto* descriptor = f.memory.data()+f.resource+28;
        be32(descriptor+4,(f.fetch[1]&~63u)|code);
        ColorImage full;
        require(!decodeWorldTextureImage(f.memory.data(),f.resource,full) && full.valid(),
                "Full mip chain failed");
        for (unsigned first=1; first<=full.mips.size(); ++first) {
            ColorImage tail;
            require(!decodeWorldTextureImage(f.memory.data(),f.resource,tail,first) &&
                    tail.valid() && tail.firstMip==first && tail.mips.size()==full.mips.size() &&
                    tail.mips[first-1]==full.mips[first-1],"Mip output depended on earlier block data");
        }
        // The base still decodes, but no mip data follows it. Keep the last
        // complete image even if a temporary already holds compressed bytes.
        const auto pixels=full.pixels;
        const auto levels=full.mips;
        const auto originalBlocks=full.originalBC.value;
        be32(descriptor+20,f.fetch[5]&0xfffu);
        require(decodeWorldTextureImage(f.memory.data(),f.resource,full) &&
                full.valid() && full.pixels==pixels && full.mips==levels &&
                full.originalBC.value==originalBlocks,"Missing mip replaced a complete image");
    }
}
#endif
void fullTiles() {
    // Include both whole 32x32-block tiles and multiple tiles per row.
    // Interleave linear and tiled reads to refill the reused face buffer
    // with different byte layouts at exactly the same allocation size.
    for (auto format : {OriginalBCFormat::bc1, OriginalBCFormat::bc3})
    for (unsigned dim : {128u, 1024u})
    for (unsigned endian : {0u, 1u, 2u, 3u})
    for (bool tiled : {true, false}) {
        NativeTexture fixture(format, dim, 1, tiled, true, endian);
        ColorImage decoded;
        require(!decodeWorldTextureImage(fixture.memory.data(), fixture.resource, decoded),
                "Full-tile texture rejected");
        require(original(decoded).levels == fixture.expected.levels, "Full-tile snapshot changed a block");
#if defined(_WIN32)
        ColorImage compact;
        require(!recoverWorldTextureImage(fixture.memory.data(), fixture.resource, compact) &&
                compact.blocksOnly && compact.worldValid() &&
                compact.originalBC.value->levels == fixture.expected.levels,
                "Direct recovery changed a full tile");
#endif
    }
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
#if defined(_WIN32)
    ColorImage recovered;
    require(!recoverWorldTextureImage(f.memory.data(),f.resource,recovered) && recovered.valid() &&
            !recovered.originalBC.value && recovered.pixels==swizzled.pixels && recovered.mips==swizzled.mips,
            "Component-remapped resource bypassed the RGBA fallback");
    OriginalBCTextureBuilder partial;
    partial.texture.width=partial.texture.height=8;partial.texture.faces=6;
    partial.texture.levels.resize(3);
    unsigned filled=0;
    const auto previous=originalBCTextureOwnedBytes();
    require(!partial.fill([&](unsigned,unsigned,std::span<uint8_t>){return ++filled<8;}) &&
            filled==8 && originalBCTextureOwnedBytes()==previous,"Failed cube face published or leaked a partial image");
#endif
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
#if defined(_WIN32)
void compactPrefix(OriginalBCFormat format, unsigned faces, std::shared_ptr<const ColorImage> full) {
    const auto packed = compactWorldImage(full);
    require(packed->blocksOnly && packed->worldValid(), "Missing compact prefix seed");
    TextureUpload retained(42, 4, 0, faces, packed, 1);
    require(!retained.error() && retained.ownedBytes() == packed->bytes(),
            "Retaining the old texture expanded the whole seed");
    for (unsigned mip = 1; mip < 4; ++mip) {
        const auto& expected = full->mips[mip - 1];
        const auto limit = expected.size() + (faces > 1 ? expected.size() / faces : 0);
        std::vector<uint8_t> pixels{42};
        require(!expandWorldMip(*packed, mip, pixels, limit - 1) && pixels.size() == 1 && pixels[0] == 42,
                "Partial mip decode exceeded its allocation budget");
        require(expandWorldMip(*packed, mip, pixels, limit) && pixels == expected,
                "Exact-fit compact mip expansion changed RGBA pixels");
        Upload changed(format, faces);
        // Every level differs from the seed, including the levels not being uploaded.
        for (unsigned level = 0; level < 4; ++level) {
            for (unsigned face = 0; face < faces; ++face) {
                auto* block = changed.memory.data() + changed.allocation(level, face) + 16;
                colorBlock(block + (format == OriginalBCFormat::bc1 ? 0 : 8), 0xf800, 0, 0);
            }
        }
        const auto reference = upload(changed, 0, full, mip);
        const auto merged = upload(changed, 0, packed, mip);
        require(merged->pixels != full->pixels && merged->pixels == reference->pixels &&
                merged->mips == reference->mips && original(*merged).levels == original(*reference).levels,
                "Compact prefix update did not preserve the original tail");
    }
    auto noProof = std::make_shared<ColorImage>(*packed);
    TextureUpload invalid(42, 4, 0, faces, noProof, 1);
    require(invalid.error() && !invalid.finish(Upload::resource) && !invalid.ownedBytes(),
            "Accepted a compact prefix seed without the original blocks");
}
#endif
void uploadAndPrefix() {
    for(auto format:{OriginalBCFormat::bc1,OriginalBCFormat::bc3})for(unsigned faces:{1u,6u}) {
        Upload f(format,faces);const auto full=upload(f,0);
        require(original(*full).levels==f.expected.levels,"Completed CImage upload changed original face/mip blocks");
#if defined(_WIN32)
        compactPrefix(format, faces, full);
#endif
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
#if defined(_WIN32)
        NativeTexture tex(OriginalBCFormat::bc3,64,1,true,true,3);
        ColorImage recovered,expected;
        require(!recoverWorldTextureImage(tex.memory.data(),tex.resource,recovered) &&
                !decodeWorldTextureImage(tex.memory.data(),tex.resource,expected) &&
                recovered.valid() && !recovered.originalBC.value &&
                recovered.pixels==expected.pixels && recovered.mips==expected.mips,
                "Exhausted block budget changed texture recovery");
#endif
    }
    require(originalBCTextureOwnedBytes()==0,"Original BC budget reservation leaked");
}
// BC3 alpha and both BC5 channels use the same interpolation and 3-bit selectors.
// Compare the public decoder to the scalar reference, including unaligned input.
void channelParity() {
    alignas(16) std::array<uint8_t, 17> storage{};
    auto* block = storage.data() + 1;
    auto compare = [&] {
        std::array<uint8_t, 64> expected{}, actual{};
        Bc5Detail::storeImageScalar(block, expected.data(), 4, 4);
        decodeBc5Rgba(block, actual.data(), 4, 4);
        require(actual == expected, "BC5 channel decode disagrees with scalar reference");
        for (unsigned i = 0; i < 64; i += 4) {
            expected[i + 3] = expected[i + 1];
            expected[i + 1] = expected[i + 2] = expected[i];
        }
        decodeBc5LumaAlpha(block, actual.data(), 4, 4);
        require(actual == expected, "BC5 luminance and alpha disagree with scalar channels");
    };
    // alphaBlock uses every entry twice. Reverse the endpoints for green.
    for (unsigned a = 0; a < 256; ++a) {
        for (unsigned b = 0; b < 256; ++b) {
            alphaBlock(block, uint8_t(a), uint8_t(b));
            alphaBlock(block + 8, uint8_t(b), uint8_t(a));
            compare();
        }
    }
    // Exercise every selector at each position, including byte crossings.
    // Set the other bits to opposite values to catch leakage between lanes.
    alphaBlock(block, 246, 8);
    alphaBlock(block + 8, 12, 232);
    for (unsigned i = 0; i < 16; ++i) {
        for (uint64_t value = 0; value < 8; ++value) {
            const uint64_t bits = value << (3 * i);
            for (unsigned byte = 0; byte < 6; ++byte) {
                block[2 + byte] = uint8_t(bits >> (8 * byte));
                block[10 + byte] = uint8_t(~bits >> (8 * byte));
            }
            compare();
        }
    }
}
void bc5ComponentViews() {
    // Both formats use 16 bytes per block. Reuse the layout fixture with
    // independent BC5 channel values in the two eight-byte halves.
    for (bool tiled : {false,true}) for (unsigned endian = 0; endian < 4; ++endian) {
        NativeTexture f(OriginalBCFormat::bc3, 64, 1, tiled, true, endian);
        be32(f.memory.data()+f.resource+32, (f.fetch[1]&~63u)|49u);
        for (unsigned swizzle : {0x400u,0xd10u,0x408u}) {
            be32(f.memory.data()+f.resource+40, swizzle);
            ColorImage world;
            require(!decodeWorldTextureImage(f.memory.data(),f.resource,world,0) &&
                    world.valid() && !world.originalBC.value && world.sourceCodec==49 &&
                    world.mips.size()+1==f.expected.levels.size(),"BC5 resource view rejected");
            for (unsigned mip=0;mip<f.expected.levels.size();++mip) {
                const unsigned side=64u>>mip;
                const auto& level=f.expected.levels[mip];
                const auto& observed=mip?world.mips[mip-1]:world.pixels;
                std::vector<uint8_t> ref(size_t(side)*side*4);
                Bc5Detail::storeImageScalar(level.data(),ref.data(),side,side);
                for (size_t i=0;i<ref.size();i+=4) {
                    const std::array<uint8_t,6> lanes{ref[i],ref[i+1],ref[i+2],ref[i+3],0,255};
                    for(unsigned c=0;c<4;++c)ref[i+c]=lanes[(swizzle>>(1+3*c))&7u];
                }
                require(observed==ref,"BC5 resource selectors or edge mips changed");
            }
        }
    }
    // Tight DXN upload, unaligned base and partial blocks on either edge.
    for(unsigned w:{1u,3u,4u,5u,9u,16u})for(unsigned h:{1u,2u,4u,7u,12u}) {
        constexpr unsigned address=64,pixels=129;
        const unsigned bytes=((w+3)/4)*((h+3)/4)*16;
        std::vector<uint8_t> data(pixels+bytes);
        auto* header=data.data()+address;
        be32(header,0x82097610);be32(header+8,pixels);be32(header+12,bytes);
        be32(header+16,w);be32(header+20,h);be32(header+28,2);
        be32(header+32,0x20000);be32(header+40,0x11000);
        for(unsigned i=0;i<bytes;++i)data[pixels+i]=uint8_t(i*29u+w*113u+h*53u);
        std::vector<uint8_t> ref(size_t(w)*h*4);
        Bc5Detail::storeImageScalar(data.data()+pixels,ref.data(),w,h);
        for(size_t i=0;i<ref.size();i+=4) {
            ref[i+3]=ref[i+1];
            ref[i+1]=ref[i+2]=ref[i];
        }
        ColorImage image;
        require(!decodeUploadImage(data.data(),address,pixels,image) && image.width==w && image.height==h &&
                image.sourceCodec==49 && image.pixels==ref,"DXN upload channels or partial edges changed");
        be32(header+12,bytes-1);
        require(decodeUploadImage(data.data(),address,pixels,image) && image.pixels==ref,
                "Truncated DXN upload modified the prior image");
    }
}
// Use all 65,536 RGB565 values at both endpoints. Every row contains all
// four color indices. Decode three scanlines at a time for a scalar reference.
void colorEndpointParity() {
    constexpr unsigned size = 1024;
    for (auto format : {OriginalBCFormat::bc1, OriginalBCFormat::bc3}) {
        Upload fixture(format);
        const unsigned stride = format == OriginalBCFormat::bc1 ? 8 : 16;
        const auto offset = fixture.allocation(0, 0);
        const unsigned bytes = 65536 * stride;
        fixture.memory.resize(offset + 16 + bytes);
        auto* base = fixture.memory.data();
        auto* header = base + fixture.image(0, 0);
        be32(header + 12, bytes + 16);
        be32(header + 16, size);
        be32(header + 20, size);
        le32(base + offset + 4, bytes);
        for (unsigned value = 0; value < 65536; ++value) {
            auto* block = base + offset + 16 + value * stride;
            if (stride == 16) alphaBlock(block, uint8_t(value), uint8_t(value >> 8));
            colorBlock(block + stride - 8, uint16_t(value), uint16_t(40503u * value + 47589u));
        }
        ColorImage full, cropped;
        require(!decodeColorImage(base, fixture.image(0, 0), full), "Full RGB565 image rejected");
        require(full.pixels.size() == size * size * 4, "Full RGB565 image size changed");
        for (unsigned right = 0; right < 4; ++right) {
            for (unsigned bottom = 0; bottom < 4; ++bottom) {
                if (!right && !bottom) continue;
                const auto w = size - right, h = size - bottom;
                be32(header + 16, w);
                be32(header + 20, h);
                require(!decodeColorImage(base, fixture.image(0, 0), cropped) && cropped.pixels.size() == w * h * 4,
                        "Cropped RGB565 image rejected");
                for (unsigned y = 0; y < h; ++y)
                    require(std::equal(cropped.pixels.begin() + y * w * 4, cropped.pixels.begin() + (y + 1) * w * 4,
                                       full.pixels.begin() + y * size * 4), "Cropped RGB565 row changed");
            }
        }
        // Even a single complete block row could now take the vector path.
        const unsigned rowBytes = (size / 4) * stride;
        be32(header + 16, size);
        be32(header + 20, 3);
        be32(header + 12, rowBytes + 16);
        le32(base + offset + 4, rowBytes);
        auto* first = base + offset + 16;
        for (unsigned y = 0; y < size; y += 4) {
            if (y) std::copy_n(first + (y / 4) * rowBytes, rowBytes, first);
            require(!decodeColorImage(base, fixture.image(0, 0), cropped) && cropped.pixels.size() == size * 3 * 4 &&
                    std::equal(cropped.pixels.begin(), cropped.pixels.end(), full.pixels.begin() + y * size * 4),
                    "Full RGB565 decoder differs from scalar rows");
        }
    }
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
int main(int argc,char** argv) {
    try {
        const bool rgba=argc==2 && std::string_view(argv[1])=="--rgba";
        require(captureOriginalBC()!=rgba,"Unexpected block capture mode");
#if defined(_WIN32)
        mipOutputIndependence();
#endif
        nativeLayouts();
        channelParity();
        bc5ComponentViews();
        colorEndpointParity();
        if(rgba)return 0;
        fullTiles();fallbackAndCopy();uploadAndPrefix();paletteAndAlpha();budgetFallback();
        require(originalBCTextureOwnedBytes()==0,"Original BC ownership remained after all fixtures");
        std::puts("OriginalBC: owned blocks, completed uploads, immutable prefix merges, copy/move and CPU palette proof passed.");return 0;
    } catch(const std::exception& error) {std::fprintf(stderr,"OriginalBC: %s\n",error.what());return 1;}
}
