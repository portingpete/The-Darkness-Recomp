#pragma once
#include "metal_display_precision_tests.h"
#include "metal_preclear_stencil_tests.h"
#include "metal_retained_depth_color_tests.h"
#include "renderer/metal/inactive_helper_bind_test_access.h"
#include <limits>
#include <unordered_map>

namespace DarkRecomp::MetalInactiveHelperBindRegression {
namespace P = MetalDisplayPrecisionRegression;
namespace U = MetalUnusedDepthRegression;
namespace R = MetalRetainedDepthColorRegression;
using namespace Native;
using Access = MetalInactiveHelperBindTestAccess;
using Mode = Access::Mode;
inline void require(bool ok, const char *why) { if (!ok) throw std::runtime_error(why); }
struct Environment {
    const char *key; std::optional<std::string> saved;
    Environment(const char *k, const char *value) : key(k) {
        if (const auto *old = std::getenv(k)) saved = old;
        require(!setenv(k,value,1),"Set helper-binding fixture policy");
    }
    ~Environment() { if(saved)setenv(key,saved->c_str(),1);else unsetenv(key); }
};
struct Pair {
    std::unique_ptr<P::Fixture> off,on;
    explicit Pair(unsigned scale=1,bool retain=false,bool omit=false) {
        Environment retained("DARK_METAL_RETAIN_DEPTH_COLOR",retain?"1":"0");
        Environment omitted("DARK_METAL_OMIT_UNUSED_DEPTH",omit?"1":"0");
        { Environment e("DARK_METAL_SKIP_INACTIVE_HELPER_BINDS","0"); off=std::make_unique<P::Fixture>(16*scale,16*scale,true,scale); }
        { Environment e("DARK_METAL_SKIP_INACTIVE_HELPER_BINDS","1"); on=std::make_unique<P::Fixture>(16*scale,16*scale,true,scale); }
        require(!off->renderer->inactiveHelperBindInfo().requested&&on->renderer->inactiveHelperBindInfo().requested,
                "Helper-binding request must be constructor-fixed OFF/ON");
    }
    void submit() { off->submit();on->submit();require(P::sameProof(off->pending.back(),on->pending.back()),"Helper omission changed exact encode proof"); }
    void wait() { off->wait();on->wait(); }
};
inline void ledger(const EnginePreviewMetal &renderer,bool applied) {
    const auto info=renderer.inactiveHelperBindInfo();uint64_t elided=0;
    for(const auto &s:info.helpers) {
        require(s.reachedSites==s.skippedKnownInactive+s.boundKnownActive+s.boundUnknown&&
                s.completedBindings==s.boundKnownActive+s.boundUnknown&&
                s.completedBindings==s.uploads+s.cacheSkips+s.otherDelta&&!s.otherDelta,
                "Helper dispatch/transport ledger must conserve actual completed calls");
        if(!info.requested)require(!s.reachedSites&&!s.completedBindings&&!s.skippedKnownInactive,
                                  "OFF helper policy updated optional hot counters");
        elided+=s.skippedKnownInactive;
    }
    if(applied)require(info.requested&&elided>0,"Real world path must actually elide known-inactive binds");
}
inline std::vector<uint32_t> payload(unsigned helper,unsigned salt=0) {
    constexpr unsigned words[]{28,64,4,4,4,4,16};std::vector<uint32_t> v(words[helper]);
    for(unsigned i=0;i<v.size();++i)v[i]=0x31000000u^(helper*0x10101u)^(i*0x10003u)^(salt*0x555555u);
    v[0]=0;return v;
}
inline void checkEcho(const Access::Capture &c,const std::vector<Access::Step> &steps) {
    constexpr uint32_t sentinel[]{0x13579bdf,0x2468ace0,0x55aa33cc,0x0f1e2d3c};
    require(c.bytes&&c.bytes.contents&&c.rows==steps.size()&&c.rowWords==64&&c.observations.size()==steps.size()&&
            c.bytes.length>=c.rows*c.rowWords*4,"Raw helper echo owns bounded complete output");
    const auto *raw=static_cast<const uint32_t*>(c.bytes.contents);
    for(size_t row=0;row<steps.size();++row)for(size_t word=0;word<c.rowWords;++word) {
        const auto expected=word>=steps[row].words.size()?0xa5a5a5a5u:
            steps[row].mode==Mode::inactive?sentinel[word%4]:steps[row].words[word];
        require(raw[row*c.rowWords+word]==expected,"Actual helper transport lost raw uint data or wrote outside its payload");
    }
}
inline void rawTransitions() {
    Pair pair;std::vector<Access::Capture> off,on;std::vector<std::vector<Access::Step>> all;
    for(unsigned h=0;h<7;++h) {
        auto a=payload(h),b=payload(h,1),zero=a,last=a,nan=a,nan2=a;
        zero[0]=0x80000000;last=zero;last.back()^=0x01000000;nan=last;nan[1]=0x7fc12345;nan2=nan;nan2[1]=0x7fc54321;
        std::vector<Access::Step> steps{{h,a,Mode::active},{h,b,Mode::inactive},{h,b,Mode::active},
            {h,a,Mode::active},{h,b,Mode::inactive},{h,a,Mode::active},
            {h,zero,Mode::active},{h,zero,Mode::active},{h,last,Mode::active},
            {h,nan,Mode::active},{h,nan,Mode::active},{h,nan2,Mode::active},
            {h,b,Mode::unknown},{h,a,Mode::mismatch},{h,a,Mode::active,1},
            {h,a,Mode::active,2},{h,a,Mode::active}};
        off.push_back(Access::encode(*pair.off->renderer,steps));on.push_back(Access::encode(*pair.on->renderer,steps));
        const auto sums=[](const Access::Capture &c,unsigned first) {
            std::array<uint64_t,3> n{};for(unsigned i=first;i<first+3;++i){n[0]+=c.observations[i].uploads;n[1]+=c.observations[i].cacheSkips;n[2]+=c.observations[i].elided;}return n;
        };
        require(sums(off.back(),0)==std::array<uint64_t,3>{2,1,0}&&sums(on.back(),0)==std::array<uint64_t,3>{2,0,1},
                "A-active/B-inactive/B-active must preserve real last-active upload");
        require(sums(off.back(),3)==std::array<uint64_t,3>{3,0,0}&&sums(on.back(),3)==std::array<uint64_t,3>{1,1,1},
                "A-active/B-inactive/A-active must preserve the actually bound A cache hit");
        for(const auto *c:{&off.back(),&on.back()}) {
            for(unsigned i:{6u,8u,9u,11u,12u,13u,14u,15u})require(c->observations[i].uploads==1&&!c->observations[i].elided,
                "Raw mutation/unknown/mismatch/reset must call the original binder and upload");
            for(unsigned i:{7u,10u,16u})require(c->observations[i].cacheSkips==1&&!c->observations[i].uploads,
                "Repeated actual bound bytes must retain a cache hit");
            require(c->observations[12].known==0&&!c->observations[13].stateMatched,"Unknown/mismatched actual-PSO metadata control");
        }
        require(on.back().observations[1].elided==1&&on.back().observations[4].elided==1,
                "Each of seven real unused helper PSOs must exercise the candidate guard");
        all.push_back(std::move(steps));
    }
    pair.off->renderer->submitToGpu();pair.on->renderer->submitToGpu();
    pair.off->renderer->waitForGpu();pair.on->renderer->waitForGpu();
    for(size_t i=0;i<all.size();++i){checkEcho(off[i],all[i]);checkEcho(on[i],all[i]);}
    ledger(*pair.off->renderer,false);ledger(*pair.on->renderer,true);
}
struct Batch { U::Batch work;std::vector<std::shared_ptr<WorldDraw>> owners;unsigned size=16,salt=0;bool alpha=false; };
inline U::Batch clonedQueries(U::Batch source) {
    std::unordered_map<const WorldQuery*,std::shared_ptr<WorldQuery>> queries;
    std::unordered_map<const WorldQueryResult*,std::shared_ptr<WorldQueryResult>> results;
    for(auto &m:source.commands)if(m.worldQuery) {
        const auto *key=m.worldQuery.get();auto &copy=queries[key];
        if(!copy){copy=std::make_shared<WorldQuery>();copy->result=std::make_shared<WorldQueryResult>();results.emplace(m.worldQuery->result.get(),copy->result);}
        m.worldQuery=copy;
    }
    for(auto &e:source.queries)e.result=results.at(e.result.get());
    return source;
}
inline void add(Batch &b,WorldDraw d) {
    auto owned=std::make_shared<WorldDraw>(std::move(d));SimpleMesh m;m.world=owned;b.owners.push_back(owned);b.work.commands.push_back(m);
}
inline void finish(Batch &b) {
    auto r=std::make_shared<WorldResolve>();r->targets[0]=U::colorTarget;r->viewport=r->rectangle={0,0,b.size,b.size};
    r->destination={66610,66611,b.size,b.size,54,0};SimpleMesh resolve,present;resolve.worldResolve=r;
    present.worldPresent=std::make_shared<WorldTexture>(r->destination);b.work.commands.push_back(resolve);b.work.commands.push_back(present);
}
inline Batch worldBatch(unsigned size,unsigned salt,bool alpha) {
    Batch b;b.size=size;b.salt=salt;b.alpha=alpha;b.work.commands={P::gamma(P::ramp(0)),U::clear(size,.25f,3)};
    auto q=std::make_shared<WorldQuery>();q->result=std::make_shared<WorldQueryResult>();SimpleMesh begin,end;
    begin.worldQuery=end.worldQuery=q;begin.worldQueryBegin=true;b.work.commands.push_back(begin);
    for(unsigned i=0;i<3;++i) {
        EngineVector color{};color[(i+salt)%3]=1;color[3]=alpha?(i==0?.25f:.75f):1;
        auto d=U::probe(color,.25f,3);d.viewport={0,0,size,size};
        const unsigned left=i==0?size/2:i==1?0:size/4;U::scissor(d,left,0,left+size/4,size);
        if(alpha){d.attributes[97]=i==1?8:2;d.attributes[99]=128;}
        else {d.clipPlanes.control=i==1?0:1;d.clipPlanes.planes[0]=i==0?EngineVector{1,0,0,0}:EngineVector{-1,0,0,0};}
        add(b,std::move(d));
    }
    b.work.commands.push_back(end);b.work.queries.push_back({q->result,uint64_t(size)*size*(alpha?2:3)/4});
    auto badDepth=U::probe({1,1,1,1},.5f,3),badStencil=U::probe({1,1,1,1},.25f,4);
    badDepth.viewport=badStencil.viewport={0,0,size,size};U::query(b.work,{badDepth,badStencil},0);finish(b);return b;
}
inline void render(P::Fixture &f,const Batch &b) {
    FrameIntegrityAccumulator source;source.begin(integrityCollectionEpoch(),++f.frame);
    const auto cut=std::min(size_t{4},b.work.commands.size());
    for(size_t i=0;i<cut;++i)source.record(FrameIntegrityOutcome::accepted);
    PreviewFramePart part;part.first=true;part.last=false;part.integrity=source.part(0,false);
    f.renderer->render(std::vector<SimpleMesh>(b.work.commands.begin(),b.work.commands.begin()+cut),part);
    require(f.renderer->frameInProgress(),"Partial helper test retains original source/encoder owner");
    for(size_t i=cut;i<b.work.commands.size();++i)source.record(FrameIntegrityOutcome::accepted);
    part.first=false;part.last=true;part.integrity=source.part(1,true);
    f.renderer->render(std::vector<SimpleMesh>(b.work.commands.begin()+cut,b.work.commands.end()),part);
    f.source=source.snapshot();require(f.source.complete(),"Owned helper source receipt");
}
using DepthCapture=MetalPreclearStencilTestAccess::Capture;
inline DepthCapture depthCapture(P::Fixture &f) {
    auto d=U::draw({});return MetalPreclearStencilTestAccess::capture(*f.renderer,d.surfaceKey(0),d.surfaceKey(4));
}
inline void verifyWorld(const P::Access::Capture &c,const DepthCapture &depth,const Batch &b) {
    std::vector<uint32_t> expected(size_t(c.width)*c.height);
    for(unsigned y=0;y<c.height;++y)for(unsigned x=0;x<c.width;++x) {
        const auto logical=uint64_t(x)*b.size/c.width;EngineVector color{0,0,0,1};
        const int band=logical<b.size/4?1:logical<b.size/2?(b.alpha?-1:2):logical<3*b.size/4?0:-1;
        if(band>=0)color[(unsigned(band)+b.salt)%3]=1;
        expected[size_t(y)*c.width+x]=P::pack10(unsigned(color[0])*1023,unsigned(color[1])*1023,unsigned(color[2])*1023,
            b.alpha&&band>=0?(band==0?1:2):3);
    }
    P::verify(c,expected,*P::ramp(0));U::verify(b.work);
    require(depth.colorFormat==115,"Actual world RGBA16Float color storage");
    for(unsigned y=0;y<depth.colorHeight;++y)for(unsigned x=0;x<depth.colorWidth;++x) {
        const auto logical=uint64_t(x)*b.size/depth.colorWidth;
        const int band=logical<b.size/4?1:logical<b.size/2?(b.alpha?-1:2):logical<3*b.size/4?0:-1;
        std::array<uint16_t,4> actual{},wanted{0,0,0,0x3c00};
        if(band>=0){wanted[(unsigned(band)+b.salt)%3]=0x3c00;if(b.alpha)wanted[3]=band==0?0x3400:0x3a00;}
        require(depth.color&&depth.color.contents&&size_t(y)*depth.colorRowBytes+(x+1)*8<=depth.color.length,"Raw half-color bounds");
        std::memcpy(actual.data(),static_cast<const uint8_t*>(depth.color.contents)+y*depth.colorRowBytes+x*8,8);
        require(actual==wanted,"Native world half-color differs from independent binary-value oracle");
    }
    require(depth.sourceDepthFormat==260&&depth.depthFormat==55,"Actual world Depth32/stencil backing capture");
    for(unsigned y=0;y<depth.depthHeight;++y)for(unsigned x=0;x<depth.depthWidth;++x)
        require(P::raw(depth.depth,depth.depthRowBytes,x,y)==0x3e800000u,"Original reversed-depth bits changed");
}
inline void world(unsigned scale) {
    Environment alpha("DARK_METAL_NATIVE_ALPHA_ALWAYS","1");Pair pair(scale);
    using Arena=MetalVertexConstantArenaTestAccess;
    struct Release {id<MTLSharedEvent> e;~Release(){signal();}void signal(){if(e)e.signaledValue=1;}};
    Release a{Arena::makeEvent(*pair.off->renderer)},b{Arena::makeEvent(*pair.on->renderer)};
    require(a.e&&b.e,"Held helper world commands need real events");Arena::holdCommand(*pair.off->renderer,a.e,1);Arena::holdCommand(*pair.on->renderer,b.e,1);
    std::array<std::vector<P::Access::Capture>,2> colors;std::array<std::vector<DepthCapture>,2> depths;
    std::array<std::vector<Batch>,2> batches;
    for(unsigned frame=0;frame<3;++frame) {
        for(unsigned side=0;side<2;++side) {
            batches[side].push_back(worldBatch(16,frame,frame==1));
            auto &f=side?*pair.on:*pair.off;render(f,batches[side].back());depths[side].push_back(depthCapture(f));colors[side].push_back(f.capture());
        }
        pair.submit();for(auto &side:batches)for(auto &owner:side.back().owners){owner->clipPlanes.planes[0].fill(17);owner->constants.vectors[10].fill(9);}
    }
    a.signal();b.signal();pair.wait();
    for(unsigned frame=0;frame<3;++frame)for(unsigned side=0;side<2;++side)verifyWorld(colors[side][frame],depths[side][frame],batches[side][frame]);
    ledger(*pair.off->renderer,false);ledger(*pair.on->renderer,true);
    require(pair.off->renderer->resizeRenderTarget(32*scale,32*scale,scale)&&pair.on->renderer->resizeRenderTarget(32*scale,32*scale,scale),"Resize helper world after releasing held commands");
    std::array<Batch,2> resized{worldBatch(32,3,true),worldBatch(32,3,true)};std::array<P::Access::Capture,2> c;std::array<DepthCapture,2>d;
    for(unsigned side=0;side<2;++side){auto &f=side?*pair.on:*pair.off;render(f,resized[side]);d[side]=depthCapture(f);c[side]=f.capture();}
    pair.submit();pair.wait();for(unsigned side=0;side<2;++side)verifyWorld(c[side],d[side],resized[side]);
    for(unsigned frame=0;frame<3;++frame)for(unsigned side=0;side<2;++side)verifyWorld(colors[side][frame],depths[side][frame],batches[side][frame]);
}
inline void attachmentRetries() {
    for(bool retain:{false,true}) {
        Pair pair(1,retain,!retain);U::Batch work;
        if(retain) {
            work=R::frame(R::Kind::sequence);
            for(auto &m:work.commands) {
                if(m.worldResolve){auto r=std::make_shared<WorldResolve>(*m.worldResolve);r->destination.format=54;m.worldResolve=r;}
                if(m.worldPresent){auto p=std::make_shared<WorldTexture>(*m.worldPresent);p->format=54;m.worldPresent=p;}
            }
        } else {
            work.commands={U::clear(16,.25f,3)};
            U::present(work); // Real helper ends the clear pass before the optional-depth decision.
            work.commands.pop_back();
            work.commands.push_back(U::command(U::draw({1,0,0,1})));
            U::query(work,{U::probe({0,0,1,1},.25f,3)},256);
            U::present(work);
            for(auto &m:work.commands) {
                if(m.worldResolve){auto r=std::make_shared<WorldResolve>(*m.worldResolve);r->destination.format=54;m.worldResolve=r;}
                if(m.worldPresent){auto p=std::make_shared<WorldTexture>(*m.worldPresent);p->format=54;m.worldPresent=p;}
            }
        }
        work.commands.insert(work.commands.begin(),P::gamma(P::ramp(0)));
        std::array<U::Batch,2> independent{clonedQueries(work),clonedQueries(work)};std::array<P::Access::Capture,2> captured;
        for(unsigned side=0;side<2;++side){auto &f=side?*pair.on:*pair.off;f.render(independent[side].commands);captured[side]=f.capture();}
        pair.submit();pair.wait();U::verify(independent[0]);U::verify(independent[1]);
        const std::vector<uint32_t> blue(256,P::pack10(0,0,1023));
        for(const auto &capture:captured)P::verify(capture,blue,*P::ramp(0));
        for(const auto *f:{pair.off.get(),pair.on.get()}) {
            const auto info=f->renderer->attachmentInfo();
            require(retain?info.retainedColorDraws>0:info.omittedDepthDraws>0,
                    "Actual final-PSO retained-color/omitted-depth retry must execute");
        }
        ledger(*pair.off->renderer,false);ledger(*pair.on->renderer,true);
    }
}
inline void run() {
    P::settings();rawTransitions();
    require(!integrityCollectionEpoch(),"Helper fixture collection isolation");setFrameIntegrityCollectionEnabled(true);
    struct Close {~Close(){setFrameIntegrityCollectionEnabled(false);}}close;
    world(1);world(2);attachmentRetries();
    std::puts("[MetalInactiveHelperBinds] PASS seven-slot raw cache transitions and owned Original10 partial/held/query/depth/resize world controls");
}
}
inline void runMetalInactiveHelperBindTests(){DarkRecomp::MetalInactiveHelperBindRegression::run();}
