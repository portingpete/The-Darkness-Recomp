#pragma once
#include "metal_preclear_stencil_tests.h"
#include "renderer/metal/in_encoder_stencil_test_access.h"

namespace DarkRecomp::MetalInEncoderStencilRegression {
using namespace Native;
namespace S=MetalPreclearStencilRegression;
namespace P=MetalDisplayPrecisionRegression;
namespace U=MetalUnusedDepthRegression;
using Access=MetalInEncoderStencilTestAccess;
using Capture=MetalPreclearStencilTestAccess::Capture;
using S::require;
struct Restore {
    S::Environment pilot{"DARK_METAL_IN_ENCODER_STENCIL_CLEAR","0"};
    S::Environment retained{"DARK_METAL_RETAIN_DEPTH_COLOR","0"};
    S::Environment omitted{"DARK_METAL_OMIT_UNUSED_DEPTH","0"};
    S::Restore oldPoliciesAndProof;
};
struct Pair {
    std::array<std::unique_ptr<P::Fixture>,2> f;
    Pair(unsigned scale=1,unsigned width=S::extent,unsigned height=S::extent,bool preflight=false) {
        for(unsigned i=0;i!=2;++i) {
            S::Environment flag("DARK_METAL_IN_ENCODER_STENCIL_CLEAR",i?"1":"0");
            f[i]=std::make_unique<P::Fixture>(width*scale,height*scale,false,scale);
            require(f[i]->renderer->inEncoderStencilInfo().requested==bool(i),"Independent constructor-fixed stencil-clear policies");
            if(i&&preflight)Access::forcePreflightMiss(*f[i]->renderer);
        }
    }
    void submit() {
        for(auto& x:f)x->submit();
        require(P::sameProof(f[0]->source,f[1]->source)&&P::sameProof(f[0]->pending.back(),f[1]->pending.back()),
            "Same original source and complete encode receipts for both stencil transports");
    }
    void wait(){for(auto& x:f)x->wait();}
};
struct Stream {
    P::Fixture& f;FrameIntegrityAccumulator source;unsigned index=0;
    explicit Stream(P::Fixture& value):f(value){source.begin(integrityCollectionEpoch(),++f.frame);}
    void part(const std::vector<SimpleMesh>& commands,bool last=false) {
        for(const auto& command:commands){(void)command;source.record(FrameIntegrityOutcome::accepted);}
        PreviewFramePart p;p.first=index==0;p.last=last;p.integrity=source.part(index++,last);
        f.renderer->render(commands,p);
        if(last){f.source=source.snapshot();require(f.source.complete(),"Owned stencil packet source completes exactly once");}
    }
};
inline std::vector<SimpleMesh> slice(const std::vector<SimpleMesh>& x,size_t a,size_t b){return {x.begin()+a,x.begin()+b};}
inline void sameOpen(const Access::Snapshot& a,const Access::Snapshot& b) {
    require(a.command&&a.encoder&&a.generation&&a.colorResource&&a.depthResource&&
        a.command==b.command&&a.encoder==b.encoder&&a.generation==b.generation&&
        a.renderEncoders==b.renderEncoders&&a.submittedCount==b.submittedCount&&
        a.colorResource==b.colorResource&&a.depthResource==b.depthResource&&
        a.colorWidth==b.colorWidth&&a.colorHeight==b.colorHeight&&a.depthWidth==b.depthWidth&&a.depthHeight==b.depthHeight,
        "Full stencil helper must retain the exact real command/encoder/generation/attachments without submission");
}
inline void ledger(const P::Fixture& f,uint64_t applied) {
    const auto i=f.renderer->inEncoderStencilInfo();
    const uint64_t reasons=i.fallbackFlags+i.fallbackPolicy+i.fallbackQuery+i.fallbackNoEncoder+i.fallbackMissing+
        i.fallbackGrowthOrOverflow+i.fallbackPartial+i.fallbackIdentity+i.fallbackShape+i.fallbackPreflight;
    require(i.applied==applied&&i.helperDraws==applied&&i.sameEncoderApplications==applied&&i.sameCommandApplications==applied&&
        !i.newEncoderDelta&&!i.newSubmittedDelta&&i.fallbacks==reasons&&i.calls==i.applied+i.fallbacks,
        "Stencil helper ledger must describe actual same-encoder work and disjoint original-path declines");
    if(applied)require(i.eligible>=applied&&i.lastAppliedFrame==f.frame&&i.lastEncoderBefore&&
        i.lastEncoderBefore==i.lastEncoderAfter&&i.lastCommandBefore&&i.lastCommandBefore==i.lastCommandAfter,
        "Actual stencil applications retain their owned current-frame encoder and command");
}
inline void controlLedger(const P::Fixture& f){const auto i=f.renderer->inEncoderStencilInfo();require(!i.requested&&!i.calls&&!i.applied&&!i.helperDraws&&!i.fallbacks,"OFF policy performs no optional counter work");}
inline void inEncoderCaseTest(S::Kind kind,unsigned scale,unsigned rectangle=0,bool closed=false,bool preflight=false) {
    Pair pair(scale,S::extent,S::extent,preflight);std::array<S::Batch,2> batches;std::array<Capture,2> caps,other;
    for(unsigned i=0;i!=2;++i) {
        auto& f=*pair.f[i];auto& b=batches[i];b=S::batch(kind,0,11,rectangle);
        Stream stream(f);stream.part(slice(b.work.commands,0,b.split));
        if(closed) {
            // A real resolve is a legal barrier inside an unfinished packet;
            // the existing raw-capture seam deliberately requires a sealed one.
            auto r=std::make_shared<WorldResolve>();static_cast<WorldSurfaceTargets&>(*r)=b.primary;
            r->viewport=r->rectangle={0,0,S::extent,S::extent};r->destination={97800,0x6000,S::extent,S::extent,6,0};
            SimpleMesh m;m.worldResolve=r;stream.part({m});
        }
        const auto before=Access::snapshot(*f.renderer);
        stream.part(slice(b.work.commands,b.split,b.split+1));const auto after=Access::snapshot(*f.renderer);
        const bool applied=S::positive(kind)&&!closed&&!preflight;
        if(i&&applied)sameOpen(before,after);
        if(i&&(closed||preflight))require(!after.encoder,"Declined preflight/closed-encoder case must use the original standalone clear");
        stream.part(slice(b.work.commands,b.split+1,b.work.commands.size()),true);
        caps[i]=S::capture(f,b.primary);
        if(kind==S::Kind::mismatch||kind==S::Kind::missing)other[i]=S::capture(f,b.other);
        if(i)ledger(f,applied?1:0);else controlLedger(f);
    }
    pair.submit();pair.wait();
    for(unsigned i=0;i!=2;++i){S::verify(caps[i],batches[i],scale);S::same(caps[0],caps[i]);U::verify(batches[i].work);
        if(kind==S::Kind::mismatch||kind==S::Kind::missing){S::verify(other[i],batches[i],scale,true);S::same(other[0],other[i]);}}
    const auto x=pair.f[1]->renderer->inEncoderStencilInfo();
    if(kind==S::Kind::partial)require(x.fallbackPartial==1,"Real partial stencil clear declines");
    if(kind==S::Kind::mismatch)require(x.fallbackIdentity==1,"Real different allocated depth owner declines");
    if(kind==S::Kind::missing)require(x.fallbackMissing==1,"New depth owner does not masquerade as the open attachment");
    if(kind==S::Kind::growth)require(x.fallbackGrowthOrOverflow==1,"Actual depth growth uses the original clear");
    if(kind==S::Kind::query)require(x.fallbackQuery==1,"Active visibility query excludes the clear helper");
    if(closed)require(x.fallbackNoEncoder==1,"Actual closed encoder declines");
    if(preflight)require(x.fallbackPreflight==1,"Unavailable preflight input preserves the original clear with no GPU failure/replay");
}
inline void stateRestore() {
    Pair pair;const auto t=S::targets();std::array<U::Batch,2> batches;std::array<Capture,2> caps;
    for(unsigned i=0;i!=2;++i) {
        auto& f=*pair.f[i];auto& b=batches[i];Stream stream(f);
        stream.part({S::clear(t,49,.9375f,193),U::command(S::seed(t,0,0)),U::command(S::seed(t,1,0))});
        const auto before=Access::snapshot(*f.renderer);stream.part({S::clear(t,32,.625f,11)});
        const auto after=Access::snapshot(*f.renderer);if(i)sameOpen(before,after);
        // SAME preceding shader/constants/state must restore its right scissor,
        // stencil reference and complete slot0 after the helper overwrote them.
        stream.part({U::command(S::seed(t,1,0))});if(i)sameOpen(after,Access::snapshot(*f.renderer));
        stream.part({U::command(S::seed(t,0,2))});
        for(unsigned side=0;side!=2;++side)for(unsigned ref:{3u,7u,11u})
            U::query(b,{S::probe(t,side,S::depths[side?1:2],ref)},ref==(side?7u:3u)?S::extent*S::extent/2:0);
        stream.part(b.commands,true);caps[i]=S::capture(f,t);if(i)ledger(f,1);else controlLedger(f);
    }
    pair.submit();pair.wait();
    for(unsigned i=0;i!=2;++i){U::verify(batches[i]);for(unsigned y=0;y!=S::extent;++y)for(unsigned x=0;x!=S::extent;++x){
        const unsigned index=x<S::extent/2?2:1;std::array<uint16_t,4> actual{};
        std::memcpy(actual.data(),static_cast<const uint8_t*>(caps[i].color.contents)+y*caps[i].colorRowBytes+x*8,8);
        require(actual==S::halves[index],"Later identical/new world bindings restore exact raw color writes");
        P::equal(P::raw(caps[i].depth,caps[i].depthRowBytes,x,y),S::depthBits[index],"World depth writes restored after nil-fragment helper",x,y);
    }S::same(caps[0],caps[i]);}
}
inline void policyAndVisibility(const char* key,bool visibility=false) {
    S::Environment conflict(key,"1");Pair pair;std::array<S::Batch,2> batches;std::array<Capture,2> caps;
    for(unsigned i=0;i!=2;++i){auto& f=*pair.f[i];auto& b=batches[i];b=S::batch(S::Kind::full);Stream stream(f);
        if(visibility){
            U::Batch prefix;U::query(prefix,{S::seed(b.primary,0,0),S::seed(b.primary,1,0)},S::extent*S::extent);
            std::vector<SimpleMesh> commands{b.work.commands[0]};commands.insert(commands.end(),prefix.commands.begin(),prefix.commands.end());
            stream.part(commands);b.work.queries.insert(b.work.queries.end(),prefix.queries.begin(),prefix.queries.end());
            const auto state=Access::snapshot(*f.renderer);require(state.encoder&&state.visibility&&!state.activeQuery,"Actual ended query retains a visibility-equipped encoder");
        }else stream.part(slice(b.work.commands,0,b.split));
        stream.part(slice(b.work.commands,b.split,b.split+1));stream.part(slice(b.work.commands,b.split+1,b.work.commands.size()),true);
        caps[i]=S::capture(f,b.primary);if(i)ledger(f,0);else controlLedger(f);
    }
    pair.submit();pair.wait();for(unsigned i=0;i!=2;++i){S::verify(caps[i],batches[i],1);S::same(caps[0],caps[i]);U::verify(batches[i].work);}
    const auto x=pair.f[1]->renderer->inEncoderStencilInfo();require(visibility?x.fallbackQuery==1:x.fallbackPolicy==1,"Real visibility or conflicting policy uses the original path");
}
inline void nativeCoverage() {
    constexpr unsigned w=1720,h=720,scale=2;Pair pair(scale,w,h);const auto t=S::targets();std::array<U::Batch,2> batches;std::array<Capture,2> caps;
    const auto seed=[&](unsigned side){auto d=S::seed(t,side,0);d.viewport={0,0,w,h};U::scissor(d,side*w/2,0,(side+1)*w/2,h);return d;};
    const auto clear=[&](unsigned flags){auto c=std::make_shared<WorldClear>(*S::clear(t,flags,.9375f,255).worldClear);c->viewport={0,0,w,h};SimpleMesh m;m.worldClear=c;return m;};
    for(unsigned i=0;i!=2;++i){auto& f=*pair.f[i];Stream stream(f);stream.part({clear(49),U::command(seed(0)),U::command(seed(1))});
        const auto before=Access::snapshot(*f.renderer);stream.part({clear(32)});if(i)sameOpen(before,Access::snapshot(*f.renderer));
        for(unsigned side=0;side!=2;++side)for(unsigned ref:{3u,7u,255u}){auto d=S::probe(t,side,S::depths[side],ref);d.viewport={0,0,w,h};U::scissor(d,side*w/2,0,(side+1)*w/2,h);U::query(batches[i],{d},ref==255?w*h/2:0);}
        stream.part(batches[i].commands,true);caps[i]=S::capture(f,t);if(i)ledger(f,1);else controlLedger(f);
    }
    pair.submit();pair.wait();for(unsigned i=0;i!=2;++i){const auto& c=caps[i];require(c.colorWidth==3440&&c.colorHeight==1440&&c.depthWidth==3440&&c.depthHeight==1440,"Actual native ultrawide color/depth extents");U::verify(batches[i]);
        for(unsigned y=0;y!=1440;++y)for(unsigned x=0;x!=3440;++x){const unsigned side=x>=1720;std::array<uint16_t,4> actual{};std::memcpy(actual.data(),static_cast<const uint8_t*>(c.color.contents)+y*c.colorRowBytes+x*8,8);require(actual==S::halves[side],"Every native half color bit is preserved");P::equal(P::raw(c.depth,c.depthRowBytes,x,y),S::depthBits[side],"Every native Depth32 bit is preserved",x,y);}S::same(caps[0],c);
    }
}
inline void blendStoreBoundary() {
    Pair pair(2);const auto t=S::targets();std::array<U::Batch,2> queries;std::array<Capture,2> caps;
    constexpr std::array<EngineVector,8> before{{{16,8,4,.5f},{256.12553f,128.06277f,64.03139f,.33339f},
        {.100031f,.33339f,.50027f,.71737f},{1024.5001f,512.25006f,256.12503f,.4999f},
        {.9997558f,1.0004884f,.000030517f,.5002442f},{-256.12553f,-128.06277f,-64.03139f,.23457f},
        {63.98438f,31.99219f,15.996095f,.6667f},{.000061050f,.000122100f,.000244200f,.875123f}}};
    constexpr std::array<EngineVector,8> after{{{-15.75f,-7.5f,-3.25f,.125f},{-256,-128,-64,.125f},
        {.07113f,.17319f,.03137f,.11713f},{-1024,-512,-256,.1231f},
        {.0002443f,-.0004882f,.000030517f,.24991f},{256,128,64,.65431f},
        {-63.75f,-31.5f,-15.25f,.1111f},{.33333334f,.16666667f,.083333336f,.062333f}}};
    for(unsigned i=0;i!=2;++i){auto& f=*pair.f[i];Stream stream(f);
        auto initial=std::make_shared<WorldClear>(*S::clear(t,49,.9375f,193).worldClear);initial->color={0,0,0,0};
        SimpleMesh m;m.worldClear=initial;std::vector<SimpleMesh> first{m},last;
        for(unsigned stripe=0;stripe!=8;++stripe){
            auto a=S::seed(t,0,0);a.constants.vectors[10]=before[stripe];
            U::put(a.attributes.data()+92,0x110400e);a.attributes[144]=a.attributes[145]=2; // One*source + One*destination.
            U::scissor(a,stripe*2,0,stripe*2+2,S::extent);first.push_back(U::command(a));
            auto b=U::probe(after[stripe],S::depths[0],11);static_cast<WorldSurfaceTargets&>(b)=t;
            U::put(b.attributes.data()+92,0x110400a);b.attributes[144]=b.attributes[145]=2;
            U::scissor(b,stripe*2,0,stripe*2+2,S::extent);last.push_back(U::command(b));
            for(unsigned ref:{3u,11u}){auto d=S::probe(t,0,S::depths[0],ref);U::scissor(d,stripe*2,0,stripe*2+2,S::extent);U::query(queries[i],{d},ref==11?2*S::extent:0);}
        }
        stream.part(first);const auto open=Access::snapshot(*f.renderer);stream.part({S::clear(t,32,.625f,11)});
        const auto cleared=Access::snapshot(*f.renderer);if(i)sameOpen(open,cleared);
        stream.part(last);if(i)sameOpen(cleared,Access::snapshot(*f.renderer));
        stream.part(queries[i].commands,true);caps[i]=S::capture(f,t);if(i)ledger(f,1);else controlLedger(f);
    }
    pair.submit();pair.wait();
    for(unsigned i=0;i!=2;++i){const auto& c=caps[i];U::verify(queries[i]);S::same(caps[0],c);
        for(unsigned y=0;y!=c.depthHeight;++y)for(unsigned x=0;x!=c.depthWidth;++x){
            P::equal(P::raw(c.depth,c.depthRowBytes,x,y),S::depthBits[0],"Additive recurrence must preserve every exact depth word",x,y);
            if(x<4){std::array<uint16_t,4> got{};std::memcpy(got.data(),static_cast<const uint8_t*>(c.color.contents)+y*c.colorRowBytes+x*8,8);
                require(got==std::array<uint16_t,4>{0x3400,0x3800,0x3a00,0x3900},"Independent exact-binary cancellation witness prevents matched-empty blend output");}
        }
        // All other hostile fractional/HDR half conversions use the actual
        // ordinary Store/Load hardware baseline, without inventing tie rules.
    }
}
inline void heldAndResize() {
    Pair pair(2);std::array<P::Release,2> release; // Release BEFORE Pair teardown on every unwind.
    for(unsigned i=0;i!=2;++i){release[i].event=MetalVertexConstantArenaTestAccess::makeEvent(*pair.f[i]->renderer);require(release[i].event,"Stencil command hold event");MetalVertexConstantArenaTestAccess::holdCommand(*pair.f[i]->renderer,release[i].event,1);}
    std::array<std::array<S::Batch,2>,3> batches;std::array<std::array<Capture,2>,3> caps;
    for(unsigned frame=0;frame!=3;++frame){for(unsigned i=0;i!=2;++i){auto& f=*pair.f[i];auto& b=batches[frame][i];b=S::batch(S::Kind::full,frame,std::array<unsigned,3>{0,11,255}[frame]);Stream stream(f);stream.part(slice(b.work.commands,0,b.split));const auto before=Access::snapshot(*f.renderer);stream.part(slice(b.work.commands,b.split,b.split+1));if(i)sameOpen(before,Access::snapshot(*f.renderer));stream.part(slice(b.work.commands,b.split+1,b.work.commands.size()),true);caps[frame][i]=S::capture(f,b.primary);b.work.commands.clear();if(i)ledger(f,frame+1);}pair.submit();}
    for(auto& f:pair.f){std::vector<MetalFrameTimings> none;f->renderer->takeCompletedTimings(none);require(none.empty(),"Three actual stencil commands remain held");}
    for(auto& r:release)r.signal();pair.wait();
    for(unsigned frame=0;frame!=3;++frame)for(unsigned i=0;i!=2;++i){S::verify(caps[frame][i],batches[frame][i],2);S::same(caps[frame][0],caps[frame][i]);U::verify(batches[frame][i].work);require(caps[frame][i].frameId==frame+1,"Held capture keeps its actual immutable frame identity");}
    for(auto& f:pair.f)require(f->renderer->resizeRenderTarget(S::extent,S::extent,1),"Resize after all held commands completed");
    std::array<S::Batch,2> after;std::array<Capture,2> resized;
    for(unsigned i=0;i!=2;++i){auto& f=*pair.f[i];after[i]=S::batch(S::Kind::clampedFull,3);Stream stream(f);stream.part(slice(after[i].work.commands,0,after[i].split));const auto before=Access::snapshot(*f.renderer);stream.part(slice(after[i].work.commands,after[i].split,after[i].split+1));if(i)sameOpen(before,Access::snapshot(*f.renderer));stream.part(slice(after[i].work.commands,after[i].split+1,after[i].work.commands.size()),true);resized[i]=S::capture(f,after[i].primary);if(i)ledger(f,4);}pair.submit();pair.wait();
    for(unsigned i=0;i!=2;++i){S::verify(resized[i],after[i],1);S::same(resized[0],resized[i]);U::verify(after[i].work);}
    for(unsigned frame=0;frame!=3;++frame)for(unsigned i=0;i!=2;++i)S::verify(caps[frame][i],batches[frame][i],2);
}
inline void rejectedAfterClear() {
    Pair pair;std::array<S::Batch,2> batches;std::array<Capture,2> caps;
    std::array<FrameIntegrityProof,2> failed;std::array<MetalFrameTimings,2> retired;
    for(unsigned i=0;i!=2;++i){auto& f=*pair.f[i];auto& b=batches[i];b=S::batch(S::Kind::full);Stream stream(f);
        stream.part(slice(b.work.commands,0,b.split));const auto before=Access::snapshot(*f.renderer);
        stream.part(slice(b.work.commands,b.split,b.split+1));if(i)sameOpen(before,Access::snapshot(*f.renderer));
        auto invalid=S::seed(b.primary,0,0);invalid.geometry.indexCount=7; // Actual owned buffer has only six indices.
        stream.part({U::command(invalid)});stream.part(slice(b.work.commands,b.split+1,b.work.commands.size()),true);
        caps[i]=S::capture(f,b.primary);if(i)ledger(f,1);else controlLedger(f);
        f.renderer->submitToGpu();failed[i]=f.renderer->frameIntegrity();
        require(failed[i].known&&failed[i].sealed&&!failed[i].complete()&&failed[i].frameId==f.frame&&
            failed[i].epoch==f.source.epoch&&failed[i].counts.rejected==1,
            "Later rejected original geometry must leave immutable incomplete evidence after an encoded clear");
        f.renderer->waitForGpu();std::vector<MetalFrameTimings> completed;f.renderer->takeCompletedTimings(completed);
        require(completed.size()==1&&completed[0].gpuSucceeded&&completed[0].gpuMilliseconds>0&&
            !completed[0].droppedCompletionRecords&&P::sameProof(completed[0].completedIntegrity,failed[i]),
            "Actual GPU completion retains the same failed encode receipt without replay or repair");retired[i]=completed[0];
        S::verify(caps[i],b,1);U::verify(b.work);
    }
    require(P::sameProof(failed[0],failed[1]),"Original rejection proof is identical under both clear policies");S::same(caps[0],caps[1]);
    for(unsigned i=0;i!=2;++i){auto& f=*pair.f[i];auto b=S::batch(S::Kind::full,1);Stream stream(f);
        stream.part(slice(b.work.commands,0,b.split));const auto before=Access::snapshot(*f.renderer);stream.part(slice(b.work.commands,b.split,b.split+1));if(i)sameOpen(before,Access::snapshot(*f.renderer));stream.part(slice(b.work.commands,b.split+1,b.work.commands.size()),true);
        const auto cap=S::capture(f,b.primary);f.submit();f.wait();S::verify(cap,b,1);U::verify(b.work);if(i)ledger(f,2);
        require(!retired[i].completedIntegrity.complete()&&P::sameProof(retired[i].completedIntegrity,failed[i]),"A later valid frame cannot repair the earlier incomplete GPU receipt");
    }
}
inline void run(){Restore restore;
    for(unsigned scale:{1u,2u}){
        for(auto kind:{S::Kind::full,S::Kind::explicitFull,S::Kind::clampedFull,S::Kind::alias,S::Kind::mismatch,S::Kind::missing,S::Kind::growth,S::Kind::query,S::Kind::flags0,S::Kind::depthOnly,S::Kind::depthAndStencil,S::Kind::colorAndStencil})inEncoderCaseTest(kind,scale);
        for(unsigned rectangle=0;rectangle!=7;++rectangle)inEncoderCaseTest(S::Kind::partial,scale,rectangle);
        inEncoderCaseTest(S::Kind::full,scale,0,true);inEncoderCaseTest(S::Kind::full,scale,0,false,true);
    }
    stateRestore();policyAndVisibility("DARK_METAL_PRECLEAR_STENCIL_DISCARD");policyAndVisibility("DARK_METAL_ADJACENT_CLEAR_FUSION");policyAndVisibility("DARK_METAL_COALESCE_QUERIES");policyAndVisibility("DARK_METAL_COALESCE_QUERIES",true);
    nativeCoverage();blendStoreBoundary();heldAndResize();rejectedAfterClear();
    std::fprintf(stderr,"[MetalInEncoderStencil] PASS exact raw color/depth, stencil/query references, same-encoder ownership, cache restoration, guards, native3440, held3 and resize\n");
}
}
inline void runMetalInEncoderStencilTests(){DarkRecomp::MetalInEncoderStencilRegression::run();}
