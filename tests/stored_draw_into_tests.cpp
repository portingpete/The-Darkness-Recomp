#include "renderer/engine/stored_geometry.h"
#include "runtime/native/runtime.h"
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

using namespace DarkRecomp::Native;
namespace {
void require(bool value,const char* message) {if(!value)throw std::runtime_error(message);}
bool requested() {
    const auto* value=std::getenv("DARK_MAC_STORED_DRAW_INTO");
    return value && !std::strcmp(value,"1");
}
bool sameTransform(const EngineTransformSnapshot& a,const EngineTransformSnapshot& b) {
    return a.matrixAddress==b.matrixAddress && a.deviceAddress==b.deviceAddress &&
        a.input.modelView==b.input.modelView && a.input.projection==b.input.projection &&
        a.constants.vectors==b.constants.vectors && a.originalComparison==b.originalComparison;
}
void sameDraw(const StoredDraw& actual,const StoredDraw& expected) {
    require(actual.vertices==expected.vertices && actual.indices==expected.indices &&
        actual.firstIndex==expected.firstIndex && actual.indexCount==expected.indexCount &&
        actual.transforms.has_value()==expected.transforms.has_value() &&
        actual.vertexBindings.has_value()==expected.vertexBindings.has_value(),
        "member-aware handoff changed owners, draw range or optional engagement");
    if(actual.transforms)require(sameTransform(*actual.transforms,*expected.transforms),"transform payload changed");
    if(actual.vertexBindings)require(*actual.vertexBindings==*expected.vertexBindings,"binding state or complete 4096-byte bank changed");
}
StoredDraw populated(unsigned mask,unsigned seed) {
    StoredDraw value;
    auto vertices=std::make_shared<StoredGeometry>(),indices=std::make_shared<StoredGeometry>();
    vertices->id=seed;vertices->vertices={uint8_t(seed),uint8_t(seed+1)};
    indices->id=seed+1;indices->indices={2,1,0};
    value.vertices=std::move(vertices);value.indices=std::move(indices);
    value.firstIndex=seed+7;value.indexCount=seed+11;
    if(mask&1) {
        auto& t=value.transforms.emplace();
        t.matrixAddress=seed+0x100;t.deviceAddress=seed+0x200;t.originalComparison=TransformComparison::different;
        for(unsigned row=0;row<4;++row)for(unsigned col=0;col<4;++col) {
            t.input.modelView[row][col]=float(seed+row*4+col)/16;
            t.input.projection[row][col]=-float(seed+row*4+col)/8;
        }
        for(unsigned row=0;row<8;++row)for(unsigned col=0;col<4;++col)
            t.constants.vectors[row][col]=float(seed+row*4+col)/32;
    }
    if(mask&2) {
        auto& b=value.vertexBindings.emplace();
        for(unsigned i=0;i<b.key.size();++i)b.key[i]=seed+0x300+i*11;
        b.deviceAddress=seed+0x400;b.recordAddress=seed+0x500;b.bindingAddress=seed+0x600;
        b.matrixAddress=seed+0x700;b.descriptorAddress=seed+0x800;
        std::array<uint8_t,80> descriptor{};
        for(unsigned i=0;i<descriptor.size();++i)descriptor[i]=uint8_t(seed+i*19);
        b.descriptor=decodeEngineVertexDescriptor(descriptor);
        for(unsigned i=0;i<b.constantBytes.size();++i)b.constantBytes[i]=uint8_t(seed+i*37+(i>>8));
    }
    return value;
}
void moveContract() {
    static_assert(std::is_aggregate_v<StoredDraw>,"legacy aggregate construction must remain available");
    static_assert(std::is_nothrow_move_constructible_v<EngineTransformSnapshot>);
    static_assert(std::is_nothrow_move_constructible_v<EngineVertexBindingSnapshot>);
    // Standard member-wise move assignment is the independent contract for
    // both engagement transitions and the state left in the moved source.
    for(unsigned sourceMask=0;sourceMask<4;++sourceMask)for(unsigned targetMask=0;targetMask<4;++targetMask) {
        auto source=populated(sourceMask,47+sourceMask),target=populated(targetMask,91+targetMask);
        auto referenceSource=source,referenceTarget=target;
        referenceTarget=std::move(referenceSource);
        target.replaceWith(std::move(source));
        sameDraw(target,referenceTarget);sameDraw(source,referenceSource);
        auto unchanged=target;
        target.replaceWith(std::move(target));sameDraw(target,unchanged);
    }
    auto value=populated(3,37);
    value.replaceWith({});sameDraw(value,StoredDraw{});
}
void lifetimeContract() {
    auto old=populated(3,1),source=populated(3,2);
    const std::weak_ptr<const StoredGeometry> oldV=old.vertices,oldI=old.indices;
    const std::weak_ptr<const StoredGeometry> newV=source.vertices,newI=source.indices;
    const auto bytes=source.vertexBindings->constantBytes;
    old.replaceWith(std::move(source));
    require(oldV.expired() && oldI.expired() && !newV.expired() && !newI.expired(),
        "replacing output must release previous owners and retain new owners");
    require(!source.vertices && !source.indices && source.vertexBindings.has_value(),"moved source optional semantics changed");
    source.vertexBindings->constantBytes.fill(0);
    require(old.vertexBindings->constantBytes==bytes,"handoff retained a pointer to source snapshot storage");
    auto submitted=old;
    old.replaceWith({});
    require(!newV.expired() && !newI.expired() && submitted.vertexBindings->constantBytes==bytes,
        "clearing capture must preserve independent submitted ownership");
    submitted.replaceWith({});
    require(newV.expired() && newI.expired(),"last submitted owner must release geometry");
}
constexpr uint32_t context=0x82A69B00,modeAddress=0x82A5CD88,modeCounts=0x82A5CDF4;
struct Fixture {
    Memory memory;
    uint32_t slab=0,device=0,matrix=0,record=0,stack=0,declaration=0,table=0,manager=0,validity=0,binding=0;
    static constexpr uint32_t firstId=37,secondId=38,vb=0x45000000,ib=0x45001000;
    std::array<uint8_t,4096> bank{};
    EngineVertexProgramKey key{};
    Fixture() {
        require(memory.allocate(0x14000,0x1000,0x82A5C000,0x82A70000)==0x82A5C000,"draw fixture globals");
        slab=memory.allocate(0x10000,0x1000,0x10000000,0x30000000);require(slab!=0,"draw fixture allocation");
        device=slab;matrix=slab+0x4000;record=slab+0x5000;stack=slab+0x6400;
        declaration=slab+0x7000;table=slab+0x8000;manager=slab+0x9000;validity=slab+0xA000;binding=slab+0xC000;
        const auto& modes=engineVertexModes();
        for(unsigned i=0;i<modes.size();++i) {
            memory.write32(modeAddress+i*4,modes[i].flags);memory.base()[modeCounts+i]=modes[i].reservation;
        }
        EngineVertexProgramInput input;
        input.declarationFlags=0x400;input.rendererFlags=0x80000;input.declarationAddress=declaration;input.modes.fill(4);
        memory.write32(context+8224,matrix);memory.write32(context+8232,0);
        memory.write32(matrix+656,0);memory.write32(matrix+660,input.modelFlags);
        memory.write32(context+16420,input.declarationFlags);memory.write32(context+16428,input.conversionMask);
        memory.write32(context+16528,declaration);memory.write32(context+17180,input.rendererFlags);
        memory.write32(context+17184,input.enabledCoordinates);memory.write32(context+16988,input.materialFlags);
        std::memcpy(memory.base()+context+16944,input.modes.data(),input.modes.size());
        std::memcpy(memory.base()+context+16952,input.coordinateSources.data(),input.coordinateSources.size());
        require(buildEngineVertexProgramKey(input,key),"draw fixture original key");
        for(unsigned i=0;i<key.size();++i) {
            memory.write32(stack-224+i*4,key[i]);memory.write32(record+16+i*4,key[i]);
            if(i)memory.write32(stack-192+(i-1)*4,key[i]);
        }
        memory.write32(record+8,binding);memory.write32(context+15748,device);
        memory.write32(context+17188,record);memory.write32(device+12688,binding);
        for(unsigned i=0;i<bank.size();++i)memory.base()[device+1920+i]=uint8_t(i*41+(i>>7));
        std::memcpy(bank.data(),memory.base()+device+1920,bank.size());
        memory.write32(context+16636,table);memory.write32(context+160,manager);memory.write32(manager+24,validity);
        retainCompletedVertexBinding(memory.base(),stack);
    }
    uint32_t resource(unsigned id) const {return slab+0xB000+(id-firstId)*128;}
    bool publish(StoredGeometryCache& cache,unsigned id,unsigned vertices=4) {
        const auto address=resource(id);
        std::memset(memory.base()+address,0,108);
        memory.write32(address+48,vb);memory.write32(address+88,ib);
        memory.base()[address+92]=uint8_t(id>>8);memory.base()[address+93]=uint8_t(id);
        memory.base()[address+94]=0;memory.base()[address+95]=2;memory.base()[address+96]=12;
        memory.write32(table+(id+1)*4,address);memory.base()[validity+id]=1;
        auto upload=cache.begin(memory.base(),address);
        if(!upload.geometry)return false;
        auto& g=*upload.geometry;g.stride=12;g.vertexCount=vertices;g.formats[0]=3;
        g.vertices.resize(vertices*12);
        for(unsigned i=0;i<g.vertices.size();++i)g.vertices[i]=uint8_t(id+i*13);
        g.indices={0,1,2,1,3,2};g.maximumIndex=3;
        return cache.finish(std::move(upload),memory.base());
    }
    void compare(StoredGeometryCache& cache,const StoredDrawRequest& request,uint32_t caller,uint32_t primitive,
                 uint32_t baseVertex,uint32_t first,uint32_t count,uint32_t boundVertex,uint32_t boundIndex,bool expected) {
        auto legacy=populated(3,123),direct=legacy;
        const auto before=cache.stats();
        legacy=request.resolve(cache,memory.base(),caller,primitive,baseVertex,first,count,boundVertex,boundIndex);
        const auto between=cache.stats();
        const bool success=request.resolveInto(cache,memory.base(),caller,primitive,baseVertex,first,count,boundVertex,boundIndex,direct);
        const auto after=cache.stats();
        require(success==expected && bool(legacy)==expected,"direct resolve acceptance differs from original checks");
        sameDraw(direct,legacy);
        require(between.matchedDraws-before.matchedDraws==after.matchedDraws-between.matchedDraws &&
            between.missingDraws-before.missingDraws==after.missingDraws-between.missingDraws &&
            between.invalidDraws-before.invalidDraws==after.invalidDraws-between.invalidDraws,
            "direct resolve bypassed or repeated live/range validation");
        if(!expected) {sameDraw(direct,StoredDraw{});return;}
        require(!direct.transforms && !direct.vertexBindings,"cache resolve must leave capture snapshots disengaged");
        require(captureEngineVertexBindings(memory.base(),legacy.vertexBindings) &&
            captureEngineVertexBindings(memory.base(),direct.vertexBindings),"actual post-resolve binding capture");
        sameDraw(direct,legacy);
        require(direct.vertexBindings->constantBytes==bank && direct.vertexBindings->key==key &&
            direct.vertexBindings->deviceAddress==device && direct.vertexBindings->bindingAddress==binding,
            "actual final binding must preserve full independent original payload");
        memory.base()[device+1920+4095]^=0x80;
        require(direct.vertexBindings->constantBytes==bank && legacy.vertexBindings->constantBytes==bank,
            "published final binding retained mutable guest bytes");
        std::optional<EngineVertexBindingSnapshot> reread;
        require(captureEngineVertexBindings(memory.base(),reread) && reread->constantBytes[4095]==uint8_t(bank[4095]^0x80),
            "handoff experiment must not cache or skip later guest-byte captures");
        memory.base()[device+1920+4095]^=0x80;
    }
};
void resolveContract() {
    Fixture f;StoredGeometryCache cache;
    require(f.publish(cache,f.firstId) && f.publish(cache,f.secondId),"actual completed geometry publication");
    const auto whole=StoredDrawRequest::whole(f.firstId);
    const StoredDrawRequest subset{f.firstId,f.secondId,1,3};
    auto check=[&](const StoredDrawRequest& request,uint32_t caller,uint32_t primitive,uint32_t baseVertex,
                   uint32_t first,uint32_t count,uint32_t boundVertex,uint32_t boundIndex,bool accepted) {
        f.compare(cache,request,caller,primitive,baseVertex,first,count,boundVertex,boundIndex,accepted);
    };
    check(whole,whole.caller,4,0,0,6,f.firstId,f.ib,true);
    check(subset,subset.caller,4,0,3,3,f.firstId,f.ib,true);
    // A whole-resource request must reject a valid but incomplete IB subset.
    check(whole,whole.caller,4,0,0,3,f.firstId,f.ib,false);
    check(whole,0x8225E3B8,4,0,0,6,f.firstId,f.ib,false);
    check(whole,whole.caller,3,0,0,6,f.firstId,f.ib,false);
    check(whole,whole.caller,4,1,0,6,f.firstId,f.ib,false);
    check(whole,whole.caller,4,0,1,6,f.firstId,f.ib,false);
    check(whole,whole.caller,4,0,0,6,f.secondId,f.ib,false);
    check(whole,whole.caller,4,0,0,6,f.firstId,0,false);
    check(whole,whole.caller,4,0,0,6,f.firstId,f.ib+4,false);
    check(subset,subset.caller,4,0,3,6,f.firstId,f.ib,false);
    const StoredDrawRequest overflow{f.firstId,f.secondId,1,0xFFFFFFFE};
    check(overflow,overflow.caller,4,0,overflow.firstIndex,3,f.firstId,f.ib,false);
    const StoredDrawRequest empty{f.firstId,f.secondId,0,0};
    check(empty,empty.caller,4,0,0,0,f.firstId,f.ib,false);
    const StoredDrawRequest missing{f.firstId,f.secondId+1,1,0};
    check(missing,missing.caller,4,0,0,3,f.firstId,f.ib,false);
    f.memory.base()[f.validity+f.firstId]=0;
    check(whole,whole.caller,4,0,0,6,f.firstId,f.ib,false);
    f.memory.base()[f.validity+f.firstId]=1;
    f.memory.base()[f.validity+f.secondId]=0;
    check(subset,subset.caller,4,0,3,3,f.firstId,f.ib,false);
    f.memory.base()[f.validity+f.secondId]=1;
    f.memory.write32(f.table+(f.firstId+1)*4,f.resource(f.secondId));
    check(whole,whole.caller,4,0,0,6,f.firstId,f.ib,false);
    f.memory.write32(f.table+(f.firstId+1)*4,f.resource(f.firstId));
    f.memory.base()[f.resource(f.firstId)+96]=16;
    check(whole,whole.caller,4,0,0,6,f.firstId,f.ib,false);
    f.memory.base()[f.resource(f.firstId)+96]=12;
    DWORD oldProtection=0;
    require(VirtualProtect(f.memory.base()+f.validity,4096,PAGE_NOACCESS,&oldProtection),"source guard setup");
    check(whole,whole.caller,4,0,0,6,f.firstId,f.ib,false);
    require(VirtualProtect(f.memory.base()+f.validity,4096,PAGE_READWRITE,&oldProtection),"source guard restore");
    // Separate resources retain selected-subset index validation.
    require(f.publish(cache,f.firstId,3),"smaller selected vertex resource");
    const StoredDrawRequest firstTriangle{f.firstId,f.secondId,1,0};
    check(firstTriangle,firstTriangle.caller,4,0,0,3,f.firstId,f.ib,true);
    check(subset,subset.caller,4,0,3,3,f.firstId,f.ib,false);
    StoredDraw retained;
    require(firstTriangle.resolveInto(cache,f.memory.base(),firstTriangle.caller,4,0,0,3,f.firstId,f.ib,retained) &&
        captureEngineVertexBindings(f.memory.base(),retained.vertexBindings),"direct owned capture before invalidation");
    const auto bytes=retained.vertices->vertices;
    (void)cache.begin(f.memory.base(),f.resource(f.firstId));
    check(firstTriangle,firstTriangle.caller,4,0,0,3,f.firstId,f.ib,false);
    require(retained.vertices->vertices==bytes && retained.vertexBindings->constantBytes==f.bank,
        "cache invalidation must not destroy independent draw/binding ownership");
}
}
int main() {
    try {
        const bool enabled=requested();require(DarkMacStoredDrawIntoEnabled()==enabled,"stored-draw flag requires exact opt-in");
        const char* previous=std::getenv("DARK_MAC_STORED_DRAW_INTO");const bool present=previous!=nullptr;
        const std::string saved=previous?previous:"";
        setenv("DARK_MAC_STORED_DRAW_INTO",enabled?"0":"1",1);
        require(DarkMacStoredDrawIntoEnabled()==enabled,"stored-draw policy must remain fixed after first use");
        if(present)setenv("DARK_MAC_STORED_DRAW_INTO",saved.c_str(),1);else unsetenv("DARK_MAC_STORED_DRAW_INTO");
        moveContract();lifetimeContract();resolveContract();
        std::printf("Stored-draw output contracts passed (requested=%u).\n",unsigned(enabled));return 0;
    }catch(const std::exception& error){std::fprintf(stderr,"Stored-draw output: %s\n",error.what());return 1;}
}
