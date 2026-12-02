#pragma once
#include "metal_in_encoder_partial_stencil_tests.h"
#include "metal_optimized_texture_tests.h"
#include "metal_shadow_pcf_tests.h"

namespace DarkRecomp::MetalStateLookupRegression {
using namespace Native;
namespace S=MetalPreclearStencilRegression;
namespace I=MetalInEncoderStencilRegression;
namespace J=MetalInEncoderPartialStencilRegression;
namespace P=MetalDisplayPrecisionRegression;
namespace U=MetalUnusedDepthRegression;
namespace O=MetalOptimizedTextureRegression;
namespace H=MetalShadowPcfRegression;
using S::require;
using Capture=MetalPreclearStencilTestAccess::Capture;
struct Restore {
    S::Environment full{"DARK_METAL_IN_ENCODER_STENCIL_CLEAR","1"},partial{"DARK_METAL_IN_ENCODER_PARTIAL_STENCIL_CLEAR","1"};
    S::Environment retained{"DARK_METAL_RETAIN_DEPTH_COLOR","0"},omitted{"DARK_METAL_OMIT_UNUSED_DEPTH","0"};
    S::Environment helper{"DARK_METAL_SKIP_INACTIVE_HELPER_BINDS","0"},mrt{"DARK_METAL_NATIVE_DISPLAY_MRT","0"};
    S::Environment originalMrt{"DARK_METAL_ORIGINAL10_DISPLAY_MRT","0"},fetch{"DARK_METAL_DISPLAY_FETCH","0"};
    S::Restore proofAndOldPolicies;
};
struct Pair {
    std::array<std::unique_ptr<P::Fixture>,2> f;
    explicit Pair(unsigned scale=1) {
        for(unsigned i=0;i!=2;++i){S::Environment flag("DARK_METAL_STATE_LOOKUP_CACHE",i?"1":"0");
            f[i]=std::make_unique<P::Fixture>(16*scale,16*scale,false,scale);
            require(f[i]->renderer->stateLookupInfo().requested==bool(i),"Independent constructor-fixed state lookup policies");}
    }
    void submit(){for(auto& x:f)x->submit();require(P::sameProof(f[0]->source,f[1]->source)&&P::sameProof(f[0]->pending.back(),f[1]->pending.back()),"Lookup policy preserves exact complete source and encode proofs");}
    void wait(){for(auto& x:f)x->wait();}
};
inline void ledger(const EnginePreviewMetal& renderer) {
    const auto x=renderer.stateLookupInfo();require(x.schema==1&&x.encodingFrame==x.completedFrames+uint64_t(x.frameOpen),"Lookup report has actual CPU frame context");
    require(x.depthRequests==x.depthHits+x.depthSlowRequests&&x.depthConfirmedUpdates==x.depthSlowRequests&&
        x.samplerRequests==x.samplerPrimaryHits+x.samplerSecondaryHits+x.samplerSlowRequests&&x.samplerConfirmedUpdates==x.samplerSlowRequests,
        "Successful real state requests conserve fast/slow and confirmed nonnil updates");
    require(x.lastAppliedFrame==std::max(x.depthLastAppliedFrame,x.samplerLastAppliedFrame)&&x.lastAppliedFrame<=x.encodingFrame,"Lookup hit context never borrows a future frame");
    if(!x.requested)require(!x.depthRequests&&!x.depthHits&&!x.depthSlowRequests&&!x.depthConfirmedUpdates&&!x.samplerRequests&&
        !x.samplerPrimaryHits&&!x.samplerSecondaryHits&&!x.samplerSlowRequests&&!x.samplerConfirmedUpdates&&!x.lastAppliedFrame,"OFF performs no optional lookup bookkeeping");
}
inline void depthDelta(const MetalStateLookupInfo& a,const MetalStateLookupInfo& b,bool hit) {
    require(b.depthRequests-a.depthRequests==1&&b.depthHits-a.depthHits==uint64_t(hit)&&
        b.depthSlowRequests-a.depthSlowRequests==uint64_t(!hit)&&b.depthConfirmedUpdates-a.depthConfirmedUpdates==uint64_t(!hit),
        "Actual A,A,B,B,A,A depth key sequence uses one last-entry cache");
}
inline void samplerDelta(const MetalStateLookupInfo& a,const MetalStateLookupInfo& b,unsigned primary,unsigned secondary,unsigned slow,unsigned requests=1) {
    require(b.samplerRequests-a.samplerRequests==requests&&b.samplerPrimaryHits-a.samplerPrimaryHits==primary&&
        b.samplerSecondaryHits-a.samplerSecondaryHits==secondary&&b.samplerSlowRequests-a.samplerSlowRequests==slow&&
        b.samplerConfirmedUpdates-a.samplerConfirmedUpdates==slow,"Actual normalized sampler lookup follows its two-entry MRU state");
}
inline std::array<uint16_t,4> halfAt(const Capture& c,unsigned x,unsigned y) {
    std::array<uint16_t,4> result{};std::memcpy(result.data(),static_cast<const uint8_t*>(c.color.contents)+y*c.colorRowBytes+x*8,8);return result;
}
inline void constantRaw(const Capture& c,std::array<uint16_t,4> color,uint32_t depth=0x3f700000u) {
    for(unsigned y=0;y!=c.colorHeight;++y)for(unsigned x=0;x!=c.colorWidth;++x){require(halfAt(c,x,y)==color,"Independent exact texture/color half words");P::equal(P::raw(c.depth,c.depthRowBytes,x,y),depth,"Exact depth retained across sampler state changes",x,y);}
}
inline void depthTransitions(unsigned scale) {
    Pair pair(scale);const auto t=S::targets();std::array<U::Batch,2> queries;std::array<Capture,2> caps;
    constexpr std::array<unsigned,6> side{0,1,0,1,1,0},ref{3,7,3,7,11,29};
    for(unsigned i=0;i!=2;++i){auto& f=*pair.f[i];I::Stream stream(f);stream.part({S::clear(t,49,.9375f,193)});
        for(unsigned n=0;n!=6;++n){auto d=S::seed(t,side[n],0);if(n==1)d=S::seed(t,1,3);d.attributes[124]=uint8_t(ref[n]);if(n==2||n==3)d.attributes[96]=3;
            U::Batch one;U::query(one,{d},n==3?0:128);const auto before=f.renderer->stateLookupInfo();stream.part(one.commands);
            if(i)depthDelta(before,f.renderer->stateLookupInfo(),n==1||n==3||n==5);
            queries[i].queries.insert(queries[i].queries.end(),one.queries.begin(),one.queries.end());}
        // The six independently counted queries above reset their encoder.
        // This extra warm A/ref3→A/ref7 pair must retain one real encoder and
        // still update its dynamic stencil reference; later probes distinguish it.
        auto right=S::seed(t,1,0);right.attributes[124]=3;auto left=S::seed(t,0,0);left.attributes[124]=7;
        const auto warm=f.renderer->stateLookupInfo();stream.part({U::command(right)});if(i)depthDelta(warm,f.renderer->stateLookupInfo(),true);
        const auto open=I::Access::snapshot(*f.renderer);const auto same=f.renderer->stateLookupInfo();stream.part({U::command(left)});I::sameOpen(open,I::Access::snapshot(*f.renderer));if(i)depthDelta(same,f.renderer->stateLookupInfo(),true);
        U::Batch final;
        for(unsigned half=0;half!=2;++half)for(unsigned value:{3u,7u,11u,29u})U::query(final,{S::probe(t,half,S::depths[half],value)},value==(half?3u:7u)?128:0);
        stream.part(final.commands,true);queries[i].queries.insert(queries[i].queries.end(),final.queries.begin(),final.queries.end());caps[i]=S::capture(f,t);ledger(*f.renderer);
    }pair.submit();pair.wait();
    for(unsigned i=0;i!=2;++i){U::verify(queries[i]);S::same(caps[0],caps[i]);for(unsigned y=0;y!=16*scale;++y)for(unsigned x=0;x!=16*scale;++x){const unsigned side=x>=8*scale;require(halfAt(caps[i],x,y)==S::halves[side],"Reference-only changes update actual stencil coverage, not depth key identity");P::equal(P::raw(caps[i].depth,caps[i].depthRowBytes,x,y),S::depthBits[side],"Independent A/B depth bits",x,y);}}
}
inline std::shared_ptr<ColorImage> checker() {
    auto p=std::make_shared<ColorImage>();p->width=p->height=2;p->authoredMips=true;
    p->pixels={255,0,0,255,0,0,255,255,255,0,0,255,0,0,255,255};p->mips={{0,255,0,255}};require(p->valid(),"Owned sampler fixture mip chain");return p;
}
inline WorldDraw textureDraw(const std::shared_ptr<const ColorImage>& image,const WorldSurfaceTargets& t,bool linear,float u=.625f) {
    auto d=O::draw(image,0,linear);auto g=U::geometry(.5f);for(unsigned v=0;v!=4;++v)U::put(g->vertices.data()+v*g->stride+16,std::bit_cast<uint32_t>(u));
    d.geometry={g,g,0,6};static_cast<WorldSurfaceTargets&>(d)=t;d.textureObjects[0].mipLevels=2;return d;
}
inline void samplerTransitions(unsigned scale) {
    Pair pair(scale);const auto t=S::targets();const auto image=checker();std::array<U::Batch,2> queries;std::array<Capture,2> caps;
    for(unsigned i=0;i!=2;++i){auto& f=*pair.f[i];I::Stream stream(f);stream.part({S::clear(t,49,.9375f,193)});
        for(unsigned n=0;n!=5;++n){auto d=textureDraw(image,t,n==1||n>=3);const unsigned stripe=std::min(n,3u);U::scissor(d,stripe*4,0,stripe*4+4,16);
            const auto before=f.renderer->stateLookupInfo();stream.part({U::command(d)});
            if(i)samplerDelta(before,f.renderer->stateLookupInfo(),n==4,n==2||n==3,n<2);}
        U::query(queries[i],{S::probe(t,0,.9375f,193),S::probe(t,1,.9375f,193)},256);stream.part(queries[i].commands,true);caps[i]=S::capture(f,t);ledger(*f.renderer);
    }pair.submit();pair.wait();for(unsigned i=0;i!=2;++i){U::verify(queries[i]);S::same(caps[0],caps[i]);for(unsigned y=0;y!=16*scale;++y)for(unsigned x=0;x!=16*scale;++x){const bool linear=(x/scale/4)&1;require(halfAt(caps[i],x,y)==(linear?std::array<uint16_t,4>{0x3400,0,0x3a00,0x3c00}:std::array<uint16_t,4>{0,0,0x3c00,0x3c00}),"Point/linear ABAB texture output uses independent dyadic weights");P::equal(P::raw(caps[i].depth,caps[i].depthRowBytes,x,y),0x3f700000u,"Sampler changes preserve actual depth",x,y);}}
    // Same normalized keys despite invalid/default input, ignored maxLevel in
    // baseOnly mode, and LOD bias outside the state key. Distinct fields still
    // exercise real native addressing/filter/LOD/aniso state creation.
    for(unsigned family=0;family!=9;++family){std::array<U::Batch,2> q;std::array<Capture,2> raw;
        for(unsigned i=0;i!=2;++i){auto& f=*pair.f[i];auto d=textureDraw(image,t,true);auto& s=d.samplers[0];
            if(family<2){s={};if(family==1){s.valid=s.minLinear=s.magLinear=s.mipLinear=true;s.maxLevel=15;s.address.fill(2);}}
            if(family==2){s.minLevel=s.maxLevel=1;}
            if(family==3){s.magLinear=s.mipLinear=false;}
            if(family==4||family==5||family==6){s.anisotropy=4;if(family==5)s.bias=.75f;if(family==6)s.maxLevel=15;}
            if(family>=7){d=textureDraw(image,t,false,1.125f);d.samplers[0].address.fill(family==7?0:6);d.samplers[0].border=1;}
            q[i].commands={S::clear(t,49,.9375f,193),U::command(d)};U::query(q[i],{S::probe(t,0,.9375f,193),S::probe(t,1,.9375f,193)},256);
            const auto before=f.renderer->stateLookupInfo();f.render(q[i].commands);if(i&&(family==1||family==5||family==6))samplerDelta(before,f.renderer->stateLookupInfo(),1,0,0);
            raw[i]=S::capture(f,t);ledger(*f.renderer);
        }pair.submit();pair.wait();for(unsigned i=0;i!=2;++i){U::verify(q[i]);S::same(raw[0],raw[i]);
            const std::array<uint16_t,4> expected=family==2?std::array<uint16_t,4>{0,0x3c00,0,0x3c00}:family==3?std::array<uint16_t,4>{0,0,0x3c00,0x3c00}:family==7?std::array<uint16_t,4>{0x3c00,0,0,0x3c00}:family==8?std::array<uint16_t,4>{0x3c00,0x3c00,0x3c00,0x3c00}:std::array<uint16_t,4>{0x3400,0,0x3a00,0x3c00};constantRaw(raw[i],expected);}}
    // Real ShadowProj forcePoint applies AFTER invalid/default normalization.
    // Its second linear sampler keeps the two normalized entries alternating.
    for(unsigned variant=0;variant!=2;++variant){std::array<U::Batch,2> q;std::array<Capture,2> raw;
        for(unsigned i=0;i!=2;++i){auto& f=*pair.f[i];auto d=H::projector({99101,0x9910,16,16,6,0});static_cast<WorldSurfaceTargets&>(d)=t;d.textures[0]=H::image(16,true);if(variant)d.samplers[0].valid=false;
            q[i].commands={S::clear(t,49,.9375f,193)};U::query(q[i],{d},256);const auto before=f.renderer->stateLookupInfo();f.render(q[i].commands);
            if(i&&variant)samplerDelta(before,f.renderer->stateLookupInfo(),0,2,0,2);raw[i]=S::capture(f,t);ledger(*f.renderer);
        }pair.submit();pair.wait();for(unsigned i=0;i!=2;++i){U::verify(q[i]);S::same(raw[0],raw[i]);constantRaw(raw[i],{0x3800,0,0,0x3800});}}
}
inline bool jointStencilSupported(){id<MTLDevice> d=MTLCreateSystemDefaultDevice();return d&&[d.name isEqualToString:@"Apple M4"]&&[d supportsFamily:MTLGPUFamilyApple9];}
inline void heldAndResize() {
    Pair pair(2);std::array<P::Release,2> release; // Signal before renderer destruction on unwind.
    for(unsigned i=0;i!=2;++i){release[i].event=MetalVertexConstantArenaTestAccess::makeEvent(*pair.f[i]->renderer);require(release[i].event,"Lookup held-command event");MetalVertexConstantArenaTestAccess::holdCommand(*pair.f[i]->renderer,release[i].event,1);}
    const auto image=checker();auto other=S::targets();other.targets[0]+=333;other.targets[4]+=333;
    std::array<std::array<S::Batch,2>,4> batches;std::array<std::array<U::Batch,2>,4> queries;std::array<std::array<Capture,2>,4> caps,aux;
    auto encode=[&](unsigned frame,unsigned scale){for(unsigned i=0;i!=2;++i){auto& f=*pair.f[i];auto& b=batches[frame][i];b=S::batch(S::Kind::full,frame,11);I::Stream stream(f);
        stream.part(I::slice(b.work.commands,0,b.split));const auto before=I::Access::snapshot(*f.renderer);stream.part({b.work.commands[b.split]});if(jointStencilSupported())I::sameOpen(before,I::Access::snapshot(*f.renderer));
        const auto full=I::Access::snapshot(*f.renderer);stream.part({J::partialClear(b.primary,{4,4,12,12},.625f,29)});if(jointStencilSupported())I::sameOpen(full,I::Access::snapshot(*f.renderer));
        auto& q=queries[frame][i];for(unsigned side=0;side!=2;++side)for(unsigned ref:{3u,7u,11u,29u})U::query(q,{S::probe(b.primary,side,S::depths[(frame+side)%4],ref)},ref==11?96:ref==29?32:0);
        stream.part(q.commands);auto d=textureDraw(image,other,frame&1);stream.part({S::clear(other,49,.9375f,193),U::command(d)});
        U::Batch present;U::present(present);stream.part({present.commands.front()});const auto lookup=f.renderer->stateLookupInfo();stream.part({U::command(d)});
        if(i){const auto hit=f.renderer->stateLookupInfo();require(hit.samplerRequests==lookup.samplerRequests+1&&hit.samplerPrimaryHits+hit.samplerSecondaryHits==lookup.samplerPrimaryHits+lookup.samplerSecondaryHits+1&&hit.samplerSlowRequests==lookup.samplerSlowRequests,"Warm sampler survives real resolve/encoder reset");}
        stream.part({present.commands.back()},true);caps[frame][i]=S::capture(f,b.primary);aux[frame][i]=S::capture(f,other);ledger(*f.renderer);
        if(jointStencilSupported())require(f.renderer->inEncoderStencilInfo().applied==frame+1&&f.renderer->inEncoderPartialStencilInfo().applied==frame+1,"Full and partial helper work both exercised with lookup OFF and ON");
        (void)scale;}
        pair.submit();};
    for(unsigned frame=0;frame!=3;++frame)encode(frame,2);
    for(auto& f:pair.f){std::vector<MetalFrameTimings> none;f->renderer->takeCompletedTimings(none);require(none.empty(),"Three actual lookup commands remain held, not fake-completed");}
    for(auto& r:release)r.signal();pair.wait();
    auto verify=[&](unsigned frame,unsigned scale){for(unsigned i=0;i!=2;++i){S::verify(caps[frame][i],batches[frame][i],scale);U::verify(queries[frame][i]);S::same(caps[frame][0],caps[frame][i]);S::same(aux[frame][0],aux[frame][i]);constantRaw(aux[frame][i],frame&1?std::array<uint16_t,4>{0x3400,0,0x3a00,0x3c00}:std::array<uint16_t,4>{0,0,0x3c00,0x3c00});require(caps[frame][i].frameId==frame+1&&aux[frame][i].frameId==frame+1,"Held outputs retain their exact immutable frame identity");}};
    for(unsigned frame=0;frame!=3;++frame)verify(frame,2);
    for(auto& f:pair.f)require(f->renderer->resizeRenderTarget(16,16,1),"Resize after all held commands retire");encode(3,1);pair.wait();verify(3,1);for(unsigned frame=0;frame!=3;++frame)verify(frame,2);
}
inline void run(){Restore restore;for(unsigned scale:{1u,2u}){depthTransitions(scale);samplerTransitions(scale);}heldAndResize();std::fprintf(stderr,"[MetalStateLookup] PASS actual depth AABBAA/ref, sampler ABAB/MRU2/normalized fields/forcePoint, raw C/D/stencil/query, held3/helpers/resolve/resize/proofs\n");}
}
inline void runMetalStateLookupTests(){DarkRecomp::MetalStateLookupRegression::run();}
