#pragma once
#include "metal_color_lut_tests.h"
#include "metal_vertex_prefix_tests.h"
#include "renderer/metal/logical_bloom_dirty_test_access.h"
#include "runtime/native/graphics_settings.h"
#include <unordered_map>

namespace DarkRecomp::MetalLogicalBloomDirtyRegression {
using namespace Native;
using Access = MetalLogicalBloomDirtyTestAccess;
using Arena = MetalVertexConstantArenaTestAccess;
namespace P = MetalVertexPrefixRegression;
namespace L = MetalColorLutRegression;
inline void require(bool ok, const char *why) { if (!ok) throw std::runtime_error(why); }
constexpr unsigned extent = 16;
constexpr uint32_t sourceTarget = 9951, consumerTarget = 9952;
struct Pair {
    NSView *view = [[NSView alloc] initWithFrame:NSMakeRect(0,0,extent,extent)];
    std::unique_ptr<EnginePreviewMetal> full, dirty;
    explicit Pair(unsigned scale) {
        { P::Environment policy("DARK_METAL_LOGICAL_BLOOM_DIRTY","0");
          full = std::make_unique<EnginePreviewMetal>((__bridge void *)view,extent*scale,extent*scale,scale); }
        { P::Environment policy("DARK_METAL_LOGICAL_BLOOM_DIRTY","1");
          dirty = std::make_unique<EnginePreviewMetal>((__bridge void *)view,extent*scale,extent*scale,scale); }
    }
};
inline SimpleMesh clear(uint32_t target, EngineVector color = {}) {
    SimpleMesh m;
    auto c = std::make_shared<WorldClear>(); c->targets[0] = target;
    c->viewport = {0,0,extent,extent}; c->flags = 1; c->color = color;
    m.worldClear = c; return m;
}
inline SimpleMesh resolve(uint32_t source, const WorldTexture &destination,
                          std::array<uint32_t,4> rectangle = {0,0,extent,extent},
                          std::array<uint32_t,2> offset = {}) {
    SimpleMesh m;
    auto r = std::make_shared<WorldResolve>(); r->targets[0] = source;
    r->viewport = {0,0,extent,extent}; r->rectangle = rectangle;
    r->destination = destination; r->offset = offset; m.worldResolve = r; return m;
}
inline SimpleMesh command(const WorldDraw &draw) {
    SimpleMesh result; result.world = std::make_shared<WorldDraw>(draw); return result;
}
inline WorldDraw consumer(const WorldTexture &input, bool final = false) {
    auto draw = L::draw(L::quad(),consumerTarget,extent,extent);
    draw.fragmentName = final ? "XREngine_Final5" : "XREngine_GaussClamped";
    const auto slot = final ? 1u : 0u;
    draw.textureObjects[slot] = input; draw.samplers[slot] = L::sampler(true,2);
    if (final) {
        draw.fragmentFlags = 8;
        draw.options.modes[1] = 0; // Same captured UV input drives the glow coordinate.
        auto scene = std::make_shared<ColorImage>();
        scene->width = scene->height = 1; scene->authoredMips = true;
        scene->pixels = {64,64,64,255}; draw.textures[0] = scene;
        draw.samplers[0] = L::sampler(false,2);
        draw.fragmentConstants[0] = {1,1,1,1}; draw.fragmentConstants[1] = {0,0,1,1};
    } else {
        draw.fragmentConstants[1] = draw.fragmentConstants[2] = draw.fragmentConstants[4] = {1,1,1,1};
        draw.fragmentConstants[5] = {0,0,0,1};
    }
    return draw;
}
struct Model {
    unsigned width, height, scale;
    std::vector<EngineVector> physical;
    explicit Model(const WorldTexture &texture, unsigned s)
        : width(texture.width),height(texture.height),scale(s),physical(width*height*s*s) {}
    std::vector<EngineVector> pattern(unsigned seed) const {
        auto result = physical;
        for (unsigned y = 0; y != height*scale; ++y)
            for (unsigned x = 0; x != width*scale; ++x)
                for (unsigned lane = 0; lane != 4; ++lane)
                    result[size_t(y)*width*scale+x][lane] =
                        float(((x*3+y*5+lane*7+seed*11) >> ((lane%3)+1)) & 1u);
        return result;
    }
    void write(unsigned x, unsigned y, unsigned w, unsigned h, const std::vector<EngineVector> &pixels) {
        require(w && h && x+w<=width*scale && y+h<=height*scale && pixels.size()==size_t(w)*h,
                "Bloom independent model bounds");
        for (unsigned row = 0; row != h; ++row)
            std::copy_n(pixels.data()+size_t(row)*w,w,physical.data()+size_t(y+row)*width*scale+x);
    }
    void fill(unsigned x, unsigned y, unsigned w, unsigned h, EngineVector color) {
        write(x*scale,y*scale,w*scale,h*scale,std::vector<EngineVector>(size_t(w)*h*scale*scale,color));
    }
    std::vector<EngineVector> logical() const {
        std::vector<EngineVector> result(width*height);
        for (unsigned y = 0; y != height; ++y)
            for (unsigned x = 0; x != width; ++x)
                for (unsigned lane = 0; lane != 4; ++lane) {
                    // Integer endpoint counts are independent of the GPU's
                    // float accumulation. All authored values are exactly0/1
                    // in formats6/26/54, yielding exact binary quarters at2x.
                    unsigned ones = 0;
                    for (unsigned sy=0;sy!=scale;++sy) for (unsigned sx=0;sx!=scale;++sx) {
                        const auto value=physical[size_t(y*scale+sy)*width*scale+x*scale+sx][lane];
                        require(value==0 || value==1,"Bloom model must retain binary endpoints");
                        ones += value==1;
                    }
                    result[size_t(y)*width+x][lane]=float(ones)/float(scale*scale);
                }
        return result;
    }
};
struct Snapshot {
    std::string label;
    Access::Capture full, dirty;
    std::vector<EngineVector> expected;
};
struct Frame {
    Pair &pair;
    FrameIntegrityAccumulator source;
    std::unordered_map<const WorldQuery*,std::shared_ptr<WorldQuery>> dirtyQueries;
    unsigned part = 0;
    Frame(Pair &p,unsigned id):pair(p) { source.begin(integrityCollectionEpoch(),id); }
    void append(const std::vector<SimpleMesh> &commands,bool last=false) {
        for (const auto &m:commands) { (void)m; source.record(FrameIntegrityOutcome::accepted); }
        PreviewFramePart packet; packet.first=part==0; packet.last=last;
        packet.integrity=source.part(part++,last);
        auto dirtyCommands=commands;
        for (auto &m:dirtyCommands) if (m.worldQuery) {
            auto &clone=dirtyQueries[m.worldQuery.get()];
            if (!clone) { clone=std::make_shared<WorldQuery>(); clone->result=std::make_shared<WorldQueryResult>(); }
            m.worldQuery=clone;
        }
        pair.full->render(commands,packet); pair.dirty->render(dirtyCommands,packet);
    }
};
inline void write(Pair &pair,const WorldTexture &texture,Model &model,unsigned x,unsigned y,
                  unsigned w,unsigned h,const std::vector<EngineVector> &pixels) {
    require(Access::writeNative(*pair.full,texture,x,y,w,h,pixels) &&
            Access::writeNative(*pair.dirty,texture,x,y,w,h,pixels),"Bloom actual physical write failed");
    model.write(x,y,w,h,pixels);
}
inline void snapshot(Pair &pair,const WorldTexture &texture,const Model &model,const char *label,
                     std::vector<Snapshot> &snapshots) {
    snapshots.push_back({label,Access::capture(*pair.full,texture),Access::capture(*pair.dirty,texture),model.logical()});
}
inline void check(const Snapshot &snapshot) {
    require(snapshot.full.width==snapshot.dirty.width && snapshot.full.height==snapshot.dirty.height &&
            snapshot.expected.size()==size_t(snapshot.full.width)*snapshot.full.height,"Bloom capture extent association");
    for (unsigned y=0;y!=snapshot.full.height;++y)
        for (unsigned x=0;x!=snapshot.full.width;++x)
            for (unsigned lane=0;lane!=4;++lane) {
                uint32_t a,b;
                const auto offset=size_t(x)*16+lane*4;
                std::memcpy(&a,static_cast<const uint8_t*>(snapshot.full.bytes.contents)+y*snapshot.full.rowBytes+offset,4);
                std::memcpy(&b,static_cast<const uint8_t*>(snapshot.dirty.bytes.contents)+y*snapshot.dirty.rowBytes+offset,4);
                const auto expected=std::bit_cast<uint32_t>(snapshot.expected[size_t(y)*snapshot.full.width+x][lane]);
                if (a!=b || a!=expected) {
                    std::fprintf(stderr,"[MetalBloomDirty] %s pixel=%u,%u lane=%u full=%08x dirty=%08x expected=%08x\n",
                                 snapshot.label.c_str(),x,y,lane,a,b,expected);
                    throw std::runtime_error("Logical bloom dirty conversion changed native float bits");
                }
            }
}
struct Output {
    Arena::ColorCapture full,dirty;
    Access::Capture fullFloat,dirtyFloat;
};
inline Output finish(Frame &frame,const WorldTexture &input,bool final=false) {
    const WorldTexture output{9961,9962,extent,extent,26,0};
    SimpleMesh present; present.worldPresent=std::make_shared<WorldTexture>(output);
    frame.append({clear(consumerTarget),command(consumer(input,final)),resolve(consumerTarget,output),present},true);
    Output result{Arena::captureTarget(*frame.pair.full),Arena::captureTarget(*frame.pair.dirty),
                  Access::capture(*frame.pair.full,output),Access::capture(*frame.pair.dirty,output)};
    return result;
}
inline void checkOutput(const Output &output) {
    require(output.full.width==output.dirty.width && output.full.height==output.dirty.height &&
            output.fullFloat.width==output.dirtyFloat.width && output.fullFloat.height==output.dirtyFloat.height,
            "Bloom downstream capture shape");
    for (size_t y=0;y!=output.full.height;++y)
        require(!std::memcmp(static_cast<const uint8_t*>(output.full.bytes.contents)+y*output.full.rowBytes,
                             static_cast<const uint8_t*>(output.dirty.bytes.contents)+y*output.dirty.rowBytes,
                             output.full.width*4),"Actual Gaussian/Final5 final output differs from full-conversion reference");
    for (size_t y=0;y!=output.fullFloat.height;++y)
        require(!std::memcmp(static_cast<const uint8_t*>(output.fullFloat.bytes.contents)+y*output.fullFloat.rowBytes,
                             static_cast<const uint8_t*>(output.dirtyFloat.bytes.contents)+y*output.dirtyFloat.rowBytes,
                             output.fullFloat.width*16),"Actual Gaussian/Final5 native float output differs from full reference");
}
inline void completed(Pair &pair,unsigned first,unsigned count,bool valid=true) {
    std::vector<MetalFrameTimings> a,b;
    pair.full->takeCompletedTimings(a); pair.dirty->takeCompletedTimings(b);
    require(a.size()==count && b.size()==count,"Bloom ordered GPU completion count");
    for (unsigned n=0;n!=count;++n)
        require(a[n].completedFrameId==first+n && b[n].completedFrameId==first+n &&
                a[n].gpuSucceeded && b[n].gpuSucceeded && P::sameProof(a[n].completedIntegrity,b[n].completedIntegrity) &&
                a[n].completedIntegrity.complete()==valid && (valid ||
                (a[n].completedIntegrity.reasons && a[n].completedIntegrity.counts.rejected)),
                "Bloom immutable source/encode/GPU proof association");
}
inline void submit(Pair &pair) { pair.full->submitToGpu(); pair.dirty->submitToGpu(); }
inline void runCase(unsigned format,unsigned scale) {
    P::Collection collection;
    Pair pair(scale);
    P::Release full{Arena::makeEvent(*pair.full)},dirty{Arena::makeEvent(*pair.dirty)};
    require(full.event && dirty.event,"Bloom held-command events");
    Arena::holdCommand(*pair.full,full.event,1); Arena::holdCommand(*pair.dirty,dirty.event,1);
    WorldTexture input{9953,9954,extent,extent,format,0};
    Model model(input,scale);
    std::vector<Snapshot> snapshots;
    std::vector<Output> outputs;
    auto query=std::make_shared<WorldQuery>(); query->result=std::make_shared<WorldQueryResult>();
    std::shared_ptr<WorldQueryResult> dirtyQuery;
    SimpleMesh queryBegin,queryEnd; queryBegin.worldQuery=queryEnd.worldQuery=query; queryBegin.worldQueryBegin=true;
    {
        Frame frame(pair,1);
        frame.append({clear(sourceTarget),resolve(sourceTarget,input)},true);
        auto pattern=model.pattern(0);
        write(pair,input,model,0,0,extent*scale,extent*scale,pattern);
        snapshot(pair,input,model,"first full every-pixel binary pattern",snapshots);
        const auto before=pair.dirty->logicalBloomDirtyInfo();
        snapshot(pair,input,model,"clean repeated helper read",snapshots);
        require(pair.dirty->logicalBloomDirtyInfo().conversionPixels==before.conversionPixels,
                "Repeated clean bloom reads must not encode a conversion");
        submit(pair);
    }
    // Internal native writes/captures run only between complete packets.
    // Actual consumer work and real resolves still stream in partial frames.
    write(pair,input,model,1,1,1,1,{{1,0,1,0}});
    snapshot(pair,input,model,"one physical subpixel",snapshots);
    write(pair,input,model,3,5,1,1,{{0,1,0,1}});
    write(pair,input,model,(extent-3)*scale,7*scale,1,1,{{1,0,0,1}});
    {
        Frame frame(pair,2);
        frame.append({clear(consumerTarget),queryBegin,command(consumer(input)),queryEnd});
        dirtyQuery=frame.dirtyQueries.at(query.get())->result;
        outputs.push_back(finish(frame,input));
        snapshot(pair,input,model,"distant accumulated native writes",snapshots);
        submit(pair);
    }
    {
        // Same key, different format while commands1/2 are genuinely held.
        // The old queued texture and logical readback must remain immutable.
        input.format=format==6?26:format==26?54:6;
        Frame frame(pair,3); frame.append({clear(sourceTarget),resolve(sourceTarget,input)});
        model=Model(input,scale);
        outputs.push_back(finish(frame,input,true));
        snapshot(pair,input,model,"same key format replacement first consumer",snapshots);
        auto pattern=model.pattern(3); write(pair,input,model,0,0,extent*scale,extent*scale,pattern);
        snapshot(pair,input,model,"same key replacement new physical pattern",snapshots);
        submit(pair);
    }
    full.signal(); dirty.signal(); // Before any fourth command/resize/renderer teardown wait.
    pair.full->waitForGpu(); pair.dirty->waitForGpu(); completed(pair,1,3);
    require(query->result->samples.load()==extent*extent && dirtyQuery && dirtyQuery->samples.load()==extent*extent,
            "Logical bloom conversion helpers must be excluded from the real normalized visibility query");
    {
        Frame frame(pair,4);
        frame.append({clear(sourceTarget,{1,0,0,1}),resolve(sourceTarget,input,{1,2,3,4},{4,1}),
                      clear(sourceTarget,{0,0,1,0}),resolve(sourceTarget,input,{8,8,9,9},{0,8})});
        // Independent literal extents: original resolve rounds right/bottom
        // up to8, then clips. Requested3x4/9x9 are deliberately not the result.
        model.fill(4,1,7,6,{1,0,0,1}); model.fill(0,8,8,8,{0,0,1,0});
        outputs.push_back(finish(frame,input));
        snapshot(pair,input,model,"rounded disjoint offset resolves",snapshots);
        submit(pair);
    }
    write(pair,input,model,extent*scale-1,extent*scale-1,1,1,{{1,1,0,1}});
    {
        Frame frame(pair,5); frame.append({clear(consumerTarget)});
        outputs.push_back(finish(frame,input,true));
        snapshot(pair,input,model,"last physical pixel touches one boundary cell",snapshots);
        submit(pair);
    }
    {
        Frame frame(pair,6);
        frame.append({clear(sourceTarget,{0,1,0,1}),resolve(sourceTarget,input)});
        model.fill(0,0,extent,extent,{0,1,0,1});
        outputs.push_back(finish(frame,input,true));
        snapshot(pair,input,model,"full rewrite",snapshots);
        Access::invalidateUnknown(*pair.full,input); Access::invalidateUnknown(*pair.dirty,input);
        snapshot(pair,input,model,"unknown write forces full",snapshots);
        submit(pair);
    }
    {
        input.format=format; input.width=input.height=8; model=Model(input,scale);
        Frame frame(pair,7); frame.append({clear(sourceTarget),resolve(sourceTarget,input,{0,0,8,8})});
        outputs.push_back(finish(frame,input));
        snapshot(pair,input,model,"same key extent replacement first consumer",snapshots);
        auto pattern=model.pattern(7); write(pair,input,model,0,0,8*scale,8*scale,pattern);
        snapshot(pair,input,model,"extent replacement new pattern",snapshots);
        submit(pair);
    }
    pair.full->waitForGpu(); pair.dirty->waitForGpu(); completed(pair,4,4);
    const unsigned nextScale=scale==1?2:1;
    require(pair.full->resizeRenderTarget(extent*nextScale,extent*nextScale,nextScale) &&
            pair.dirty->resizeRenderTarget(extent*nextScale,extent*nextScale,nextScale),"Bloom resize/scale reset");
    {
        input.width=input.height=extent; model=Model(input,nextScale);
        Frame frame(pair,8); frame.append({clear(sourceTarget),resolve(sourceTarget,input)});
        outputs.push_back(finish(frame,input));
        snapshot(pair,input,model,"resize first fresh cache",snapshots);
        auto pattern=model.pattern(8); write(pair,input,model,0,0,extent*nextScale,extent*nextScale,pattern);
        snapshot(pair,input,model,"resize new physical pattern",snapshots);
        submit(pair);
    }
    {
        Frame frame(pair,9); frame.append({clear(consumerTarget)});
        outputs.push_back(finish(frame,input,true));
        snapshot(pair,input,model,"retained clean input in actual Final5 glow consumer",snapshots);
        submit(pair);
    }
    pair.full->waitForGpu(); pair.dirty->waitForGpu(); completed(pair,8,2);
    {
        // Clipping to an empty source retains the backend rejected-work proof.
        // A correct later cached read cannot repair this same logical frame.
        Frame frame(pair,10);
        frame.append({resolve(sourceTarget,input,{extent,extent,extent+1,extent+1})});
        outputs.push_back(finish(frame,input));
        snapshot(pair,input,model,"rejected resolve keeps correct cache",snapshots);
        submit(pair);
    }
    pair.full->waitForGpu(); pair.dirty->waitForGpu(); completed(pair,10,1,false);
    const auto info=pair.dirty->logicalBloomDirtyInfo();
    require(!pair.full->logicalBloomDirtyInfo().requested && info.requested && info.partialConversions>=3 &&
            info.fullConversions>=3 && info.reuses && info.conversionPixels<info.fullEquivalentPixels,
            "Actual dirty conversion must save encoded pixels while preserving first/full/clean paths");
    // All earlier captures are checked after replacements and resize, so late
    // ownership errors cannot hide behind immediate per-frame CPU readback.
    for (const auto &capture:snapshots) check(capture);
    for (const auto &output:outputs) checkOutput(output);
}
inline void run() {
    struct Settings {
        GraphicsSettings previous=graphicsSettings();
        Settings() { auto next=previous; next.bloom=true; require(setGraphicsSettings(next),"Bloom fixture settings"); }
        ~Settings() { setGraphicsSettings(previous); }
    } settings;
    for (unsigned format:{6u,26u,54u}) for (unsigned scale:{1u,2u}) runCase(format,scale);
    std::puts("[MetalBloomDirty] PASS raw float endpoints, partial/rounded writes, consumers, held ownership and rejected proofs.");
}
} // namespace DarkRecomp::MetalLogicalBloomDirtyRegression
inline void runMetalLogicalBloomDirtyTests() { DarkRecomp::MetalLogicalBloomDirtyRegression::run(); }
