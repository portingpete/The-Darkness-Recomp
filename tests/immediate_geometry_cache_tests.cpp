#include "renderer/engine/world_mesh.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>

using namespace DarkRecomp::Native;
namespace {
void require(bool condition,const char* message) {if(!condition)throw std::runtime_error(message);}
void put(uint8_t* p,uint32_t word) {for(unsigned i=0;i<4;++i)p[i]=uint8_t(word>>(24-i*8));}
struct Fixture {
    static constexpr unsigned descriptor=64,positions=256,uv=32768,indexBytes=65536;
    std::vector<uint8_t> memory=std::vector<uint8_t>(131072);
    Fixture() {
        put(memory.data()+descriptor,4u<<16);
        put(memory.data()+descriptor+4,positions);
        indices({0,1,2,0,2,3});
        quad(0);
    }
    void indices(std::array<uint16_t,6> values) {
        for(unsigned i=0;i<values.size();++i) {
            memory[indexBytes+i*2]=uint8_t(values[i]>>8);
            memory[indexBytes+i*2+1]=uint8_t(values[i]);
        }
    }
    void quad(uint32_t xMantissa) {
        // Both valid Float3 quads have the same leading two bytes of every
        // float. Only mantissa bytes change, exposing the former word-hash
        // bucket collision without relying on timing or hash internals.
        const uint32_t words[4][3]{{0x3f800000+xMantissa,0x3f800000,0x3f000000},
            {0x3f800000+xMantissa,0x3f800100,0x3f000000},
            {0x3f800100+xMantissa,0x3f800100,0x3f000000},
            {0x3f800100+xMantissa,0x3f800000,0x3f000000}};
        for(unsigned v=0;v<4;++v)for(unsigned lane=0;lane<3;++lane)
            put(memory.data()+positions+v*12+lane*4,words[v][lane]);
    }
    StoredDraw capture() {
        StoredDraw result;
        require(snapshotImmediateWorldGeometry(memory.data(),descriptor,indexBytes,6,{},result),
                "Valid immediate geometry was rejected");
        return result;
    }
    void texcoords(unsigned slot) {
        for(unsigned n=0;n<8;++n) {put(memory.data()+descriptor+8+n*4,0);memory[descriptor+40+n]=0;}
        put(memory.data()+descriptor+8+slot*4,uv);memory[descriptor+40+slot]=2;
        for(unsigned v=0;v<4;++v)for(unsigned c=0;c<2;++c)
            put(memory.data()+uv+v*8+c*4,std::bit_cast<uint32_t>(float((v+c)%2)));
    }
};
void alternatingSnapshots() {
    Fixture f;
    const auto first=f.capture();
    f.quad(0x80);
    const auto second=f.capture();
    require(first.vertices!=second.vertices && first.vertices->vertices!=second.vertices->vertices,
            "Distinct owned mantissa bytes were conflated");
    const auto before=immediateGeometryCachePerformance();
    for(unsigned pass=0;pass<32;++pass) {
        f.quad(pass%2?0x80:0);
        const auto result=f.capture();
        require(result.vertices==(pass%2?second.vertices:first.vertices),
                "Alternating repeated Float3 quads lost immutable identity");
        require(result.indices==first.indices,"Repeated triangle indices lost immutable identity");
    }
    const auto after=immediateGeometryCachePerformance();
    require(after.hits-before.hits==64 && after.misses==before.misses,
            "Repeated vertices and indices must both hit without fresh snapshot misses");
}
void layoutAndIndices() {
    Fixture f;
    const auto first=f.capture();
    f.indices({0,2,1,0,3,2});
    const auto reordered=f.capture();
    require(reordered.vertices==first.vertices && reordered.indices!=first.indices &&
            reordered.indices->indices==std::vector<uint16_t>({0,2,1,0,3,2}),
            "Changed index order was conflated or unnecessarily replaced the vertex snapshot");
    require(f.capture().indices==reordered.indices,"Repeated reordered indices missed retention");
    f.texcoords(0);
    const auto uv0=f.capture();
    require(uv0.vertices!=first.vertices && uv0.vertices->stride==20 && uv0.vertices->formats[1]==2,
            "Changing stride and adding UV data reused the prior position-only layout");
    f.texcoords(1);
    const auto uv1=f.capture();
    require(uv1.vertices->vertices==uv0.vertices->vertices && uv1.vertices->stride==uv0.vertices->stride &&
            uv1.vertices!=uv0.vertices && uv1.vertices->formats[1]==0 && uv1.vertices->formats[2]==2,
            "Identical bytes in different semantic slots were conflated");
    require(f.capture().vertices==uv1.vertices,"Repeated semantic layout missed retention");
}
void oversizedDoesNotEnterCache() {
    Fixture f;
    put(f.memory.data()+Fixture::descriptor,1366u<<16); // Float3 bytes exceed 16 KiB.
    const auto before=immediateGeometryCachePerformance();
    const auto first=f.capture(),second=f.capture();
    const auto after=immediateGeometryCachePerformance();
    require(first.vertices->bytes()>16384 && first.vertices!=second.vertices,
            "Oversized immediate data entered the bounded small-snapshot cache");
    require(after.oversize-before.oversize==2,"Oversized capture counters did not describe both bypasses");
}
} // namespace
int main() {
    try {
        alternatingSnapshots();layoutAndIndices();oversizedDoesNotEnterCache();
        printImmediateGeometryCachePerformance();
        std::puts("Immediate geometry cache: alternating mantissas, exact layouts/indices and size bound passed.");
        return 0;
    } catch(const std::exception& error) {
        std::fprintf(stderr,"Immediate geometry cache: %s\n",error.what());return 1;
    }
}
