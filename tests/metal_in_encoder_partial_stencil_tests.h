#pragma once
#include "metal_in_encoder_stencil_tests.h"
#include "renderer/metal/in_encoder_partial_stencil_test_access.h"

namespace DarkRecomp::MetalInEncoderPartialStencilRegression {
using namespace Native;
namespace I=MetalInEncoderStencilRegression;
namespace S=MetalPreclearStencilRegression;
namespace P=MetalDisplayPrecisionRegression;
namespace U=MetalUnusedDepthRegression;
using Access=MetalInEncoderPartialStencilTestAccess;
using Snapshot=MetalInEncoderStencilTestAccess;
using Capture=MetalPreclearStencilTestAccess::Capture;
using S::require;
struct Restore {
    S::Environment full{"DARK_METAL_IN_ENCODER_STENCIL_CLEAR","1"};
    S::Environment partial{"DARK_METAL_IN_ENCODER_PARTIAL_STENCIL_CLEAR","0"};
    S::Environment retained{"DARK_METAL_RETAIN_DEPTH_COLOR","0"},omitted{"DARK_METAL_OMIT_UNUSED_DEPTH","0"};
    S::Restore proofAndOldPolicies;
};
struct Pair {
    std::array<std::unique_ptr<P::Fixture>,2> f;
    Pair(unsigned scale=1,unsigned w=S::extent,unsigned h=S::extent,bool preflight=false) {
        for(unsigned i=0;i!=2;++i){S::Environment flag("DARK_METAL_IN_ENCODER_PARTIAL_STENCIL_CLEAR",i?"1":"0");
            f[i]=std::make_unique<P::Fixture>(w*scale,h*scale,false,scale);
            require(f[i]->renderer->inEncoderStencilInfo().requested&&f[i]->renderer->inEncoderPartialStencilInfo().requested==bool(i),
                "Full clear is fixed ON while only partial policy varies");
            if(i&&preflight)Access::forcePreflightMiss(*f[i]->renderer);
        }
    }
    void submit(){for(auto& x:f)x->submit();require(P::sameProof(f[0]->source,f[1]->source)&&P::sameProof(f[0]->pending.back(),f[1]->pending.back()),"Partial clear preserves exact original source/encode receipts");}
    void wait(){for(auto& x:f)x->wait();}
};
inline void ledger(const P::Fixture& f,uint64_t applied){const auto x=f.renderer->inEncoderPartialStencilInfo();
    require(x.requested&&x.applied==applied&&x.helperDraws==applied&&x.sameEncoderApplications==applied&&x.sameCommandApplications==applied&&
        !x.newEncoderDelta&&!x.newSubmittedDelta&&x.calls==x.applied+x.fallbacks&&x.fallbacks==x.fallbackFlags+x.fallbackPolicy+x.fallbackQuery+
        x.fallbackNoEncoder+x.fallbackMissing+x.fallbackGrowthOrOverflow+x.fallbackEmpty+x.fallbackFull+x.fallbackIdentity+x.fallbackShape+x.fallbackNonfiniteDepth+x.fallbackPreflight,
        "Partial-only encoding ledger conserves actual applications and disjoint declines");
    if(applied)require(x.lastAppliedFrame==f.frame&&x.lastEncoderBefore&&x.lastEncoderBefore==x.lastEncoderAfter&&x.lastCommandBefore&&x.lastCommandBefore==x.lastCommandAfter,"Partial helper retains the exact current command/encoder");
}
inline void control(const P::Fixture& f){const auto x=f.renderer->inEncoderPartialStencilInfo();require(!x.requested&&!x.calls&&!x.applied&&!x.helperDraws&&!x.fallbacks,"OFF partial policy does no optional counter work");}
inline SimpleMesh partialClear(const WorldSurfaceTargets& t,std::array<int32_t,4> r,float z=.625f,unsigned ref=11){auto c=std::make_shared<WorldClear>(*S::clear(t,32,z,ref).worldClear);c->rectangle=r;SimpleMesh m;m.worldClear=c;return m;}
enum class Guard { none,owner,query,visibility,closed,preflight,empty,clippedEmpty };
inline void partialCase(unsigned scale,unsigned rectangle=0,Guard guard=Guard::none){
    S::Environment coalesce("DARK_METAL_COALESCE_QUERIES",guard==Guard::visibility?"1":"0");
    Pair pair(scale,S::extent,S::extent,guard==Guard::preflight);std::array<S::Batch,2> batches;std::array<Capture,2> caps;
    constexpr std::array<float,7> depths{-2.0f,-0.0f,.625f,1.0f,2.0f,.125f,.75f};
    for(unsigned i=0;i!=2;++i){auto& f=*pair.f[i];auto& b=batches[i];b=S::batch(S::Kind::partial,0,11,rectangle);I::Stream stream(f);
        auto c=std::make_shared<WorldClear>(*b.work.commands[b.split].worldClear);c->depth=depths[rectangle];b.work.commands[b.split].worldClear=c;
        auto first=I::slice(b.work.commands,0,b.split);std::shared_ptr<WorldQuery> active;
        if(guard==Guard::owner){auto other=b.primary;other.targets[4]+=99;
            first.push_back(S::clear(other,48,.9375f,193));first.push_back(U::command(S::seed(other,0,0)));first.push_back(U::command(S::seed(other,1,0)));
        }
        if(guard==Guard::query||guard==Guard::visibility){active=std::make_shared<WorldQuery>();active->result=std::make_shared<WorldQueryResult>();SimpleMesh begin;begin.worldQuery=active;begin.worldQueryBegin=true;first.insert(first.begin()+1,begin);
            if(guard==Guard::visibility){SimpleMesh end;end.worldQuery=active;first.push_back(end);}b.work.queries.push_back({active->result,S::extent*S::extent});
        }
        if(guard==Guard::empty||guard==Guard::clippedEmpty){c->rectangle=guard==Guard::empty?std::array<int32_t,4>{4,4,4,12}:std::array<int32_t,4>{-5,0,-1,8};
            b.work.commands.resize(b.split+1);b.work.queries.clear();
            for(unsigned side=0;side!=2;++side)for(unsigned ref:{3u,7u,11u})U::query(b.work,{S::probe(b.primary,side,S::depths[side],ref)},ref==(side?7u:3u)?S::extent*S::extent/2:0);
        }
        stream.part(first);
        if(guard==Guard::closed){auto r=std::make_shared<WorldResolve>();static_cast<WorldSurfaceTargets&>(*r)=b.primary;r->viewport=r->rectangle={0,0,S::extent,S::extent};r->destination={97900,0x7000,S::extent,S::extent,6,0};SimpleMesh m;m.worldResolve=r;stream.part({m});}
        const auto before=Snapshot::snapshot(*f.renderer);if(guard==Guard::visibility)require(before.encoder&&before.visibility&&!before.activeQuery,"Real closed query retains a visibility-equipped encoder");
        stream.part({b.work.commands[b.split]});const auto after=Snapshot::snapshot(*f.renderer);
        if(i&&guard==Guard::none)I::sameOpen(before,after);
        std::vector<SimpleMesh> tail;
        if(guard==Guard::query){SimpleMesh end;end.worldQuery=active;tail.push_back(end);}
        const auto rest=I::slice(b.work.commands,b.split+1,b.work.commands.size());tail.insert(tail.end(),rest.begin(),rest.end());stream.part(tail,true);
        caps[i]=S::capture(f,b.primary);if(i)ledger(f,guard==Guard::none?1:0);else control(f);
    }
    pair.submit();pair.wait();for(unsigned i=0;i!=2;++i){S::verify(caps[i],batches[i],scale);S::same(caps[0],caps[i]);U::verify(batches[i].work);}
    const auto x=pair.f[1]->renderer->inEncoderPartialStencilInfo();
    if(guard==Guard::none){const auto& r=batches[1].partialRectangle;require(x.lastScissorX==unsigned(r[0])*scale&&x.lastScissorY==unsigned(r[1])*scale&&x.lastScissorWidth==unsigned(r[2]-r[0])*scale&&x.lastScissorHeight==unsigned(r[3]-r[1])*scale&&x.lastDepthBits==std::bit_cast<uint32_t>(std::clamp(depths[rectangle],0.0f,1.0f)),"Actual partial scissor and uploaded clamped-Z bits match independent captured rectangle/depth");}
    if(guard==Guard::owner)require(x.fallbackIdentity==1,"Actual distinct open depth owner declines partial reuse");
    if(guard==Guard::query||guard==Guard::visibility)require(x.fallbackQuery==1,"Active/retained visibility must exclude the partial helper");
    if(guard==Guard::closed)require(x.fallbackNoEncoder==1,"Real resolve barrier leaves no encoder to reuse");
    if(guard==Guard::preflight)require(x.fallbackPreflight==1,"Partial preflight miss retains original work/proofs");
    if(guard==Guard::empty||guard==Guard::clippedEmpty)require(x.fallbackEmpty==1,"Zero-area clamped clear remains the original safe-empty path");
}
inline void fullUnchanged(){Pair pair;std::array<S::Batch,2> b;std::array<Capture,2> caps;
    for(unsigned i=0;i!=2;++i){auto& f=*pair.f[i];b[i]=S::batch(S::Kind::full);I::Stream stream(f);stream.part(I::slice(b[i].work.commands,0,b[i].split));
        const auto partialBefore=f.renderer->inEncoderPartialStencilInfo();const auto fullBefore=f.renderer->inEncoderStencilInfo();const auto open=Snapshot::snapshot(*f.renderer);
        stream.part({b[i].work.commands[b[i].split]});I::sameOpen(open,Snapshot::snapshot(*f.renderer));
        require(f.renderer->inEncoderPartialStencilInfo().calls==partialBefore.calls&&f.renderer->inEncoderStencilInfo().applied==fullBefore.applied+1,"Full path wins before any partial handler call in BOTH policies");
        stream.part(I::slice(b[i].work.commands,b[i].split+1,b[i].work.commands.size()),true);caps[i]=S::capture(f,b[i].primary);if(i)ledger(f,0);else control(f);
    }pair.submit();pair.wait();for(unsigned i=0;i!=2;++i){S::verify(caps[i],b[i],1);S::same(caps[0],caps[i]);U::verify(b[i].work);}
}
inline void policy(const char* key){S::Environment conflict(key,"1");Pair pair;std::array<S::Batch,2> b;std::array<Capture,2> caps;
    for(unsigned i=0;i!=2;++i){auto& f=*pair.f[i];b[i]=S::batch(S::Kind::partial);f.render(b[i].work.commands,true);caps[i]=S::capture(f,b[i].primary);if(i)ledger(f,0);else control(f);}
    pair.submit();pair.wait();for(unsigned i=0;i!=2;++i){S::verify(caps[i],b[i],1);S::same(caps[0],caps[i]);U::verify(b[i].work);}require(pair.f[1]->renderer->inEncoderPartialStencilInfo().fallbackPolicy==1,"Conflicting process policy retains the original partial clear");
}
inline void stateRestore(){Pair pair;const auto t=S::targets();std::array<U::Batch,2> q;std::array<Capture,2> caps;
    for(unsigned i=0;i!=2;++i){auto& f=*pair.f[i];I::Stream stream(f);stream.part({S::clear(t,49,.9375f,193),U::command(S::seed(t,0,0)),U::command(S::seed(t,1,0))});
        const auto before=Snapshot::snapshot(*f.renderer);stream.part({partialClear(t,{4,4,12,12})});const auto after=Snapshot::snapshot(*f.renderer);if(i)I::sameOpen(before,after);
        stream.part({U::command(S::seed(t,1,0))});if(i)I::sameOpen(after,Snapshot::snapshot(*f.renderer));
        auto changed=S::seed(t,0,2);U::scissor(changed,0,0,4,S::extent);stream.part({U::command(changed)});
        for(unsigned band=0;band!=3;++band)for(unsigned ref:{3u,7u,11u}){const unsigned left=band*4,right=band==2?16:left+4;auto d=S::probe(t,band==2?1:0,S::depths[band==0?2:band==1?0:1],ref);U::scissor(d,left,0,right,16);
            const uint64_t expected=band==0?(ref==3?64:0):band==1?(ref==3||ref==11?32:0):(ref==7?128:0);U::query(q[i],{d},expected);}
        auto inside=S::probe(t,0,S::depths[0],11);U::scissor(inside,4,4,8,12);U::query(q[i],{inside},32);
        stream.part(q[i].commands,true);caps[i]=S::capture(f,t);if(i)ledger(f,1);else control(f);
    }pair.submit();pair.wait();for(unsigned i=0;i!=2;++i){U::verify(q[i]);S::same(caps[0],caps[i]);for(unsigned y=0;y!=16;++y)for(unsigned x=0;x!=16;++x){const unsigned index=x<4?2:x<8?0:1;std::array<uint16_t,4> got{};std::memcpy(got.data(),static_cast<const uint8_t*>(caps[i].color.contents)+y*caps[i].colorRowBytes+x*8,8);require(got==S::halves[index],"Identical/new world state restores color outside and inside partial ROI");P::equal(P::raw(caps[i].depth,caps[i].depthRowBytes,x,y),S::depthBits[index],"World depth/bank/scissor state restored",x,y);}}
}
inline void nativeCoverage(){constexpr unsigned w=1720,h=720,scale=2;constexpr std::array<int32_t,4> r{137,91,1319,613};const auto t=S::targets();Pair pair(scale,w,h);std::array<U::Batch,2> q;std::array<Capture,2> caps;
    for(unsigned i=0;i!=2;++i){auto& f=*pair.f[i];I::Stream stream(f);auto c=std::make_shared<WorldClear>(*S::clear(t,49,.9375f,193).worldClear);c->viewport={0,0,w,h};SimpleMesh clear;clear.worldClear=c;std::vector<SimpleMesh> first{clear};for(unsigned side=0;side!=2;++side){auto d=S::seed(t,side,0);d.viewport={0,0,w,h};U::scissor(d,side*w/2,0,(side+1)*w/2,h);first.push_back(U::command(d));}stream.part(first);
        const auto before=Snapshot::snapshot(*f.renderer);auto pc=std::make_shared<WorldClear>(*partialClear(t,r).worldClear);pc->viewport={0,0,w,h};SimpleMesh pm;pm.worldClear=pc;stream.part({pm});if(i)I::sameOpen(before,Snapshot::snapshot(*f.renderer));
        for(unsigned side=0;side!=2;++side){const unsigned left=side*w/2,right=(side+1)*w/2,il=std::max(left,unsigned(r[0])),ir=std::min(right,unsigned(r[2]));const uint64_t inside=uint64_t(ir-il)*unsigned(r[3]-r[1]);for(unsigned ref:{3u,7u,11u}){auto d=S::probe(t,side,S::depths[side],ref);d.viewport={0,0,w,h};U::scissor(d,left,0,right,h);U::query(q[i],{d},ref==11?inside:ref==(side?7u:3u)?uint64_t(w/2)*h-inside:0);}auto d=S::probe(t,side,S::depths[side],11);d.viewport={0,0,w,h};U::scissor(d,il,r[1],ir,r[3]);U::query(q[i],{d},inside);}
        stream.part(q[i].commands,true);caps[i]=S::capture(f,t);if(i){ledger(f,1);const auto x=f.renderer->inEncoderPartialStencilInfo();require(x.lastScissorX==274&&x.lastScissorY==182&&x.lastScissorWidth==2364&&x.lastScissorHeight==1044,"Actual physical ultrawide partial ROI");}else control(f);
    }pair.submit();pair.wait();for(unsigned i=0;i!=2;++i){U::verify(q[i]);const auto& c=caps[i];require(c.colorWidth==3440&&c.colorHeight==1440&&c.depthWidth==3440&&c.depthHeight==1440,"Literal native3440x1440 attachments remain native");S::same(caps[0],c);for(unsigned y=0;y!=1440;++y)for(unsigned x=0;x!=3440;++x){const unsigned side=x>=1720;std::array<uint16_t,4> got{};std::memcpy(got.data(),static_cast<const uint8_t*>(c.color.contents)+y*c.colorRowBytes+x*8,8);require(got==S::halves[side],"Every raw native color word is unchanged inside/outside partial ROI");P::equal(P::raw(c.depth,c.depthRowBytes,x,y),S::depthBits[side],"Every raw native depth word is unchanged inside/outside partial ROI",x,y);}}
}
inline void blendBoundary(){Pair pair(2);const auto t=S::targets();std::array<U::Batch,2> q;std::array<Capture,2> caps;
    constexpr std::array<EngineVector,4> before{{{16,8,4,.5f},{256.12553f,128.06277f,64.03139f,.33339f},
        {.100031f,.33339f,.50027f,.71737f},{1024.5001f,512.25006f,256.12503f,.4999f}}};
    constexpr std::array<EngineVector,4> after{{{-15.75f,-7.5f,-3.25f,.125f},{-256,-128,-64,.125f},
        {.07113f,.17319f,.03137f,.11713f},{-1024,-512,-256,.1231f}}};
    for(unsigned i=0;i!=2;++i){auto& f=*pair.f[i];I::Stream stream(f);auto initial=std::make_shared<WorldClear>(*S::clear(t,49,.9375f,193).worldClear);initial->color={0,0,0,0};SimpleMesh clear;clear.worldClear=initial;std::vector<SimpleMesh> first{clear},last;
        for(unsigned stripe=0;stripe!=4;++stripe){const unsigned left=stripe*4,right=left+4,il=std::max(left,3u),ir=std::min(right,13u);const uint64_t inside=uint64_t(ir-il)*12;
            auto a=S::seed(t,0,0);a.constants.vectors[10]=before[stripe];U::put(a.attributes.data()+92,0x110400e);a.attributes[144]=a.attributes[145]=2;U::scissor(a,left,0,right,16);first.push_back(U::command(a));
            for(unsigned ref:{3u,11u}){auto b=U::probe(after[stripe],S::depths[0],ref);static_cast<WorldSurfaceTargets&>(b)=t;U::put(b.attributes.data()+92,0x110400a);b.attributes[144]=b.attributes[145]=2;U::scissor(b,left,0,right,16);last.push_back(U::command(b));
                auto d=S::probe(t,0,S::depths[0],ref);U::scissor(d,left,0,right,16);U::query(q[i],{d},ref==11?inside:64-inside);}
            auto d=S::probe(t,0,S::depths[0],11);U::scissor(d,il,2,ir,14);U::query(q[i],{d},inside);
        }
        stream.part(first);const auto beforeClear=Snapshot::snapshot(*f.renderer);stream.part({partialClear(t,{3,2,13,14})});const auto cleared=Snapshot::snapshot(*f.renderer);if(i)I::sameOpen(beforeClear,cleared);
        stream.part(last);if(i)I::sameOpen(cleared,Snapshot::snapshot(*f.renderer));stream.part(q[i].commands,true);caps[i]=S::capture(f,t);if(i)ledger(f,1);else control(f);
    }pair.submit();pair.wait();for(unsigned i=0;i!=2;++i){U::verify(q[i]);S::same(caps[0],caps[i]);const auto& c=caps[i];for(unsigned y=0;y!=c.depthHeight;++y)for(unsigned x=0;x!=c.depthWidth;++x){P::equal(P::raw(c.depth,c.depthRowBytes,x,y),S::depthBits[0],"Partial additive recurrence preserves exact depth everywhere",x,y);
            if(x<8){std::array<uint16_t,4> got{};std::memcpy(got.data(),static_cast<const uint8_t*>(c.color.contents)+y*c.colorRowBytes+x*8,8);require(got==std::array<uint16_t,4>{0x3400,0x3800,0x3a00,0x3900},"Independent binary cancellation witness covers both inside and outside the partial ROI");}}
        // Fractional/HDR conversion uses the actual ordinary Store/Load half
        // baseline; no assumed CPU tie rule or reduced-precision tolerance.
    }
}
inline void heldAndResize(){Pair pair(2);std::array<P::Release,2> release;
    for(unsigned i=0;i!=2;++i){release[i].event=MetalVertexConstantArenaTestAccess::makeEvent(*pair.f[i]->renderer);require(release[i].event,"Partial held-command event");MetalVertexConstantArenaTestAccess::holdCommand(*pair.f[i]->renderer,release[i].event,1);}
    std::array<std::array<S::Batch,2>,3> b;std::array<std::array<Capture,2>,3> caps;
    for(unsigned frame=0;frame!=3;++frame){for(unsigned i=0;i!=2;++i){auto& f=*pair.f[i];b[frame][i]=S::batch(S::Kind::partial,frame,std::array<unsigned,3>{0,11,255}[frame],std::array<unsigned,3>{0,5,6}[frame]);auto& work=b[frame][i];I::Stream stream(f);stream.part(I::slice(work.work.commands,0,work.split));const auto before=Snapshot::snapshot(*f.renderer);stream.part({work.work.commands[work.split]});if(i)I::sameOpen(before,Snapshot::snapshot(*f.renderer));stream.part(I::slice(work.work.commands,work.split+1,work.work.commands.size()),true);caps[frame][i]=S::capture(f,work.primary);work.work.commands.clear();if(i)ledger(f,frame+1);}pair.submit();}
    for(auto& f:pair.f){std::vector<MetalFrameTimings> none;f->renderer->takeCompletedTimings(none);require(none.empty(),"Three real partial-clear commands remain held");}for(auto& r:release)r.signal();pair.wait();
    for(unsigned frame=0;frame!=3;++frame)for(unsigned i=0;i!=2;++i){S::verify(caps[frame][i],b[frame][i],2);S::same(caps[frame][0],caps[frame][i]);U::verify(b[frame][i].work);require(caps[frame][i].frameId==frame+1,"Held partial captures retain exact immutable frame IDs");}
    for(auto& f:pair.f)require(f->renderer->resizeRenderTarget(16,16,1),"Partial resize after releasing held work");std::array<S::Batch,2> after;std::array<Capture,2> resized;
    for(unsigned i=0;i!=2;++i){auto& f=*pair.f[i];after[i]=S::batch(S::Kind::partial,3,11,1);auto& work=after[i];I::Stream stream(f);stream.part(I::slice(work.work.commands,0,work.split));const auto before=Snapshot::snapshot(*f.renderer);stream.part({work.work.commands[work.split]});if(i)I::sameOpen(before,Snapshot::snapshot(*f.renderer));stream.part(I::slice(work.work.commands,work.split+1,work.work.commands.size()),true);resized[i]=S::capture(f,work.primary);if(i)ledger(f,4);}pair.submit();pair.wait();for(unsigned i=0;i!=2;++i){S::verify(resized[i],after[i],1);S::same(resized[0],resized[i]);U::verify(after[i].work);}for(unsigned frame=0;frame!=3;++frame)for(unsigned i=0;i!=2;++i)S::verify(caps[frame][i],b[frame][i],2);
}
inline void run(){Restore restore;for(unsigned scale:{1u,2u}){for(unsigned r=0;r!=7;++r)partialCase(scale,r);for(auto g:{Guard::owner,Guard::query,Guard::visibility,Guard::closed,Guard::preflight,Guard::empty,Guard::clippedEmpty})partialCase(scale,0,g);}fullUnchanged();stateRestore();policy("DARK_METAL_PRECLEAR_STENCIL_DISCARD");policy("DARK_METAL_ADJACENT_CLEAR_FUSION");policy("DARK_METAL_COALESCE_QUERIES");nativeCoverage();blendBoundary();heldAndResize();std::fprintf(stderr,"[MetalInEncoderPartialStencil] PASS seven clamped ROIs, raw C/D/stencil inside/outside, native3440, state/blend/query/guards/full-path/held3/resize\n");}
}
inline void runMetalInEncoderPartialStencilTests(){DarkRecomp::MetalInEncoderPartialStencilRegression::run();}
