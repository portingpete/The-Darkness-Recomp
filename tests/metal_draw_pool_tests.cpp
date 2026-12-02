#include "renderer/engine/world_mesh.h"
#include "renderer/engine/world_draw_capture.h"
#include <windows.h>
#include <array>
#include <bit>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>

using namespace DarkRecomp::Native;
using DarkRecomp::ColorImage;
static void require(bool ok,const char* why) {if(!ok)throw std::runtime_error(why);}
static void put(uint8_t* base,uint32_t address,uint32_t value) {
    for(unsigned i=0;i<4;++i)base[address+i]=uint8_t(value>>(24-i*8));
}
static_assert(!std::is_copy_constructible_v<CapturedWorldDraw>);
static_assert(std::is_same_v<decltype(std::declval<CapturedWorldDraw&>().operator->()),const WorldDraw*>);
static_assert(std::is_same_v<decltype(std::declval<CapturedWorldDraw&&>().publish()),std::shared_ptr<const WorldDraw>>);
static_assert(std::is_same_v<decltype(WorldDraw::textureCaptureTrace),std::shared_ptr<const WorldTextureCaptureTrace>>);
static void rekey(EngineVertexBindingSnapshot& binding) {
    const auto encoded=encodeEngineVertexDescriptor(binding.descriptor);
    for(unsigned i=0;i<5;++i)binding.key[i+1]=uint32_t(encoded[i*4])<<24|uint32_t(encoded[i*4+1])<<16|
        uint32_t(encoded[i*4+2])<<8|encoded[i*4+3];
}
static void constant(EngineVertexBindingSnapshot& binding,unsigned row,unsigned lane,uint32_t bits) {
    put(binding.constantBytes.data(),row*16+lane*4,bits);
}
static void sameBanks(const WorldDraw& actual,const WorldDraw& expected) {
    require(!std::memcmp(actual.constants.vectors.data(),expected.constants.vectors.data(),sizeof(actual.constants.vectors)) &&
            actual.constants.references==expected.constants.references &&
            !std::memcmp(actual.fragmentConstants.data(),expected.fragmentConstants.data(),sizeof(actual.fragmentConstants)),
            "Sealed capture banks differ from a fresh public snapshot (including holes/IEEE bits)");
}
static void sealedBankContract(uint8_t* base,const EngineVertexBindingSnapshot& original) {
    constexpr uint32_t context=0x82A69B00,program=0x01008000,name=0x01008100;
    auto geometry=std::make_shared<StoredGeometry>();
    StoredDraw input{geometry,geometry,0,3};input.vertexBindings=original;
    auto capture=[&](const StoredDraw& source) {
        WorldDraw reference;
        require(snapshotWorldDraw(base,source,reference),"Fresh snapshot oracle rejected sealed fixture");
        auto draw=captureWorldDrawForQueue(base,source);
        require(bool(draw),"Sealed capture rejected valid fixture");sameBanks(*draw.operator->(),reference);
        return draw;
    };
    // Sparse ranges straddle two 64-bit mask boundaries and reach row255.
    // Hole bytes must remain exactly +0, not merely compare equal as floats.
    auto rich=original;
    rich.descriptor.flags|=0x04000000u|0x100u;
    rich.descriptor.positionConversion=254;rich.descriptor.color=63;
    rich.descriptor.modes[0]=1;rich.descriptor.matrices[0]=126;rich.descriptor.parameters[0][0]=62;
    for(unsigned row=0;row<256;++row)for(unsigned lane=0;lane<4;++lane)
        constant(rich,row,lane,0x3f000000u+row*4+lane);
    constant(rich,63,0,0x80000000u);constant(rich,255,3,0x00000001u);
    rekey(rich);input.vertexBindings=rich;
    const auto before=worldBankResetPerformance();
    uintptr_t recycled=0;
    {auto draw=capture(input);recycled=reinterpret_cast<uintptr_t>(draw.operator->());}
    const auto after=worldBankResetPerformance();
    if(before.sparseEnabled)require(after.vertexRowsCleared-before.vertexRowsCleared==16 &&
        after.fragmentRowsCleared==before.fragmentRowsCleared && after.sparseResets==before.sparseResets+1,
        "Sparse reset did not clear exactly the union of written rows");
    input.vertexBindings=original;
    {auto draw=capture(input);require(reinterpret_cast<uintptr_t>(draw.operator->())==recycled,
        "Sealed bank oracle did not exercise the just-recycled allocation");}
    // SIMD and scalar finite-copy implementations may store a prefix before
    // rejecting the second vector. The whole attempted range must be tracked.
    auto bad=rich;constant(bad,255,0,0x7fc01234u);input.vertexBindings=bad;
    require(!captureWorldDrawForQueue(base,input),"Rejected finite copy was published");
    input.vertexBindings=original;{auto draw=capture(input);}
    input.vertexBindings=rich;put(base,context+17160,0);
    require(!captureWorldDrawForQueue(base,std::move(input)) && input.vertices==geometry && input.indices==geometry,
        "Late rejected sealed capture consumed its geometry");
    put(base,context+17160,1280);input.vertexBindings=original;{auto draw=capture(input);}
    // Prefix shrink, count0 and NaN/signed-zero payloads are shader data, not
    // host validation indices. Every byte outside the live prefix stays zero.
    put(base,context+16896,program);put(base,program,5);put(base,program+4,name);
    const char label[]="DrawPoolFragmentFixture";std::memcpy(base+name,label,sizeof(label));
    for(unsigned row=0;row<64;++row)for(unsigned lane=0;lane<4;++lane)
        put(base,original.deviceAddress+6016+row*16+lane*4,0x3f000000u+row*4+lane);
    put(base,original.deviceAddress+6016,0x80000000u);put(base,original.deviceAddress+6016+63*16+12,0x7fc01234u);
    for(unsigned count : {64u,1u,0u,37u}) {put(base,program+16,count);auto draw=capture(input);}
    put(base,context+16896,0);
    // Fixed mode writes row0 even without a texture stage. A failed fixed
    // finite check also dirties that row before recycling.
    put(base,context+16896+92,1);{auto draw=capture(input);}
    base[context+16896+8]=0;base[context+16896+9]=1;
    put(base,original.deviceAddress+6016,0x7fc05678u);
    require(!captureWorldDrawForQueue(base,input),"Nonfinite fixed row was published");
    put(base,context+16896+92,0);base[context+16896+9]=0;{auto draw=capture(input);}
    // Public mutable escape can poison ANY otherwise untracked byte. It must
    // force the full-bank reset even when the next owner is a sealed capture.
    {
        auto draw=captureWorldDraw(base,input);require(bool(draw),"Mutable poison fixture capture failed");
        for(auto& row:draw->constants.vectors)for(auto& lane:row)lane=std::bit_cast<float>(0x7fc01234u);
        for(auto& row:draw->fragmentConstants)for(auto& lane:row)lane=std::bit_cast<float>(0x80000000u);
    }
    {auto draw=capture(input);}
    // The geometry fallback assigns a complete local bank. Mark all256 rows,
    // including sanitized palette holes, before that assignment.
    auto skinned=original;skinned.descriptor.flags|=1u<<16;skinned.descriptor.palette=96;
    constant(skinned,8,3,0x3f800000u);
    for(unsigned row=96;row<252;++row)for(unsigned lane=0;lane<4;++lane)constant(skinned,row,lane,0x3f000000u+row);
    constant(skinned,135,0,0x7fc01234u);rekey(skinned);
    auto skin=std::make_shared<StoredGeometry>();skin->vertexCount=3;skin->stride=48;
    skin->formats[0]=skin->formats[12]=skin->formats[13]=4;skin->vertices.resize(3*48);skin->indices={0,1,2};
    for(unsigned vertex=0;vertex<3;++vertex) {
        put(skin->vertices.data(),vertex*48+12,0x3f800000u);
        put(skin->vertices.data(),vertex*48+32,0x3f800000u);
    }
    StoredDraw fallback{skin,skin,0,3};fallback.vertexBindings=skinned;
    WorldVertexOptions fallbackOptions;WorldVertexConstants fallbackConstants;WorldPaletteProof proof;
    require(prepareWorldVertexProgramWithGeometry(skinned,fallback,fallbackOptions,fallbackConstants,&proof) && proof.fallback,
        "Palette reset fixture did not exercise the geometry-aware fallback");
    const auto fallbackBefore=worldBankResetPerformance();{auto draw=capture(fallback);}
    const auto fallbackAfter=worldBankResetPerformance();
    if(fallbackBefore.sparseEnabled)require(fallbackAfter.vertexRowsCleared-fallbackBefore.vertexRowsCleared==256,
        "Whole-bank palette assignment was not fully tracked");
    {auto draw=capture(input);}
    // Publication never exposes a mutable alias. Copies of the immutable
    // owner hold resources and banks until the LAST owner retires.
    {
        auto retainedGeometry=std::make_shared<StoredGeometry>();
        StoredDraw source{retainedGeometry,retainedGeometry,0,3};source.vertexBindings=rich;
        const std::weak_ptr<const StoredGeometry> weakGeometry=retainedGeometry;
        auto draw=captureWorldDrawForQueue(base,std::move(source));
        require(draw && !source.vertices && !source.indices,"Sealed rvalue capture did not transfer geometry");
        auto image=std::make_shared<ColorImage>();image->width=image->height=1;image->pixels={1,2,3,4};
        const std::weak_ptr<const ColorImage> weakImage=image;draw.attachTexture(15,image);draw.attachTexture(16,image);
        auto published=std::move(draw).publish();auto held=published;
        require(!draw && published->textures[15]==image,"Sealed publication lost its sole builder or image attachment");
        const auto identity=reinterpret_cast<uintptr_t>(published.get());
        retainedGeometry.reset();image.reset();published.reset();
        {auto other=capture(input);require(reinterpret_cast<uintptr_t>(other.operator->())!=identity,
            "Pool reused a draw before its immutable last owner retired");}
        require(!weakGeometry.expired() && !weakImage.expired() &&
                std::bit_cast<uint32_t>(held->constants.vectors[255][3])==1u,"Retained sealed bytes/resources changed");
        held.reset();require(weakGeometry.expired() && weakImage.expired(),"Sealed recycler pinned retired resources");
        auto other=capture(input);require(reinterpret_cast<uintptr_t>(other.operator->())==identity,
            "Immutable last owner did not return its typed allocation to the pool");
    }
    // Public failure atomicity remains separate from the pooled private API.
    WorldDraw sentinel;for(auto& row:sentinel.constants.vectors)row.fill(19);for(auto& row:sentinel.fragmentConstants)row.fill(23);
    const auto savedVertex=sentinel.constants.vectors;
    const auto savedFragment=sentinel.fragmentConstants;
    input.vertexBindings=bad;
    require(!snapshotWorldDraw(base,input,sentinel) && sentinel.constants.vectors==savedVertex && sentinel.fragmentConstants==savedFragment,
        "Public snapshot failure changed caller banks");
}
struct HeldDraw {
    std::shared_ptr<WorldDraw> draw;
    std::weak_ptr<const StoredGeometry> geometry;
    std::weak_ptr<const ColorImage> image;
    unsigned id=0;
};
static void missingTextureTraceContract(uint8_t* base,const EngineVertexBindingSnapshot& binding) {
    constexpr uint32_t context=0x82A69B00,program=0x01008000,name=0x01008100;
    constexpr uint32_t object=0x01009000,table=0x01009200,resource=0x01009400,slot=1,id=17;
    const auto* flag=std::getenv("DARK_MAC_TRACE_MISSING_TEXTURE");
#if defined(__APPLE__)
    const bool requested=flag && std::strcmp(flag,"1")==0;
#else
    const bool requested=false;(void)flag;
#endif
    auto geometry=std::make_shared<StoredGeometry>();
    StoredDraw input{geometry,geometry,0,3};input.vertexBindings=binding;
    put(base,context+16896,program);put(base,program,5);put(base,program+4,name);put(base,program+16,8u<<8);
    const char label[]="XREngine_ShadowProj";std::memcpy(base+name,label,sizeof(label));
    base[context+16896+8+slot*2]=0;base[context+16896+9+slot*2]=id;
    put(base,binding.deviceAddress+1152+slot*24,2);
    put(base,binding.deviceAddress+12536+slot*4,object);
    put(base,object+32,0x02000000u|6u);put(base,object+36,7u|(3u<<13));put(base,object+44,2u<<6);
    auto capture=[&] {
        auto draw=captureWorldDrawForQueue(base,input);
        require(bool(draw),"Missing-texture diagnostic changed successful draw capture");
        require(draw->textureMask==3 && draw->textureIds[slot]==id,
            "Missing-texture fixture did not capture the original ShadowProj slot");
        require(requested==bool(draw->textureCaptureTrace),"Missing-texture sidecar policy differs from exact process opt-in");
        return std::move(draw).publish();
    };
    auto draw=capture();
    require(draw->textureObjects[slot].object==object && draw->textureObjects[slot].storage==0x02000000u,
        "Published texture fixture lost its existing captured descriptor");
    require(!draw->droppedShadowTexture, "A published texture was marked as dropped");
    if (!requested) {
        draw.reset();
        put(base, binding.deviceAddress + 12536 + slot * 4, 0);
        draw = capture();
        require(draw->droppedShadowTexture &&
                    draw->droppedShadowTexture->status == WorldTextureCaptureStatus::boundObjectNull &&
                    !draw->droppedShadowTexture->completedBoundObject && !draw->droppedShadowTexture->descriptorKnown,
                "A normal capture must distinguish an original null binding from a failed descriptor read");
        draw.reset();
        put(base, binding.deviceAddress + 12536 + slot * 4, object);
        put(base, object + 36, 4096);
        draw = capture();
        require(draw->droppedShadowTexture &&
                    draw->droppedShadowTexture->status == WorldTextureCaptureStatus::snapshotFailed &&
                    draw->droppedShadowTexture->completedBoundObject == object && !draw->textureObjects[slot].object,
                "A dropped descriptor must preserve its original object without publishing a texture");
        draw.reset();
        put(base, object + 36, 7u | (3u << 13));
        draw = capture();
        require(!draw->droppedShadowTexture, "Pooled draw retained a previous texture failure");
    }
    if(requested) {
        using Status=WorldTextureCaptureStatus;
        const auto held=draw->textureCaptureTrace;
        const auto& published=held->slots[slot];
        require(published.status==Status::published && published.descriptorKnown &&
                published.completedBoundObject==object && published.key()==draw->textureObjects[slot].key() &&
                published.width==8 && published.height==4 && published.format==6 && published.faces==1 &&
                published.mipLevels==3 && published.firstMip==0 &&
                held->slots[15].status==Status::notDeclared && !held->slots[15].descriptorKnown,
            "Published diagnostic scalars differ from the immutable captured descriptor");
        const auto identity=reinterpret_cast<uintptr_t>(draw.get());draw.reset();
        put(base,binding.deviceAddress+12536+slot*4,0);draw=capture();
        require(reinterpret_cast<uintptr_t>(draw.get())==identity && !draw->textureObjects[slot].object &&
                draw->textureCaptureTrace->slots[slot].status==Status::boundObjectNull &&
                !draw->textureCaptureTrace->slots[slot].descriptorKnown &&
                !draw->textureCaptureTrace->slots[slot].completedBoundObject &&
                held->slots[slot].status==Status::published && held->slots[slot].completedBoundObject==object,
            "Pooled reuse inherited or mutated another draw's texture-capture history");
        draw.reset();put(base,binding.deviceAddress+12536+slot*4,object);
        put(base,object+36,4096);draw=capture();
        require(!draw->textureObjects[slot].object &&
                draw->textureCaptureTrace->slots[slot].status==Status::snapshotFailed &&
                draw->textureCaptureTrace->slots[slot].completedBoundObject==object &&
                !draw->textureCaptureTrace->slots[slot].descriptorKnown,
            "Rejected snapshot shape was confused with an unbound original object");
        draw.reset();put(base,object+36,7u|(3u<<13));
        put(base,context+17964,table);put(base,table+(id+1)*4,resource);
        put(base,resource+84,object);put(base,resource+172,0x10000000u);
        put(base,resource+176,0x7fc01234u);draw=capture();
        require(!draw->textureObjects[slot].object &&
                draw->textureCaptureTrace->slots[slot].status==Status::uploadPrefixInvalid &&
                draw->textureCaptureTrace->slots[slot].descriptorKnown &&
                draw->textureCaptureTrace->slots[slot].key()==held->slots[slot].key(),
            "Invalid existing upload-prefix metadata lost the already captured candidate owner");
        draw.reset();put(base,context+17964,0);
        put(base,binding.deviceAddress+1152+slot*24+16,(3u<<2)|(3u<<6));draw=capture();
        require(!draw->textureObjects[slot].object &&
                draw->textureCaptureTrace->slots[slot].status==Status::firstMipInvalid &&
                draw->textureCaptureTrace->slots[slot].firstMip==3 &&
                draw->textureCaptureTrace->slots[slot].mipLevels==3,
            "Out-of-range completed mip prefix was confused with snapshot or owner absence");
        draw.reset();put(base,binding.deviceAddress+1152+slot*24+16,(1u<<2)|(2u<<6));draw=capture();
        require(draw->textureObjects[slot].firstMip==1 &&
                draw->textureCaptureTrace->slots[slot].status==Status::published &&
                draw->textureCaptureTrace->slots[slot].firstMip==1,
            "Successful subsequent capture retained an earlier dropped-descriptor status");
        draw.reset();put(base,context+17160,0);
        require(!captureWorldDrawForQueue(base,input),"Late rejected trace fixture was published");
        put(base,context+17160,1280);
    }
    draw.reset();
    std::memset(base+context+16896,0,160);base[context+16896+97]=8;
    std::memset(base+binding.deviceAddress+1152,0,16*24);
    std::memset(base+binding.deviceAddress+12536,0,16*4);put(base,context+17964,0);
    auto ordinary=captureWorldDrawForQueue(base,input);
    require(ordinary && !ordinary->textureCaptureTrace && !ordinary->textureObjects[slot].object,
        "Non-ShadowProj pooled capture retained optional tracing state");
}
static void controlBlockCacheContract(uint8_t* base,const EngineVertexBindingSnapshot& binding) {
    const auto* flag=std::getenv("DARK_MAC_WORLD_CONTROL_BLOCK_CACHE");
#if defined(__APPLE__)
    const bool requested=flag && std::strcmp(flag,"1")==0;
#else
    const bool requested=false;
    (void)flag;
#endif
    const auto initial=worldControlBlockCachePerformance();
    require(initial.requested==requested,"Control-cache policy did not match the process-start opt-in");
    if(!requested) {
        require(!initial.configured && initial.stats.allocations==0,
            "Ordinary draw-pool baseline configured the optional control cache");
        return;
    }
    require(initial.configured && initial.stats.snapshotKnown && !initial.stats.bookkeepingFailures,
        "Requested real draw control cache is unavailable/unknown");
    auto state=[] {
        const auto p=worldControlBlockCachePerformance();
        require(p.requested && p.configured && p.stats.snapshotKnown && !p.stats.bookkeepingFailures &&
            p.stats.cachedBlocks<=p.stats.capacityBlocks && p.stats.cachedRequestedBytes<=p.stats.budgetRequestedBytes &&
            p.stats.upstreamInFlight==0,"Actual draw control-cache state became unknown or unbounded");
        return p.stats;
    };
    auto capture=[&](unsigned id,std::weak_ptr<const StoredGeometry>* weak=nullptr) {
        auto geometry=std::make_shared<StoredGeometry>();geometry->id=id;
        if(weak)*weak=geometry;
        StoredDraw input{geometry,geometry,0,3};input.vertexBindings=binding;
        auto sealed=captureWorldDrawForQueue(base,std::move(input));
        require(sealed && !input.vertices && !input.indices,"Control-cache capture lost move ownership");
        return std::move(sealed).publish();
    };
    std::weak_ptr<const StoredGeometry> firstGeometry;
    auto first=capture(901,&firstGeometry);
    std::weak_ptr<const WorldDraw> weak=first;
    std::shared_ptr<const EngineVector> alias(first,&first->constants.vectors[0]);
    std::weak_ptr<const EngineVector> aliasWeak=alias;
    const auto raw=reinterpret_cast<uintptr_t>(first.get());
    require(state().allocations==initial.stats.allocations+1 &&
        state().liveBlocks==initial.stats.liveBlocks+1,"Real sealed capture bypassed the third-argument allocator");
    first.reset();require(!firstGeometry.expired(),"Aliasing owner failed to retain actual draw geometry");
    alias.reset();
    require(firstGeometry.expired() && weak.expired() && aliasWeak.expired() &&
        state().deallocations==initial.stats.deallocations && state().liveBlocks==initial.stats.liveBlocks+1,
        "Raw draw recycler and weak-held control lifetime were incorrectly coupled");
    auto second=capture(902);
    std::weak_ptr<const WorldDraw> secondWeak=second;
    require(reinterpret_cast<uintptr_t>(second.get())==raw && !weak.lock() &&
        (weak.owner_before(secondWeak) || secondWeak.owner_before(weak)) &&
        state().liveBlocks==initial.stats.liveBlocks+2,
        "Recycled raw draw reused the expired weak control identity or was retained by it");
    weak.reset();
    require(state().deallocations==initial.stats.deallocations,"Alias weak did not pin actual control storage");
    aliasWeak.reset();
    const auto available=state();
    require(available.deallocations==initial.stats.deallocations+1 && available.cachedBlocks>0,
        "Actual last weak did not return its control storage");
    auto third=capture(903);
    require(state().hits==available.hits+1 && third.get()!=second.get() &&
        third->geometry.vertices->id==903 && second->geometry.vertices->id==902,
        "Control reuse corrupted independently held real draw geometry");
    secondWeak.reset();second.reset();third.reset();
    require(state().liveBlocks==initial.stats.liveBlocks &&
        state().allocations==initial.stats.allocations+3 && state().deallocations==initial.stats.deallocations+3,
        "Real sealed/alias/weak cleanup leaked or duplicated control blocks");
}
// Release a captured draw after main and TLS cleanup, while static objects
// are being destroyed. The recycler must still own its synchronization/storage.
struct ExitCheck {
    std::shared_ptr<WorldDraw> draw;
    std::weak_ptr<const StoredGeometry> geometry;
    ~ExitCheck() {
        draw.reset();
        if(!geometry.expired()) {std::fputs("Draw pool pinned geometry at static teardown\n",stderr);std::abort();}
    }
} exitCheck;
int main() {
    auto* base=static_cast<uint8_t*>(VirtualAlloc(nullptr,0x100000000ull,MEM_RESERVE,PAGE_NOACCESS));
    try {
        require(base!=nullptr,"Reserve private guest space");
        require(VirtualAlloc(base+0x82A60000,0x10000,MEM_COMMIT,PAGE_READWRITE)!=nullptr,"Commit context");
        require(VirtualAlloc(base+0x01000000,0x10000,MEM_COMMIT,PAGE_READWRITE)!=nullptr,"Commit device");
        constexpr uint32_t context=0x82A69B00;
        base[context+16896+97]=8;
        put(base,context+17160,1280);put(base,context+17164,720);put(base,context+17172,0x3F800000);
        EngineVertexBindingSnapshot binding;
        binding.deviceAddress=0x01000000;binding.descriptor.flags=0x01000000;binding.descriptor.modes.fill(4);
        const auto encoded=encodeEngineVertexDescriptor(binding.descriptor);
        for(unsigned i=0;i<5;++i)binding.key[i+1]=uint32_t(encoded[i*4])<<24|uint32_t(encoded[i*4+1])<<16|
            uint32_t(encoded[i*4+2])<<8|encoded[i*4+3];
        controlBlockCacheContract(base,binding);
        sealedBankContract(base,binding);
        missingTextureTraceContract(base,binding);
        {
            auto vertices=std::make_shared<StoredGeometry>();
            auto indices=std::make_shared<StoredGeometry>();
            vertices->id=41;indices->id=42;
            StoredDraw input{vertices,indices,1,2};input.vertexBindings=binding;
            auto copied=captureWorldDraw(base,input);
            require(copied && input.vertices==vertices && input.indices==indices &&
                    copied->geometry.vertices==vertices && copied->geometry.indices==indices &&
                    input.firstIndex==1 && input.indexCount==2 && input.vertexBindings->key==binding.key,
                    "Const capture consumed or changed its input");
            // Reject after vertex preparation and guest state capture, before
            // publishing geometry. Even a late failure must preserve ownership.
            put(base,context+17160,0);
            auto rejected=captureWorldDraw(base,std::move(input));
            put(base,context+17160,1280);
            require(!rejected && input.vertices==vertices && input.indices==indices &&
                    input.firstIndex==1 && input.indexCount==2 && input.vertexBindings->key==binding.key,
                    "Rejected owned capture consumed or changed its input");
            const std::weak_ptr<const StoredGeometry> weakVertices=vertices,weakIndices=indices;
            auto transferred=captureWorldDraw(base,std::move(input));
            require(transferred && !input.vertices && !input.indices &&
                    transferred->geometry.vertices==vertices && transferred->geometry.indices==indices &&
                    transferred->geometry.firstIndex==1 && transferred->geometry.indexCount==2 &&
                    input.firstIndex==1 && input.indexCount==2 && input.vertexBindings->key==binding.key,
                    "Successful owned capture did not transfer exactly its geometry references");
            copied.reset();vertices.reset();indices.reset();
            require(!weakVertices.expired() && !weakIndices.expired(),"Transferred draw lost its geometry");
            transferred.reset();
            require(weakVertices.expired() && weakIndices.expired(),"Released transferred draw pinned its geometry");
        }
        {
            enableEnginePreview();
            auto geometry=std::make_shared<StoredGeometry>();
            geometry->vertexCount=3;geometry->vertices.resize(36);geometry->indices={0,1,2};
            StoredDraw input{geometry,geometry,0,3};input.vertexBindings=binding;
            put(base,context+17160,0);
            previewObserveWorld(base,std::move(input));
            put(base,context+17160,1280);
            require(input.vertices==geometry && input.indices==geometry,"Rejected owned preview consumed its input");
            const std::weak_ptr<const StoredGeometry> weak=geometry;
            previewObserveWorld(base,std::move(input));
            require(!input.vertices && !input.indices,"Owned preview did not transfer its geometry");
            geometry.reset();previewEndFrame();
            std::vector<DarkRecomp::SimpleMesh> frame;
            require(takePreviewFrame(frame) && frame.size()==1 && frame[0].world &&
                    frame[0].world->geometry.indexCount==3 && !weak.expired(),
                    "Queued transferred draw lost its geometry");
            frame.clear();
            require(weak.expired(),"Preview accounting pinned transferred geometry after release");
        }
        for(unsigned round=0;round<3;++round) {
            std::array<std::vector<HeldDraw>,8> held;
            std::array<std::exception_ptr,8> errors{};
            std::vector<std::jthread> producers;
            for(unsigned thread=0;thread<held.size();++thread)producers.emplace_back([&,thread] {
                try {
                    // More live snapshots than the pool can retain, then
                    // reuse them with new threads after the producers exit.
                    for(unsigned i=0;i<600;++i) {
                        auto geometry=std::make_shared<StoredGeometry>();
                        geometry->id=1+round*4800+thread*600+i;geometry->vertexCount=3;geometry->stride=12;
                        geometry->formats[0]=3;geometry->vertices.resize(36);geometry->indices={0,1,2};
                        StoredDraw input{geometry,geometry,0,3};input.vertexBindings=binding;
                        if(i%31==0) {
                            input.vertexBindings->deviceAddress=0;
                            require(!captureWorldDraw(base,std::move(input)) && input.vertices==geometry &&
                                    input.indices==geometry,"Invalid owned capture consumed its input or was published");
                            input.vertexBindings=binding;
                        }
                        auto draw=captureWorldDraw(base,std::move(input));
                        require(draw && !input.vertices && !input.indices &&
                                draw->geometry.vertices==geometry && draw->geometry.indices==geometry,
                                "Capture changed geometry ownership");
                        require(draw->constants.vectors[255][0]==0 && draw->fragmentConstants[15][0]==0 &&
                                !draw->textureObjects[15].object && !draw->textureIds[15] && !draw->samplers[15].lodValid &&
                                !draw->textures[15] && !draw->fragmentFlags && draw->fragmentName.empty(),
                                "Recycled draw inherited an unused bank or texture");
                        auto image=std::make_shared<ColorImage>();image->width=image->height=1;
                        image->pixels={uint8_t(geometry->id),0,0,255};draw->textures[15]=image;
                        // Poison banks that this depth fixture will not fill.
                        draw->constants.vectors[255][0]=91;draw->fragmentConstants[15][0]=92;
                        draw->textureObjects[15].object=93;draw->textureIds[15]=94;draw->samplers[15].lodValid=true;
                        draw->fragmentFlags=95;draw->fragmentName="retained draw must not be recycled early";
                        held[thread].push_back({std::move(draw),geometry,image,geometry->id});
                    }
                } catch(...) {errors[thread]=std::current_exception();}
            });
            producers.clear(); // Join all producers before validating their retained results.
            for(const auto& error:errors)if(error)std::rethrow_exception(error);
            for(auto& batch:held)for(auto& item:batch) {
                require(item.draw->geometry.vertices->id==item.id && item.draw->textures[15]->pixels[0]==uint8_t(item.id) &&
                        item.draw->constants.vectors[255][0]==91 && item.draw->fragmentConstants[15][0]==92 &&
                        item.draw->textureObjects[15].object==93 && item.draw->fragmentFlags==95 &&
                        item.draw->fragmentName=="retained draw must not be recycled early",
                        "Retained draw changed after its producing thread exited");
                item.draw.reset();
                require(item.geometry.expired() && item.image.expired(),"Pool pinned an image or geometry after draw release");
            }
        }
        {
            auto geometry=std::make_shared<StoredGeometry>();
            StoredDraw input{geometry,geometry,0,3};input.vertexBindings=binding;
            exitCheck.draw=captureWorldDraw(base,input);exitCheck.geometry=geometry;
            require(bool(exitCheck.draw),"Capture retained for static teardown");
        }
        VirtualFree(base,0,MEM_RELEASE);
        std::puts("DrawPoolContract passed: 14,400 retained draws, 24 producer lifetimes, overflow, failed captures, unused bank reset and prompt resource release.");
        return 0;
    } catch(const std::exception& error) {
        std::fprintf(stderr,"DrawPoolContract failed: %s\n",error.what());
        if(base)VirtualFree(base,0,MEM_RELEASE);return 1;
    }
}
