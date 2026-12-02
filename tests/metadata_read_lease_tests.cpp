#include "runtime/native/runtime.h"
#include "renderer/engine/engine_vertex_program.h"
#include "renderer/engine/stored_geometry.h"
#include <windows.h>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
using namespace DarkRecomp::Native;
namespace {
void require(bool value,const char* message) {if(!value)throw std::runtime_error(message);}
bool requested(const char* name) {const auto* value=std::getenv(name);return value && !std::strcmp(value,"1");}
constexpr uint32_t context=0x82A69B00,modeAddress=0x82A5CD88,modeCounts=0x82A5CDF4;
struct Fixture {
    Memory memory;
    uint32_t slab=0,device=0,matrix=0,record=0,stack=0,declaration=0,binding=0;
    uint32_t table=0,manager=0,validity=0,resource=0;
    static constexpr uint32_t id=37,vb=0x45000000,ib=0x45001000;
    EngineVertexProgramKey key{};
    std::array<uint8_t,4096> bank{};
    Fixture() {
        require(memory.allocate(0x14000,0x1000,0x82A5C000,0x82A70000)==0x82A5C000,"metadata global fixture allocation");
        slab=memory.allocate(0x10000,0x1000,0x10000000,0x30000000);
        require(slab!=0,"metadata fixture allocation");
        device=slab;matrix=slab+0x4000;record=slab+0x5000;stack=slab+0x6400;
        declaration=slab+0x7000;table=slab+0x8000;manager=slab+0x9000;
        validity=slab+0xA000;resource=slab+0xB000;binding=slab+0xC000;
        const auto& modes=engineVertexModes();
        for(unsigned i=0;i<modes.size();++i) {
            memory.write32(modeAddress+i*4,modes[i].flags);
            memory.base()[modeCounts+i]=modes[i].reservation;
        }
        EngineVertexProgramInput input;
        input.declarationFlags=0x400;input.rendererFlags=0x80000;
        input.declarationAddress=declaration;input.modes.fill(4);
        memory.write32(context+8224,matrix);memory.write32(context+8232,0);
        memory.write32(matrix+656,0);memory.write32(matrix+660,input.modelFlags);
        memory.write32(context+16420,input.declarationFlags);
        memory.write32(context+16428,input.conversionMask);
        memory.write32(context+16528,declaration);
        memory.write32(context+17180,input.rendererFlags);
        memory.write32(context+17184,input.enabledCoordinates);
        memory.write32(context+16988,input.materialFlags);
        std::memcpy(memory.base()+context+16944,input.modes.data(),input.modes.size());
        std::memcpy(memory.base()+context+16952,input.coordinateSources.data(),input.coordinateSources.size());
        require(buildEngineVertexProgramKey(input,key),"metadata expected descriptor key");
        for(unsigned i=0;i<key.size();++i) {
            memory.write32(stack-224+i*4,key[i]);memory.write32(record+16+i*4,key[i]);
            if(i)memory.write32(stack-192+(i-1)*4,key[i]);
        }
        memory.write32(record+8,binding);memory.write32(context+15748,device);
        memory.write32(context+17188,record);memory.write32(device+12688,binding);
        for(unsigned i=0;i<bank.size()/4;++i)memory.write32(device+1920+i*4,0x3f800000u+i);
        std::memcpy(bank.data(),memory.base()+device+1920,bank.size());
        memory.write32(context+16636,table);memory.write32(context+160,manager);
        memory.write32(manager+24,validity);memory.write32(table+(id+1)*4,resource);
        memory.base()[validity+id]=1;
        memory.write32(resource+48,vb);memory.write32(resource+88,ib);
        memory.base()[resource+92]=uint8_t(id>>8);memory.base()[resource+93]=uint8_t(id);
        memory.base()[resource+94]=0;memory.base()[resource+95]=1;memory.base()[resource+96]=12;
    }
    bool retained() {
        retainCompletedVertexBinding(memory.base(),stack);
        std::optional<EngineVertexBindingSnapshot> captured;
        if(!captureEngineVertexBindings(memory.base(),captured))return false;
        require(captured && captured->key==key && captured->deviceAddress==device &&
            captured->recordAddress==record && captured->bindingAddress==binding &&
            captured->descriptorAddress==stack-192 && captured->matrixAddress==matrix+16 &&
            captured->constantBytes==bank,"actual retained binding preserves complete owned state/bytes");
        return true;
    }
    bool publish(StoredGeometryCache& cache) {
        auto upload=cache.begin(memory.base(),resource);
        if(!upload.geometry)return false;
        auto& g=*upload.geometry;
        g.stride=12;g.vertexCount=3;g.formats[0]=3;g.vertices.resize(36,0);
        g.indices={0,1,2};g.maximumIndex=2;
        return cache.finish(std::move(upload),memory.base());
    }
    void check(const StoredDraw& draw) {
        if(!draw)return;
        require(draw.vertices->id==id && draw.indices->id==id && draw.vertices->stride==12 &&
            draw.vertices->vertexCount==3 && draw.vertices->vertices==std::vector<uint8_t>(36,0) &&
            draw.indices->indices==std::vector<uint16_t>({0,1,2}) && draw.indexCount==3,
            "actual live metadata helper cannot publish stale/partial geometry");
    }
};
void retainedContract(Fixture& f) {
    require(f.retained(),"actual retained binding positive control");
    f.memory.write32(f.stack-224+20,f.key[5]^1);
    require(!f.retained(),"retained helper still verifies original stack key");
    f.memory.write32(f.stack-224+20,f.key[5]);
    f.memory.write32(f.device+12688,f.binding+16);
    require(!f.retained(),"retained helper still verifies active binding");
    f.memory.write32(f.device+12688,f.binding);
    f.memory.base()[modeCounts]^=1;
    require(!f.retained(),"retained helper still verifies complete immutable-mode source");
    f.memory.base()[modeCounts]^=1;
    DWORD old=0;
    require(VirtualProtect(f.memory.base()+0x82A5C000,4096,PAGE_READWRITE|PAGE_GUARD,&old),"retained logical guard setup");
    require(!f.retained(),"retained metadata lease cannot bypass logical guard");
    require(VirtualProtect(f.memory.base()+0x82A5C000,4096,PAGE_READWRITE,&old),"retained guard restore");
    std::atomic<bool> writerOk{true};
    std::thread writer([&] {
        DWORD previous=0;
        for(unsigned i=0;i<750;++i) {
            if(!VirtualProtect(f.memory.base()+0x82A5C000,4096,PAGE_NOACCESS,&previous) ||
               !VirtualProtect(f.memory.base()+0x82A5C000,4096,PAGE_READWRITE,&previous))writerOk=false;
        }
    });
    std::exception_ptr failure;
    try {for(unsigned i=0;i<1000;++i)f.retained();}catch(...){failure=std::current_exception();}
    writer.join();
    if(failure)std::rethrow_exception(failure);
    require(writerOk && f.retained(),"retained helper survives protection writers and recovers without stale TLS state");
}
void resourceContract(Fixture& f) {
    StoredGeometryCache cache;
    require(f.publish(cache),"actual live helper publishes completed resource");
    auto draw=cache.draw(f.memory.base(),f.id,f.id,0,3,f.ib);require(bool(draw),"actual live draw positive control");f.check(draw);
    require(bool(cache.vertexStream(f.memory.base(),f.id,f.vb)),"actual live vertexStream positive control");
    f.memory.base()[f.validity+f.id]=0;
    require(!cache.draw(f.memory.base(),f.id,f.id,0,3,f.ib) && !cache.vertexStream(f.memory.base(),f.id,f.vb),
        "live helper rereads validity flags despite mapping lease/cache");
    f.memory.base()[f.validity+f.id]=1;
    f.memory.write32(f.table+(f.id+1)*4,0);
    require(!cache.draw(f.memory.base(),f.id,f.id,0,3,f.ib),"live helper still checks resource table identity");
    f.memory.write32(f.table+(f.id+1)*4,f.resource);
    require(!cache.draw(f.memory.base(),f.id,f.id,0,3,f.ib+4),"live helper preserves bound index object validation");
    DWORD old=0;
    require(VirtualProtect(f.memory.base()+f.validity,4096,PAGE_READWRITE|PAGE_GUARD,&old),"live logical guard setup");
    require(!cache.draw(f.memory.base(),f.id,f.id,0,3,f.ib) && !cache.vertexStream(f.memory.base(),f.id,f.vb),
        "actual live helpers reject4KB guard despite readable neighboring host pages");
    require(VirtualProtect(f.memory.base()+f.validity,4096,PAGE_READWRITE,&old),"live guard restore");
    std::atomic<bool> writerOk{true};
    std::thread writer([&] {
        DWORD previous=0;
        for(unsigned i=0;i<1000;++i) {
            if(!VirtualProtect(f.memory.base()+f.validity,4096,PAGE_NOACCESS,&previous) ||
               !VirtualProtect(f.memory.base()+f.validity,4096,PAGE_READWRITE,&previous))writerOk=false;
        }
    });
    // finish() calls live() under its cache mutex, while draw() calls it
    // between mutex phases. An overly broad mapping lease creates a real
    // cache/mapping/writer lock inversion in this three-thread workload.
    std::thread publisher([&] {for(unsigned i=0;i<350;++i)(void)f.publish(cache);});
    std::exception_ptr failure;
    try {for(unsigned i=0;i<1500;++i)f.check(cache.draw(f.memory.base(),f.id,f.id,0,3,f.ib));}
    catch(...){failure=std::current_exception();}
    publisher.join();writer.join();
    if(failure)std::rethrow_exception(failure);
    require(writerOk && f.publish(cache),"actual cache/mapping/protection paths finish and recover");
    draw=cache.draw(f.memory.base(),f.id,f.id,0,3,f.ib);require(bool(draw),"fresh resource survives concurrent replacement");f.check(draw);
}
}
int main() {
    try {
        const bool expected=requested("DARK_MAC_EXTRA_METADATA_LEASES") && requested("DARK_MAC_BATCH_GUEST_READS");
        require(DarkMacExtraMetadataLeasesEnabled()==expected,"extra metadata policy requires exact opt-in plus batch reads");
        const char* original=std::getenv("DARK_MAC_EXTRA_METADATA_LEASES");
        const bool hadOriginal=original!=nullptr;
        const std::string saved=original?original:"";
        setenv("DARK_MAC_EXTRA_METADATA_LEASES",expected?"0":"1",1);
        require(DarkMacExtraMetadataLeasesEnabled()==expected,"extra metadata policy is process fixed");
        if(hadOriginal)setenv("DARK_MAC_EXTRA_METADATA_LEASES",saved.c_str(),1);else unsetenv("DARK_MAC_EXTRA_METADATA_LEASES");
        Fixture fixture;retainedContract(fixture);resourceContract(fixture);
        std::printf("Actual metadata helpers passed (extraLeases=%u).\n",unsigned(expected));return 0;
    }catch(const std::exception& error){std::fprintf(stderr,"Metadata lease helper: %s\n",error.what());return 1;}
}
