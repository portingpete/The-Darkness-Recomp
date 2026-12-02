#pragma once
#include "metal_display_precision_tests.h"
#include "renderer/metal/preclear_stencil_test_access.h"

namespace DarkRecomp::MetalPreclearStencilRegression {
using namespace Native;
namespace P = MetalDisplayPrecisionRegression;
namespace U = MetalUnusedDepthRegression;
using Access = MetalPreclearStencilTestAccess;
using Info = MetalPreclearStencilInfo;
constexpr unsigned extent = U::extent;
inline void require(bool value, const char *message) { if (!value) throw std::runtime_error(message); }
struct Environment {
    const char *name; std::optional<std::string> saved;
    Environment(const char *key, const char *value) : name(key) {
        if (const char *old = std::getenv(name)) saved = old;
        require(!setenv(name, value, 1), "Set preclear fixture environment");
    }
    ~Environment() { if (saved) setenv(name, saved->c_str(), 1); else unsetenv(name); }
};
struct Restore {
    Environment pilot{"DARK_METAL_PRECLEAR_STENCIL_DISCARD", "0"};
    Environment queries{"DARK_METAL_COALESCE_QUERIES", "0"};
    Environment adjacent{"DARK_METAL_ADJACENT_CLEAR_FUSION", "0"};
    Restore() { require(!integrityCollectionEpoch(), "Preclear fixture owns its proof epoch"); setFrameIntegrityCollectionEnabled(true); }
    ~Restore() { setFrameIntegrityCollectionEnabled(false); }
};
struct Triple {
    std::array<std::unique_ptr<P::Fixture>, 3> fixtures;
    Triple(unsigned scale = 1, bool fault = false) {
        for (unsigned i = 0; i != fixtures.size(); ++i) {
            Environment policy("DARK_METAL_PRECLEAR_STENCIL_DISCARD", i ? "1" : "0");
            fixtures[i] = std::make_unique<P::Fixture>(extent * scale, extent * scale, false, scale);
            if (i) Access::configure(*fixtures[i]->renderer, i == 1, fault);
            const auto info = fixtures[i]->renderer->preclearStencilInfo();
            require(info.requested == bool(i) && info.deferredAllStoreControl == (i == 1), "Three independent stencil-store policies");
        }
    }
    void submit() {
        for (auto &f : fixtures) f->submit();
        for (unsigned i = 1; i != fixtures.size(); ++i)
            require(P::sameProof(fixtures[0]->source, fixtures[i]->source) &&
                        P::sameProof(fixtures[0]->pending.back(), fixtures[i]->pending.back()),
                    "Stencil store policy must preserve exact complete source/encode receipts");
    }
    void wait() { for (auto &f : fixtures) f->wait(); }
};
enum class Kind { full, explicitFull, clampedFull, alias, partial, mismatch, missing, growth, query, flags0, depthOnly, depthAndStencil, colorAndStencil };
inline bool positive(Kind k) { return k == Kind::full || k == Kind::explicitFull || k == Kind::clampedFull || k == Kind::alias; }
constexpr std::array<EngineVector, 4> colors{{{0,.25f,1,1},{.125f,.75f,.5f,.5f},{.5f,1,.25f,.25f},{1,.5f,.125f,0}}};
constexpr std::array<std::array<uint16_t, 4>, 4> halves{{{0,0x3400,0x3c00,0x3c00},{0x3000,0x3a00,0x3800,0x3800},
    {0x3800,0x3c00,0x3400,0x3400},{0x3c00,0x3800,0x3000,0}}};
constexpr std::array<float, 4> depths{.125f,.25f,.5f,.75f};
constexpr std::array<uint32_t, 4> depthBits{0x3e000000,0x3e800000,0x3f000000,0x3f400000};
constexpr std::array<uint16_t, 4> clearHalf{0x3400,0x3800,0x3a00,0x3c00};
inline WorldSurfaceTargets targets(Kind kind = Kind::full) {
    WorldSurfaceTargets t; t.targets[0] = U::colorTarget; t.targets[4] = U::depthTarget;
    if (kind == Kind::alias) { t.surfaceBindings[0] = {0x80,0x31,true}; t.surfaceBindings[4] = {0x80,0x51,true}; }
    return t;
}
inline SimpleMesh clear(const WorldSurfaceTargets &t, unsigned flags, float depth, unsigned stencil) {
    auto c = std::make_shared<WorldClear>(); static_cast<WorldSurfaceTargets &>(*c) = t;
    c->viewport = {0,0,extent,extent}; c->flags = flags; c->depth = depth; c->stencil = stencil; c->color = {.25f,.5f,.75f,1};
    SimpleMesh m; m.worldClear = c; return m;
}
inline WorldDraw seed(const WorldSurfaceTargets &t, unsigned side, unsigned salt) {
    const unsigned index = (salt + side) % 4;
    auto d = U::draw(colors[index], depths[index]); static_cast<WorldSurfaceTargets &>(d) = t;
    U::put(d.attributes.data() + 92, 0x1104006); d.attributes[96] = 8;
    d.attributes[120] = 0x80; d.attributes[121] = 2; d.attributes[124] = side ? 7 : 3;
    d.attributes[125] = d.attributes[126] = 255;
    U::scissor(d, side * extent / 2, 0, (side + 1) * extent / 2, extent); return d;
}
inline WorldDraw probe(const WorldSurfaceTargets &t, unsigned side, float depth, unsigned stencil,
                       unsigned left = 0, unsigned right = extent) {
    auto d = U::probe({1,1,1,1}, depth, uint8_t(stencil)); static_cast<WorldSurfaceTargets &>(d) = t;
    // Probe only depth/stencil. Retaining a smaller color attachment here would
    // grow it to an already-expanded depth surface and obscure the independent
    // color-history witness in the growth control.
    d.targets[0] = 0; d.material = WorldMaterial::depth; d.fragmentName.clear();
    U::put(d.attributes.data() + 92, 0x4002); // Equal depth/stencil, no color or depth writes.
    U::scissor(d, std::max(left, side * extent / 2), 0, std::min(right, (side + 1) * extent / 2), extent); return d;
}
struct Batch {
    U::Batch work;
    WorldSurfaceTargets primary, other;
    Kind kind = Kind::full; unsigned salt = 0, clearValue = 11;
    std::array<int32_t,4> partialRectangle{4,4,12,12};
    size_t split = 0;
};
inline Batch batch(Kind kind, unsigned salt = 0, unsigned clearValue = 11, unsigned rectangleIndex = 0) {
    Batch b; b.primary = targets(kind); b.kind = kind; b.salt = salt; b.clearValue = clearValue;
    b.other = b.primary; b.other.targets[4] += 99;
    if (b.other.surfaceBindings[4].completed) ++b.other.surfaceBindings[4].info;
    b.work.commands.push_back(clear(b.primary, 49, .9375f, 193));
    if (kind == Kind::mismatch) b.work.commands.push_back(clear(b.other, 48, .5f, 29));
    std::shared_ptr<WorldQuery> active;
    if (kind == Kind::query) {
        active = std::make_shared<WorldQuery>(); active->result = std::make_shared<WorldQueryResult>();
        SimpleMesh begin; begin.worldQuery = active; begin.worldQueryBegin = true; b.work.commands.push_back(begin);
    }
    b.work.commands.push_back(U::command(seed(b.primary, 0, salt)));
    b.work.commands.push_back(U::command(seed(b.primary, 1, salt))); b.split = b.work.commands.size();
    auto next = std::make_shared<WorldClear>(*clear(b.primary, 32, .625f, clearValue).worldClear);
    if (kind == Kind::explicitFull) next->rectangle = std::array<int32_t,4>{0,0,int(extent),int(extent)};
    if (kind == Kind::clampedFull) next->rectangle = std::array<int32_t,4>{-7,-9,int(extent + 11),int(extent + 13)};
    if (kind == Kind::alias) next->targets[4] += 123; // Same completed physical binding, distinct temporary object.
    if (kind == Kind::partial) {
        constexpr std::array<std::array<int32_t,4>,7> rectangles{{{4,4,12,12},{0,0,8,16},{8,0,16,16},
            {0,0,16,8},{0,8,16,16},{-3,-5,7,20},{3,9,20,22}}};
        require(rectangleIndex < rectangles.size(), "Partial rectangle fixture bound");
        next->rectangle = rectangles[rectangleIndex]; b.partialRectangle = *next->rectangle;
        for (auto &coordinate : b.partialRectangle) coordinate = std::clamp(coordinate,0,int32_t(extent));
    }
    if (kind == Kind::mismatch || kind == Kind::missing) static_cast<WorldSurfaceTargets &>(*next) = b.other;
    if (kind == Kind::growth) next->viewport[2] = 2 * extent;
    if (kind == Kind::flags0) next->flags = 0;
    if (kind == Kind::depthOnly) next->flags = 16;
    if (kind == Kind::depthAndStencil) next->flags = 48;
    if (kind == Kind::colorAndStencil) next->flags = 33;
    SimpleMesh m; m.worldClear = next; b.work.commands.push_back(m);
    if (active) { SimpleMesh end; end.worldQuery = active; b.work.commands.push_back(end); b.work.queries.push_back({active->result, extent * extent}); }
    const auto intersectionArea = [&](unsigned side) -> uint64_t {
        const auto &r=b.partialRectangle;
        const int left=std::max(r[0],int(side*extent/2)),right=std::min(r[2],int((side+1)*extent/2));
        return uint64_t(std::max(0,right-left))*unsigned(std::max(0,r[3]-r[1]));
    };
    const uint64_t partialArea=intersectionArea(0)+intersectionArea(1);
    for (unsigned ref : {3u,7u,clearValue,13u}) {
        const bool resetDepth = kind == Kind::depthOnly || kind == Kind::depthAndStencil;
        for(unsigned side=0;side!=2;++side) {
            const bool replaced = positive(kind) || kind == Kind::query || kind == Kind::growth || kind == Kind::depthAndStencil || kind == Kind::colorAndStencil;
            const uint64_t sideArea=extent*extent/2,inside=intersectionArea(side);
            const uint64_t expected = replaced ? (ref==clearValue?sideArea:0) : kind==Kind::partial
                ? (ref==clearValue?inside:ref==(side?7u:3u)?sideArea-inside:0)
                : ref==(side?7u:3u)?sideArea:0;
            U::query(b.work,{probe(b.primary,side,resetDepth?.625f:depths[(salt+side)%4],ref)},expected);
        }
    }
    U::query(b.work, {probe(b.primary,0,.9375f,clearValue),probe(b.primary,1,.9375f,clearValue)}, 0);
    if (kind == Kind::partial) {
        std::vector<WorldDraw> inside;
        for (unsigned side=0;side!=2;++side) {
            const auto &r=b.partialRectangle;
            const unsigned left=unsigned(std::max(r[0],int(side*extent/2))),right=unsigned(std::min(r[2],int((side+1)*extent/2)));
            if (right<=left) continue;
            auto d=probe(b.primary,side,depths[(salt+side)%4],clearValue);
            U::scissor(d,left,unsigned(r[1]),right,unsigned(r[3]));inside.push_back(std::move(d));
        }
        U::query(b.work,std::move(inside),partialArea); // Distinguishes top from bottom, not just equal areas.
    }
    if (kind == Kind::mismatch || kind == Kind::missing)
        U::query(b.work, {probe(b.other,0,kind == Kind::mismatch ? .5f : 0,clearValue),
                          probe(b.other,1,kind == Kind::mismatch ? .5f : 0,clearValue)}, extent * extent);
    if (kind == Kind::growth) {
        auto outside = U::probe({1,1,1,1},0,uint8_t(clearValue)); static_cast<WorldSurfaceTargets &>(outside) = b.primary;
        outside.targets[0] = 0; outside.material = WorldMaterial::depth; outside.fragmentName.clear(); outside.viewport[2] = 2 * extent;
        U::put(outside.attributes.data() + 92, 0x4002); U::scissor(outside,extent,0,2 * extent,extent);
        U::query(b.work,{outside},extent * extent);
    }
    return b;
}
inline void render(P::Fixture &f, const Batch &b, bool split = false, bool waitPartial = false) {
    if (!split) { f.render(b.work.commands); return; }
    FrameIntegrityAccumulator evidence; evidence.begin(integrityCollectionEpoch(), ++f.frame);
    for (size_t i = 0; i != b.split; ++i) evidence.record(FrameIntegrityOutcome::accepted);
    PreviewFramePart part; part.first = true; part.last = false; part.integrity = evidence.part(0,false);
    f.renderer->render(std::vector<SimpleMesh>(b.work.commands.begin(),b.work.commands.begin()+b.split),part);
    const auto before = f.renderer->preclearStencilInfo();
    if (before.requested && b.kind != Kind::query)
        require(before.outstandingDeferred == 1 && before.encodingFrame == f.frame && before.frameOpen,
                "Normal partial return must retain the exact deferred producer owner");
    if (waitPartial) {
        f.renderer->waitForGpu(); const auto after = f.renderer->preclearStencilInfo();
        if (before.requested)
            require(after.outstandingDeferred == 0 && after.finalizedStore == before.finalizedStore + 1 &&
                        after.frameOpen && after.encodedDiscards == before.encodedDiscards,
                    "Explicit partial wait must finalize Store without ending/sealing that logical frame");
    }
    for (size_t i = b.split; i != b.work.commands.size(); ++i) evidence.record(FrameIntegrityOutcome::accepted);
    part.first = false; part.last = true; part.integrity = evidence.part(1,true);
    f.renderer->render(std::vector<SimpleMesh>(b.work.commands.begin()+b.split,b.work.commands.end()),part);
    f.source = evidence.snapshot(); require(f.source.complete(), "Complete owned stencil source parts");
}
inline void ledger(const P::Fixture &f, unsigned discards) {
    const auto i = f.renderer->preclearStencilInfo();
    require(i.badDeferredOwner == 0 && i.outstandingDeferred == 0 &&
                i.deferredStencilEncoders == i.finalizedStore + i.finalizedDontCare &&
                i.encodedDiscards == i.finalizedDontCare && i.replacementEncoderFailures == 0 &&
                i.replacementClearsEncoded == i.encodedDiscards && i.encodedDiscards == discards,
            "Deferred stencil encoder must be concretized exactly once with successful replacement accounting");
    if (discards) require(i.lastAppliedFrame == f.frame && i.eligibleFullMatches >= discards, "Actual discard belongs to this source frame");
}
inline Access::Capture capture(P::Fixture &f, const WorldSurfaceTargets &t) {
    const auto c = Access::capture(*f.renderer,t.surfaceKey(0),t.surfaceKey(4));
    require(c.frameId == f.frame && c.colorFormat == 115 && c.sourceDepthFormat == 260 && c.depthFormat == 55 &&
                c.color && c.depth && c.color.contents && c.depth.contents,
            "Actual current-frame RGBA16F and integer Depth32/R32 capture"); return c;
}
inline void verify(const Access::Capture &c, const Batch &b, unsigned scale, bool other = false, bool initial = false) {
    require(c.colorWidth == extent * scale && c.colorHeight == extent * scale &&
                c.depthWidth == (b.kind == Kind::growth && !other ? 2 * extent : extent) * scale && c.depthHeight == extent * scale,
            "Independent color/depth capture extents, including depth-only growth");
    for (unsigned y=0;y!=c.colorHeight;++y) for (unsigned x=0;x!=c.colorWidth;++x) {
        std::array<uint16_t,4> got{}; require(size_t(y)*c.colorRowBytes+(x+1)*8<=c.color.length,"Color readback bounds");
        std::memcpy(got.data(),static_cast<const uint8_t*>(c.color.contents)+y*c.colorRowBytes+x*8,8);
        const auto &expected = initial || b.kind == Kind::colorAndStencil ? clearHalf : halves[(b.salt + unsigned(x / scale >= extent / 2)) % 4];
        require(got==expected,"Every raw half color word must match the independent dyadic oracle");
    }
    for (unsigned y=0;y!=c.depthHeight;++y) for (unsigned x=0;x!=c.depthWidth;++x) {
        uint32_t expected = initial ? 0x3f700000u : other ? (b.kind==Kind::mismatch ? 0x3f000000u : 0u) :
            b.kind==Kind::depthOnly || b.kind==Kind::depthAndStencil ? 0x3f200000u : x/scale>=extent ? 0u : depthBits[(b.salt+unsigned(x/scale>=extent/2))%4];
        P::equal(P::raw(c.depth,c.depthRowBytes,x,y),expected,"Independent exact Depth32 bits",x,y);
    }
}
inline void same(const Access::Capture &a,const Access::Capture &b) {
    require(a.colorWidth==b.colorWidth&&a.colorHeight==b.colorHeight&&a.depthWidth==b.depthWidth&&a.depthHeight==b.depthHeight,"Store control capture dimensions");
    for(unsigned y=0;y!=a.colorHeight;++y)
        require(!std::memcmp(static_cast<const uint8_t*>(a.color.contents)+y*a.colorRowBytes,static_cast<const uint8_t*>(b.color.contents)+y*b.colorRowBytes,a.colorWidth*8),"Baseline/deferredStore/discard raw colors");
    for(unsigned y=0;y!=a.depthHeight;++y)
        require(!std::memcmp(static_cast<const uint8_t*>(a.depth.contents)+y*a.depthRowBytes,static_cast<const uint8_t*>(b.depth.contents)+y*b.depthRowBytes,a.depthWidth*4),"Baseline/deferredStore/discard raw depths");
}
inline void caseTest(Kind kind,unsigned scale,bool split=false,bool waitPartial=false,unsigned rectangleIndex=0) {
    Triple t(scale); std::array<Batch,3> batches;std::array<Access::Capture,3> caps,others;
    for(unsigned i=0;i!=3;++i) {
        batches[i]=batch(kind,0,11,rectangleIndex);render(*t.fixtures[i],batches[i],split,waitPartial);
        caps[i]=capture(*t.fixtures[i],batches[i].primary);
        if(kind==Kind::mismatch||kind==Kind::missing)others[i]=capture(*t.fixtures[i],batches[i].other);
        ledger(*t.fixtures[i],i==2&&positive(kind)&&!waitPartial?1:0);
    }
    t.submit();t.wait();
    for(unsigned i=0;i!=3;++i) {
        verify(caps[i],batches[i],scale);U::verify(batches[i].work);same(caps[0],caps[i]);
        if(kind==Kind::mismatch||kind==Kind::missing){verify(others[i],batches[i],scale,true);same(others[0],others[i]);}
    }
    const auto info=t.fixtures[2]->renderer->preclearStencilInfo();
    if(positive(kind))require(t.fixtures[1]->renderer->preclearStencilInfo().deferredStencilEncoders>0&&
        t.fixtures[1]->renderer->preclearStencilInfo().finalizedStore>0,"Deferred ALL-Store control must actually use Unknown then Store");
    if(kind==Kind::partial)require(info.fallbackPartial>0,"Actual partial-clear decline");
    if(kind==Kind::mismatch)require(info.fallbackIdentity>0,"Actual distinct-resource decline");
    if(kind==Kind::missing)require(info.fallbackMissing>0,"Actual missing-resource decline");
    if(kind==Kind::growth)require(info.fallbackGrowthOrOverflow>0,"Actual surface-growth decline");
    if(kind==Kind::query)require(info.fallbackQuery>0,"Actual queried-encoder decline");
    if(waitPartial)require(info.fallbackNotDeferred>0,"Concrete partial-wait Store cannot later become DontCare");
    if(kind==Kind::flags0||kind==Kind::depthOnly||kind==Kind::depthAndStencil||kind==Kind::colorAndStencil)
        require(info.clearCalls==2&&info.exactFlag32Calls==0&&info.fallbackFlags==2,"Each non32 flag, beyond initialclear49, must actually decline");
}
inline void heldAndResize() {
    Triple t(2);std::array<P::Release,3> releases;
    for(unsigned i=0;i!=3;++i){releases[i].event=MetalVertexConstantArenaTestAccess::makeEvent(*t.fixtures[i]->renderer);require(releases[i].event,"Stencil held event");MetalVertexConstantArenaTestAccess::holdCommand(*t.fixtures[i]->renderer,releases[i].event,1);}
    std::array<std::array<Batch,3>,3> batches;std::array<std::array<Access::Capture,3>,3> caps;
    const std::array<unsigned,3> clears{11,0,255};
    for(unsigned frame=0;frame!=3;++frame){
        for(unsigned i=0;i!=3;++i){batches[frame][i]=batch(Kind::full,frame,clears[frame]);render(*t.fixtures[i],batches[frame][i],true);caps[frame][i]=capture(*t.fixtures[i],batches[frame][i].primary);ledger(*t.fixtures[i],i==2?frame+1:0);batches[frame][i].work.commands.clear();}
        t.submit();
    }
    for(auto &f:t.fixtures){std::vector<MetalFrameTimings> none;f->renderer->takeCompletedTimings(none);require(none.empty(),"Three stencil commands genuinely held in flight");}
    for(auto &release:releases)release.signal();t.wait();
    for(unsigned frame=0;frame!=3;++frame)for(unsigned i=0;i!=3;++i){verify(caps[frame][i],batches[frame][i],2);same(caps[frame][0],caps[frame][i]);U::verify(batches[frame][i].work);require(caps[frame][i].frameId==frame+1,"Held stencil capture immutable frame identity");}
    for(auto &f:t.fixtures)require(f->renderer->resizeRenderTarget(extent,extent,1),"Stencil resize after releasing queued work");
    std::array<Batch,3> after;std::array<Access::Capture,3> captureAfter;
    for(unsigned i=0;i!=3;++i){after[i]=batch(Kind::clampedFull,3);render(*t.fixtures[i],after[i]);captureAfter[i]=capture(*t.fixtures[i],after[i].primary);ledger(*t.fixtures[i],i==2?4:0);}
    t.submit();t.wait();
    for(unsigned i=0;i!=3;++i){verify(captureAfter[i],after[i],1);same(captureAfter[0],captureAfter[i]);U::verify(after[i].work);}
    for(unsigned frame=0;frame!=3;++frame)for(unsigned i=0;i!=3;++i)verify(caps[frame][i],batches[frame][i],2);
}
inline void readbackOwnership() {
    Triple t;const auto target=targets();std::array<Access::Capture,3> caps;
    for(unsigned i=0;i!=3;++i){
        auto &f=*t.fixtures[i];f.render({clear(target,49,.9375f,193),U::command(seed(target,0,0)),U::command(seed(target,1,0))});
        const auto before=f.renderer->preclearStencilInfo();
        if(i)require(before.outstandingDeferred==1,"Readback control must have a real outstanding owner");
        caps[i]=capture(f,target);ledger(f,0);
        if(i)require(f.renderer->preclearStencilInfo().finalizedStore==before.finalizedStore+1,"Raw readback must concretize Store before reading");
    }
    t.submit();t.wait();auto expected=batch(Kind::flags0);
    for(unsigned i=0;i!=3;++i){verify(caps[i],expected,1);same(caps[0],caps[i]);}
}
inline void errorOwnership() {
    Triple t(1,true);
    std::optional<FrameIntegrityProof> referenceProof;std::optional<Access::Capture> referenceCapture;
    for(unsigned i=1;i!=3;++i){
        auto &f=*t.fixtures[i];const auto target=targets();FrameIntegrityAccumulator source;source.begin(integrityCollectionEpoch(),++f.frame);
        source.record(FrameIntegrityOutcome::accepted);source.record(FrameIntegrityOutcome::accepted);
        PreviewFramePart part;part.first=true;part.last=false;part.integrity=source.part(0,false);
        bool threw=false;try{f.renderer->render({clear(target,49,.9375f,193),U::command(seed(target,0,0))},part);}catch(const std::runtime_error &){threw=true;}
        const auto failed=f.renderer->preclearStencilInfo();require(threw&&failed.exceptionStoreFinalizations==1&&failed.finalizedStore==1&&failed.outstandingDeferred==0&&failed.encodedDiscards==0,"Post-begin exception must immediately concretize its real owner as Store");
        part.first=false;part.last=true;part.integrity=source.part(1,true);f.renderer->render({},part);f.source=source.snapshot();
        const auto cap=capture(f,target);f.renderer->submitToGpu();const auto proof=f.renderer->frameIntegrity();
        require(proof.sealed&&proof.known&&!proof.complete()&&proof.frameId==f.frame&&proof.epoch==f.source.epoch&&
            (proof.reasons&frameIntegrityReason(FrameIntegrityReason::exception)),"Tail cannot repair sticky failed-work evidence");
        f.renderer->waitForGpu();std::vector<MetalFrameTimings> completed;f.renderer->takeCompletedTimings(completed);
        require(completed.size()==1&&completed[0].gpuSucceeded&&completed[0].gpuMilliseconds>0&&!completed[0].droppedCompletionRecords&&completed[0].completedFrameId==f.frame&&P::sameProof(completed[0].completedIntegrity,proof)&&!completed[0].completedIntegrity.complete(),"Actual failed-frame GPU receipt stays immutable and incomplete");
        auto expected=batch(Kind::full);verify(cap,expected,1,false,true);ledger(f,0);
        if(referenceProof){require(P::sameProof(*referenceProof,proof),"Control/candidate failure proof remains exact");same(*referenceCapture,cap);}
        else{referenceProof=proof;referenceCapture=cap;}
        U::Batch probes;U::query(probes,{probe(target,0,.9375f,193),probe(target,1,.9375f,193)},extent*extent);
        f.render(probes.commands);const auto final=capture(f,target);f.submit();f.wait();U::verify(probes);verify(final,expected,1,false,true);ledger(f,0);
    }
}
inline void simulatedNil(bool replacement) {
    Triple t;
    for(unsigned i=replacement?2u:1u;i!=3;++i){
        auto &f=*t.fixtures[i];Access::configureFault(*f.renderer,replacement?Access::Fault::ReplacementEncoderNil:Access::Fault::FreshEncoderNil);
        const auto target=targets();std::vector<SimpleMesh> commands{clear(target,49,.9375f,193),U::command(seed(target,0,0))};
        if(replacement){commands.push_back(U::command(seed(target,1,0)));commands.push_back(clear(target,32,.625f,11));}
        FrameIntegrityAccumulator source;source.begin(integrityCollectionEpoch(),++f.frame);
        for(const auto &command:commands){(void)command;source.record(FrameIntegrityOutcome::accepted);}
        PreviewFramePart part;part.first=true;part.last=false;part.integrity=source.part(0,false);
        bool threw=false;try{f.renderer->render(commands,part);}catch(const std::runtime_error &){threw=true;}
        const auto failed=f.renderer->preclearStencilInfo();
        require(threw&&failed.outstandingDeferred==0&&failed.badDeferredOwner==0,"Simulated nil must throw without an unowned pending action");
        if(replacement)require(failed.deferredStencilEncoders==1&&failed.finalizedDontCare==1&&failed.encodedDiscards==1&&failed.replacementClearsEncoded==0&&failed.replacementEncoderFailures==1,"Discarded stencil replacement failure must be counted once with no replay");
        else require(failed.deferredStencilEncoders==0&&failed.finalizedStore==0&&failed.finalizedDontCare==0&&failed.encodedDiscards==0,"Nil fresh encoder must never arm or finalize a nonexistent owner");
        part.first=false;part.last=true;part.integrity=source.part(1,true);f.renderer->render({},part);f.source=source.snapshot();
        const auto cap=capture(f,target);f.renderer->submitToGpu();const auto proof=f.renderer->frameIntegrity();
        require(proof.known&&proof.sealed&&!proof.complete()&&proof.frameId==f.frame&&proof.epoch==f.source.epoch&&
            (proof.reasons&frameIntegrityReason(FrameIntegrityReason::allocation)),"Simulated dependency failure must remain incomplete allocation evidence");
        f.renderer->waitForGpu();std::vector<MetalFrameTimings> completed;f.renderer->takeCompletedTimings(completed);
        require(completed.size()==1&&completed[0].gpuSucceeded&&completed[0].gpuMilliseconds>0&&!completed[0].droppedCompletionRecords&&completed[0].completedFrameId==f.frame&&P::sameProof(completed[0].completedIntegrity,proof)&&!completed[0].completedIntegrity.complete(),"Failed dependency GPU receipt must remain immutable and incomplete");
        auto expected=batch(Kind::flags0);verify(cap,expected,1,false,!replacement);
        // No stencil query/value assertion is legal after a discarded producer
        // whose replacement never encoded. Reset a NEW logical frame first.
        auto reset=batch(Kind::full,1);render(f,reset);const auto recovered=capture(f,reset.primary);f.submit();f.wait();
        verify(recovered,reset,1);U::verify(reset.work);
        if(replacement){const auto after=f.renderer->preclearStencilInfo();require(after.encodedDiscards==2&&after.replacementClearsEncoded==1&&after.replacementEncoderFailures==1&&after.outstandingDeferred==0&&after.badDeferredOwner==0&&after.deferredStencilEncoders==after.finalizedStore+after.finalizedDontCare,"New valid frame must not replay or erase prior failed replacement accounting");}
        else ledger(f,i==2?1:0);
        require(!completed[0].completedIntegrity.complete()&&P::sameProof(completed[0].completedIntegrity,proof),"Fresh valid frame cannot retroactively repair a prior GPU proof");
    }
}
inline void run(){
    Restore restore;
    for(unsigned scale:{1u,2u}){
        for(Kind kind:{Kind::full,Kind::explicitFull,Kind::clampedFull,Kind::alias,Kind::mismatch,Kind::missing,Kind::growth,Kind::query,Kind::flags0,Kind::depthOnly,Kind::depthAndStencil,Kind::colorAndStencil})caseTest(kind,scale);
        for(unsigned rectangle=0;rectangle!=7;++rectangle)caseTest(Kind::partial,scale,false,false,rectangle);
        caseTest(Kind::full,scale,true);caseTest(Kind::full,scale,true,true);
    }
    readbackOwnership();heldAndResize();errorOwnership();simulatedNil(false);simulatedNil(true);
    std::fprintf(stderr,"[MetalPreclearStencil] PASS Store/deferredStore/DontCare raw-half/depth/stencil/queries/scales/ownership/partial/fault/held3/resize\n");
}
} // namespace DarkRecomp::MetalPreclearStencilRegression
inline void runMetalPreclearStencilTests(){DarkRecomp::MetalPreclearStencilRegression::run();}
