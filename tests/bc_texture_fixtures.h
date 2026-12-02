#pragma once
#include "renderer/engine/original_bc_texture.h"
#include "renderer/engine/simple_mesh.h"
#include "renderer/engine/texture_mip_layout.h"
#include <array>
#include <cstring>
#include <stdexcept>

namespace DarkRecomp::BCTextureFixtures {
inline void require(bool condition,const char* message) {if(!condition)throw std::runtime_error(message);}
inline void be32(uint8_t* p,uint32_t n) {for(unsigned i=0;i<4;++i)p[i]=uint8_t(n>>(24-i*8));}
inline void le32(uint8_t* p,uint32_t n) {for(unsigned i=0;i<4;++i)p[i]=uint8_t(n>>(i*8));}
inline void colorBlock(uint8_t* p,uint16_t a,uint16_t b,uint32_t indices=0xe4e4e4e4u) {
    p[0]=uint8_t(a);p[1]=uint8_t(a>>8);p[2]=uint8_t(b);p[3]=uint8_t(b>>8);le32(p+4,indices);
}
inline void alphaBlock(uint8_t* p,uint8_t a,uint8_t b) {
    p[0]=a;p[1]=b;uint64_t indices=0;
    for(unsigned i=0;i<16;++i)indices|=uint64_t(i%8)<<(i*3);
    for(unsigned i=0;i<6;++i)p[2+i]=uint8_t(indices>>(i*8));
}
// Deliberately vary faces, mip levels, blocks and palette/index patterns, so
// an axis swap, wrong face stride or rebased mip cannot pass as a flat color.
inline std::vector<uint8_t> faceBlocks(OriginalBCFormat format,unsigned width,unsigned height,
                                      unsigned face,unsigned mip) {
    const unsigned bytes=format==OriginalBCFormat::bc1?8:16,bw=(width+3)/4,bh=(height+3)/4;
    std::vector<uint8_t> result(size_t(bw)*bh*bytes);
    for(unsigned y=0;y<bh;++y)for(unsigned x=0;x<bw;++x) {
        auto* p=result.data()+(size_t(y)*bw+x)*bytes;
        const unsigned salt=face*31+mip*17+y*7+x*3;
        const uint16_t a=uint16_t(0xf800u|((salt&63)<<5)|(salt&31)),b=uint16_t((salt*257u)&0x7ffu);
        if(bytes==16)alphaBlock(p,uint8_t(251-(salt%32)),uint8_t(salt%32));
        colorBlock(p+(bytes==16?8:0),a,b,0xe4e4e4e4u^(salt*0x01010101u));
    }
    return result;
}

struct NativeTexture {
    static constexpr uint32_t resource=64,baseAddress=0x1000,mipAddress=0x200000;
    std::vector<uint8_t> memory=std::vector<uint8_t>(4*1024*1024);
    uint32_t fetch[6]{};
    OriginalBCTexture expected;
    NativeTexture(OriginalBCFormat format,unsigned dimension,unsigned faces,bool tiled,bool packed,unsigned endian,
                  unsigned firstMip=0,uint32_t selectors=0xd10u,int exponent=0) {
        expected.format=format;expected.width=expected.height=dimension;expected.faces=faces;expected.firstMip=firstMip;
        const unsigned last=std::bit_width(dimension)-1,pitch=(std::max)(128u,dimension);
        expected.levels.resize(last+1);
        fetch[0]=(tiled?0x80000002u:2u)|((pitch/32)<<22);
        fetch[1]=baseAddress|unsigned(format)|(endian<<6);
        fetch[2]=(dimension-1)|((dimension-1)<<13)|(faces==6?5u<<26:0);
        fetch[3]=selectors|((unsigned(exponent)&63u)<<13);fetch[4]=last<<6;
        fetch[5]=mipAddress|(faces==6?0x600u:0x200u)|(packed?0x800u:0);
        for(unsigned i=0;i<6;++i)be32(memory.data()+resource+28+i*4,fetch[i]);
        const unsigned swap=endian==1?1:endian==2?3:endian==3?2:0;
        for(unsigned mip=0;mip<=last;++mip) {
            TextureMipLayout layout;require(!getTextureMipLayout(fetch,0,mip,layout),"Native BC fixture layout rejected");
            for(unsigned face=0;face<faces;++face) {
                const auto raw=faceBlocks(format,layout.width,layout.height,face,mip);
                if(mip>=firstMip)expected.levels[mip].insert(expected.levels[mip].end(),raw.begin(),raw.end());
                const uint64_t start=uint64_t(layout.allocationAddress)+layout.surfaceOffsetBytes+
                                     uint64_t(face)*layout.faceStrideBytes;
                require(start+layout.faceStrideBytes<=memory.size(),"Native BC fixture exceeded its fixed memory bound");
                for(unsigned y=0;y<layout.blocksHigh;++y)for(unsigned x=0;x<layout.blocksWide;++x) {
                    const unsigned sx=x+layout.originBlockX,sy=y+layout.originBlockY;
                    const unsigned offset=tiled?Native::worldTextureTiledOffset(sx,sy,layout.pitchBlocks,layout.bytesPerBlock):
                        sy*layout.rowPitchBytes+sx*layout.bytesPerBlock;
                    for(unsigned lane=0;lane<layout.bytesPerBlock;++lane)
                        memory[size_t(start)+((offset+lane)^swap)]=raw[(size_t(y)*layout.blocksWide+x)*layout.bytesPerBlock+lane];
                }
            }
        }
        require(expected.valid(),"Native BC fixture expected block chain is invalid");
    }
};

struct Upload {
    static constexpr uint32_t resource=64;
    std::vector<uint8_t> memory=std::vector<uint8_t>(1024*1024);
    OriginalBCTexture expected;
    uint32_t image(unsigned mip,unsigned face) const {return 0x1000+(mip*expected.faces+face)*64;}
    uint32_t allocation(unsigned mip,unsigned face) const {return 0x10000+(mip*expected.faces+face)*0x2000;}
    Upload(OriginalBCFormat format,unsigned faces=1) {
        expected.format=format;expected.width=expected.height=8;expected.faces=faces;expected.levels.resize(4);
        const uint32_t fetch[6]{2|(4u<<22),0x90000u|unsigned(format)|(1u<<6),
            7u|(7u<<13)|(faces==6?5u<<26:0),0xd10u,3u<<6,0xb0000u|(faces==6?0x600u:0x200u)};
        for(unsigned i=0;i<6;++i)be32(memory.data()+resource+28+i*4,fetch[i]);
        for(unsigned mip=0;mip<4;++mip)for(unsigned face=0;face<faces;++face) {
            const unsigned w=(std::max)(1u,8u>>mip);const auto blocks=faceBlocks(format,w,w,face,mip);
            expected.levels[mip].insert(expected.levels[mip].end(),blocks.begin(),blocks.end());
            auto* h=memory.data()+image(mip,face);const auto at=allocation(mip,face);
            be32(h,0x82097610);be32(h+8,at);be32(h+12,uint32_t(blocks.size()+16));
            be32(h+16,w);be32(h+20,w);be32(h+28,4);be32(h+32,0x800);be32(h+40,0x5014);
            auto* s=memory.data()+at;le32(s,format==OriginalBCFormat::bc1?0:4);
            le32(s+4,uint32_t(blocks.size()));le32(s+12,16);
            std::memcpy(s+16,blocks.data(),blocks.size());
        }
    }
};
} // namespace DarkRecomp::BCTextureFixtures
