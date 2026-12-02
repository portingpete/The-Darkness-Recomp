#pragma once
#include "metal_vertex_prefix_tests.h"

namespace DarkRecomp::MetalVertexPrefix128Regression {
using namespace Native;
namespace P = MetalVertexPrefixRegression;
namespace U = MetalUnusedDepthRegression;
using Access = MetalVertexPrefixTestAccess;
using Arena = MetalVertexConstantArenaTestAccess;
inline void require(bool ok,const char *why) {if(!ok)throw std::runtime_error(why);}
struct Pair {
    NSView *view=[[NSView alloc] initWithFrame:NSMakeRect(0,0,16,16)];
    std::unique_ptr<EnginePreviewMetal> full,prefix;
    explicit Pair(unsigned scale=1) {
        {P::Environment flag("DARK_METAL_VERTEX_PREFIX128","0");
         full=std::make_unique<EnginePreviewMetal>((__bridge void*)view,16*scale,16*scale,scale);}
        {P::Environment flag("DARK_METAL_VERTEX_PREFIX128","1");
         prefix=std::make_unique<EnginePreviewMetal>((__bridge void*)view,16*scale,16*scale,scale);}
    }
    void wait() {full->submitToGpu();prefix->submitToGpu();full->waitForGpu();prefix->waitForGpu();}
};
inline std::vector<P::Case> cases() {
    auto result=P::cases();
    for(auto &c:result) {
        // Reuse the independently authored family fixtures, relocating only
        // their boundary region56..64 to120..128. The skin palette80 is kept.
        const auto original=c.draw.constants.vectors;
        for(unsigned row=56;row<=64;++row)c.draw.constants.vectors[row+64]=original[row];
        for(auto &reference:c.draw.constants.references)
            for(unsigned lane=0;lane!=3;++lane)
                if(reference[lane]>=56 && reference[lane]<=64)reference[lane]+=64;
        c.bytes=c.bytes==1024?2048:4096;
        c.name="128-boundary/"+c.name;
    }
    auto d=P::base();d.options.modes[7]=0;d.options.conversions[7]=d.options.matrices[7]=true;
    d.constants.references[8]={76,90,0,0};
    d.constants.vectors[76]={.5f,.75f,1,1};d.constants.vectors[77]={.125f,0,.125f,0};
    for(unsigned row=0;row!=4;++row) {d.constants.vectors[90+row]={};d.constants.vectors[90+row][row]=1;}
    result.push_back({"middle76..93-last-reference",d,2048,P::Oracle::none});
    return result;
}
inline void programs() {
    Pair pair;
    const auto all=cases();
    std::vector<Access::Capture> full,prefix;
    for(const auto &c:all) {
        auto input=P::inputs(c.draw.options.weights);
        full.push_back(Access::probe(*pair.full,c.draw,input));
        prefix.push_back(Access::probe(*pair.prefix,c.draw,input));
        require(full.back().bankBytes==4096 && prefix.back().bankBytes==c.bytes,
                ("Prefix128 actual reflection/range: "+c.name).c_str());
    }
    for(unsigned clip:{1u,2u}) {
        auto d=P::base();d.clipPlanes.control=clip==1?1:0x20001;d.clipPlanes.planes[0]={1,0,0,0};
        full.push_back(Access::probe(*pair.full,d,P::inputs(),clip));
        prefix.push_back(Access::probe(*pair.prefix,d,P::inputs(),clip));
        require(full.back().bankBytes==4096 && prefix.back().bankBytes==2048,"Clipped prefix128 reflection");
    }
    pair.wait();
    for(size_t n=0;n!=full.size();++n) {
        require(full[n].vertices==6 && prefix[n].vertices==6 &&
                !std::memcmp(P::words(full[n]),P::words(prefix[n]),6*40*sizeof(uint32_t)),
                n<all.size()?("Prefix128 raw position/varying mismatch: "+all[n].name).c_str():"Prefix128 clip raw mismatch");
        if(n<all.size())P::oracle(all[n],P::inputs(all[n].draw.options.weights),prefix[n]);
    }
    // TEXCOORD7 uses refs[8], the last16 bytes of the unchanged144-byte bank.
    // Converted dyadic input followed by identity rows90..93 is independently exact.
    const auto &middle=all.back();const auto input=P::inputs();const auto *actual=P::words(prefix[all.size()-1]);
    for(unsigned v=0;v!=6;++v)for(unsigned lane=0;lane!=4;++lane)
        P::word(actual[v*40+4+7*4+lane],input[v].tex[7][lane]*middle.draw.constants.vectors[76][lane]+
                middle.draw.constants.vectors[77][lane],"Prefix128 middle bank and last reference");
    for(unsigned variant=0;variant!=7;++variant) {
        auto d=P::base();
        if(variant==0)d.constants.references[0][2]=UINT32_MAX;
        if(variant==1) {d.options.positionConversion=true;d.constants.references[0][1]=UINT32_MAX;}
        if(variant==2)d.options.coordinates[0]=8;
        if(variant==3)d.options.modes[0]=255;
        if(variant==4)d.options.modes[0]=17;
        if(variant==5) {d.options.modes[1]=18;d.constants.references[2][2]=UINT32_MAX-6;}
        if(variant==6) {d.options.modes[5]=17;d.constants.references[6][2]=UINT32_MAX-4;}
        require(Access::bankBytes(*pair.prefix,d)==4096,"Unsafe/unknown prefix128 selectors require full fallback");
    }
    std::vector<MetalFrameTimings> timings;pair.prefix->takeCompletedTimings(timings);
    require(timings.empty(),"Raw prefix128 probe must not fabricate guest completion IDs");
}
inline void cacheBits() {
    Pair pair;auto d=P::base();d.constants.references[0][2]=127;
    std::vector<Access::Capture> full,prefix;std::vector<std::array<uint32_t,4>> expected;
    auto add=[&](std::array<uint32_t,4> bits,unsigned row=127) {
        std::memcpy(d.constants.vectors[row].data(),bits.data(),sizeof(bits));d.constants.references[0][2]=row;
        full.push_back(Access::probe(*pair.full,d,P::inputs()));
        prefix.push_back(Access::probe(*pair.prefix,d,P::inputs()));expected.push_back(bits);
        require(full.back().bankBytes==4096 && prefix.back().bankBytes==(row==127?2048u:4096u),
                "Prefix128 cache reflected width");
    };
    std::array<uint32_t,4> bits{0,0x3e800000,0x3f000000,0x3f800000};add(bits);
    bits[0]=0x80000000;add(bits);bits[1]=0x7fc12345;add(bits);add(bits);
    bits[1]=0x7fc12346;add(bits);bits[3]=0x3e800000;add(bits); // Last prefix byte2047 changes alone.
    auto info=pair.prefix->vertexPrefix128Info();
    require(info.compactUploads==5 && info.compactHits==1,"Prefix128 bit differences/repeatedNaN cache control");
    add({0x3f800000,0x3e800000,0x3f000000,0x3f800000},128);
    add(bits);add(bits); // Identical first2048 bytes across full→prefix→prefix.
    info=pair.prefix->vertexPrefix128Info();
    require(info.compactUploads==6 && info.compactHits==2 && info.fullUploads==1,
            "Prefix128/full/prefix must rebind width despite identical prefix bytes");
    pair.wait();
    for(size_t n=0;n!=full.size();++n) {
        require(!std::memcmp(P::words(full[n]),P::words(prefix[n]),6*40*sizeof(uint32_t)),
                "Prefix128 cached payload changed an original vertex result");
        for(unsigned v=0;v!=6;++v)for(unsigned lane=0;lane!=4;++lane)
            require(P::words(prefix[n])[v*40+36+lane]==expected[n][lane],"Prefix128 raw IEEE color/tail payload changed");
    }
}
inline void bothPolicies() {
    P::Environment p64("DARK_METAL_VERTEX_PREFIX64","1"),p128("DARK_METAL_VERTEX_PREFIX128","1");
    NSView *view=[[NSView alloc] initWithFrame:NSMakeRect(0,0,16,16)];
    EnginePreviewMetal renderer((__bridge void*)view,16,16);
    auto d=P::base();d.constants.vectors[12]={1,0,0,1};d.constants.vectors[76]={0,1,0,1};d.constants.vectors[128]={0,0,1,1};
    std::vector<Access::Capture> captures;
    constexpr unsigned rows[]{12,76,128,76,12,76};
    for(unsigned row:rows) {
        d.constants.references[0][2]=row;captures.push_back(Access::probe(renderer,d,P::inputs()));
        require(captures.back().bankBytes==(row==12?1024u:row==76?2048u:4096u),
                "Both prefix policies must choose the smallest independently proven requested bank");
    }
    const auto a=renderer.vertexPrefixInfo(),b=renderer.vertexPrefix128Info();
    require(a.requested && b.requested && a.appliedDraws==2 && b.appliedDraws==3 &&
            a.fullCalls==1 && b.fullCalls==1 && a.otherPrefixCalls==3 && b.otherPrefixCalls==2,
            "Both prefix policy counters must classify actual widths independently");
    require(a.compactUploadedBytes==a.compactUploads*1024 && b.compactUploadedBytes==b.compactUploads*2048 &&
            a.fullUploadedBytes==a.fullUploads*4096 && b.fullUploadedBytes==b.fullUploads*4096 &&
            a.uploadedBytes==a.compactUploadedBytes+a.fullUploadedBytes+a.otherPrefixUploadedBytes &&
            b.uploadedBytes==b.compactUploadedBytes+b.fullUploadedBytes+b.otherPrefixUploadedBytes &&
            a.compactUploadedBytes==b.otherPrefixUploadedBytes && b.compactUploadedBytes==a.otherPrefixUploadedBytes,
            "Prefix telemetry must account actual upload widths without double-classifying the two compact banks");
    renderer.submitToGpu();renderer.waitForGpu();
    for(unsigned n=0;n!=captures.size();++n) {
        d.constants.references[0][2]=rows[n];
        P::oracle({"both-prefix-policy",d,0,P::Oracle::color},P::inputs(),captures[n]);
    }
}
inline P::WorldResult worldFrame(EnginePreviewMetal &renderer,unsigned frame) {
    FrameIntegrityAccumulator source;source.begin(integrityCollectionEpoch(),frame);
    auto q=std::make_shared<WorldQuery>();q->result=std::make_shared<WorldQueryResult>();
    SimpleMesh begin,end;begin.worldQuery=end.worldQuery=q;begin.worldQueryBegin=true;
    auto draw=[&](unsigned color,unsigned row,unsigned x0,unsigned y0,unsigned x1,unsigned y1) {
        EngineVector rgba{};rgba[(color+frame-1)%3]=rgba[3]=1;
        auto d=U::probe(rgba,.25f,3);d.options.modes.fill(4);d.constants.references[0][2]=row;
        d.constants.vectors[row]=rgba;U::scissor(d,x0,y0,x1,y1);return d;
    };
    auto red=draw(0,127,0,0,8,16),green=draw(1,128,8,0,16,16),blue=draw(2,127,0,8,16,16);
    std::vector<SimpleMesh> first{U::clear(16,.25f,3),begin,U::command(red)};
    for(const auto &m:first) {(void)m;source.record(FrameIntegrityOutcome::accepted);}
    PreviewFramePart part;part.first=true;part.last=false;part.integrity=source.part(0,false);renderer.render(first,part);
    U::Batch last;last.commands={U::command(green),U::command(blue),end};
    U::query(last,{U::probe({1,1,1,1},.5f,3),U::probe({1,1,1,1},.25f,4)},0);U::present(last);
    for(const auto &m:last.commands) {(void)m;source.record(FrameIntegrityOutcome::accepted);}
    part.first=false;part.last=true;part.integrity=source.part(1,true);renderer.render(last.commands,part);
    red.constants.vectors[127].fill(9);green.constants.vectors[128].fill(7);blue.constants.vectors[127].fill(5);
    P::WorldResult result{Arena::captureTarget(renderer),q->result,last.queries.front().result};
    renderer.submitToGpu();return result;
}
inline void world(unsigned scale) {
    P::Collection collection;Pair pair(scale);
    P::Release full{Arena::makeEvent(*pair.full)},prefix{Arena::makeEvent(*pair.prefix)};
    require(full.event && prefix.event,"Prefix128 held command events");
    Arena::holdCommand(*pair.full,full.event,1);Arena::holdCommand(*pair.prefix,prefix.event,1);
    std::vector<P::WorldResult> expected,actual;
    for(unsigned frame=1;frame!=4;++frame) {expected.push_back(worldFrame(*pair.full,frame));actual.push_back(worldFrame(*pair.prefix,frame));}
    const auto off=pair.full->vertexPrefix128Info(),on=pair.prefix->vertexPrefix128Info();
    require(!off.requested && on.requested && on.appliedDraws>=6 && on.fullCalls>=3 && on.compactUploads && on.fullUploads,
            "Real world prefix128 path must exercise both bank widths");
    full.signal();prefix.signal();pair.full->waitForGpu();pair.prefix->waitForGpu();
    std::vector<MetalFrameTimings> a,b;pair.full->takeCompletedTimings(a);pair.prefix->takeCompletedTimings(b);
    require(a.size()==3 && b.size()==3,"Prefix128 held actual GPU completion count");
    for(unsigned n=0;n!=3;++n) {
        require(a[n].completedFrameId==n+1 && b[n].completedFrameId==n+1 && a[n].gpuSucceeded && b[n].gpuSucceeded &&
                a[n].completedIntegrity.complete() && b[n].completedIntegrity.complete() &&
                P::sameProof(a[n].completedIntegrity,b[n].completedIntegrity),"Prefix128 partial/held immutable proof identity");
        require(expected[n].covered->samples.load()==384 && actual[n].covered->samples.load()==384 &&
                !expected[n].rejected->samples.load() && !actual[n].rejected->samples.load(),
                "Prefix128 logical query/depthEqual/stencil behavior changed");
        for(unsigned y=0;y!=16*scale;++y)for(unsigned x=0;x!=16*scale;++x) {
            const unsigned color=((y/scale>=8?2:x/scale<8?0:1)+n)%3;
            for(unsigned side=0;side!=2;++side) {
                const auto &c=side?actual[n].pixels:expected[n].pixels;
                const auto *p=static_cast<const uint8_t*>(c.bytes.contents)+y*c.rowBytes+x*4;
                for(unsigned lane=0;lane!=4;++lane)require(p[lane]==((lane==color||lane==3)?255:0),"Prefix128 independent held region color");
            }
        }
    }
    require(pair.full->resizeRenderTarget(32,32,scale) && pair.prefix->resizeRenderTarget(32,32,scale),"Prefix128 resize after held retirement");
    auto d=P::base();auto c=Access::probe(*pair.prefix,d,P::inputs());pair.prefix->submitToGpu();pair.prefix->waitForGpu();
    require(c.bankBytes==2048,"Prefix128 reflection/binding survives resize");
    P::oracle({"prefix128-after-resize",d,2048,P::Oracle::identity},P::inputs(),c);
}
inline void run() {
    P::Environment p64("DARK_METAL_VERTEX_PREFIX64","0"),arena("DARK_METAL_VERTEX_CONSTANT_ARENA","0"),cache("DARK_METAL_VERTEX_CONSTANT_ARENA_CACHE","0");
    programs();cacheBits();bothPolicies();world(1);world(2);
    std::puts("[MetalVertexPrefix128] PASS raw production banks,127/128 boundaries, cache bits, mixed policies and held proofs.");
}
} // namespace DarkRecomp::MetalVertexPrefix128Regression
inline void runMetalVertexPrefix128Tests() {DarkRecomp::MetalVertexPrefix128Regression::run();}
