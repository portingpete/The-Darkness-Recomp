#include "runtime/native/render_frame_witness.h"
#include "runtime/native/render_witness_api_state.h"
#include "renderer/engine/simple_mesh.h"
#include "runtime/native/runtime.h"
#include "ppc_context.h"
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cfenv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <stdexcept>
#include <thread>
#include <type_traits>

using namespace DarkRecomp::Native;
namespace W=RenderFrameWitness;
namespace {
void require(bool ok,const char* why){if(!ok)throw std::runtime_error(why);}
W::Source source(W::Kind kind=W::Kind::draw,uint64_t interval=41,uint32_t device=7) {
    return {{0x100000001ull,0x1234,0x5678,device},interval,0,kind,kind==W::Kind::query||kind==W::Kind::video};
}
W::Terminal terminal(const W::Source& s,uint64_t occurrence=87) {
    W::Terminal t;t.owner=s.owner;t.intervalOccurrence=s.intervalOccurrence;t.swapOccurrence=occurrence;
    t.caller=0x82241DA8;t.frontbuffer=99;return t;
}
void emit(W::Accumulator& a,FrameIntegrityAccumulator& proof,W::Source s) {
    W::Intent i;auto ticket=proof.start();a.start(i,s,proof.snapshot().epoch,proof.snapshot().frameId);
    const auto command=a.command(i,s);require(command.intervalOccurrence==s.intervalOccurrence&&command.intentOrdinal,"Source command keeps its first intent identity");
    proof.finish(ticket,FrameIntegrityOutcome::accepted);a.finish(i,FrameIntegrityOutcome::accepted);
}
void portableContract() {
    W::Accumulator a;FrameIntegrityAccumulator proof;proof.begin(9,1);a.begin(9,1);
    W::Intent draw;auto ticket=proof.start();const auto s=source();a.start(draw,s,9,1);
    a.command(draw,s);
    const auto first=a.part(0,false,{});const auto firstProof=proof.part(0,false);
    require(first.associationKnown()&&!first.complete()&&first.counts.outstanding==1&&!first.terminalSwapOccurrence,
        "Partial source may coherently retain an outstanding triggering intent without a future swap");
    W::SourceReceipt received;received.accept(first,true,false,firstProof);
    proof.finish(ticket,FrameIntegrityOutcome::accepted);a.finish(draw,FrameIntegrityOutcome::accepted);
    emit(a,proof,source(W::Kind::query,41,0));emit(a,proof,source(W::Kind::present));
    auto last=a.part(1,true,terminal(s));auto lastProof=proof.part(1,true);received.accept(last,false,true,lastProof);
    require(last.complete()&&received.snapshot().complete()&&received.observedParts()==2&&
        received.snapshot().counts.started==3&&last.counts.deviceful==2&&last.counts.deviceIndependent==1,
        "Ordered cumulative parts conserve exact source outcomes and independent-device query counts");
    const auto frozen=last;
    W::SourceReceipt badOrder;badOrder.accept(last,true,true,lastProof);
    require(!badOrder.snapshot().complete(),"A final packet cannot replace its missing first part");
    W::Accumulator empty;empty.begin(9,2);const auto emptyPart=empty.part(0,true,{});
    require(emptyPart.version==1&&emptyPart.sourceEpoch==9&&emptyPart.sourceFrameId==2&&
        !emptyPart.counts.started&&!emptyPart.owner.producerTid&&!emptyPart.complete(),
        "Startup empty packets keep truthful schema/frame/epoch without inventing source work");
    for(unsigned kind=0;kind<6;++kind) {
        W::Accumulator n;FrameIntegrityAccumulator p;p.begin(10,kind+1);n.begin(10,kind+1);
        emit(n,p,source());auto other=source(W::Kind::draw);
        if(kind==0)++other.owner.producerTid;
        if(kind==1)++other.owner.context;
        if(kind==2)++other.owner.base;
        if(kind==3)++other.owner.device;
        if(kind==4)++other.intervalOccurrence;
        if(kind==5){other.owner.device=0;other.kind=W::Kind::unknown;}
        emit(n,p,other);emit(n,p,source(W::Kind::present));const auto out=n.part(0,true,terminal(s));
        require(!out.complete()&&out.issues&&out.counts.started==out.counts.finished&&p.snapshot().counts.accepted==3,
            "Mixed/foreign/unmapped sources remain balanced raw outcomes while refusing association");
    }
    W::Accumulator duplicate;duplicate.begin(9,3);W::Intent d;duplicate.start(d,s,9,3);
    duplicate.command(d,s);duplicate.command(d,s);duplicate.finish(d,FrameIntegrityOutcome::accepted);
    require(duplicate.snapshot().issues&W::invalidOrder,"One intent cannot silently duplicate commands");
    W::Accumulator owner,foreign;owner.begin(9,4);foreign.begin(9,4);W::Intent owned;owner.start(owned,s,9,4);
    foreign.finish(owned,FrameIntegrityOutcome::accepted);
    require(owned.active&&(foreign.snapshot().issues&W::lateIntent),"Foreign accumulator cannot consume another owner's live intent");
    owner.finish(owned,FrameIntegrityOutcome::safeEmpty);require(!owned.active&&owner.snapshot().counts.safeEmpty==1,"Original owner completes its real empty outcome");
    W::Accumulator late;late.begin(9,5);W::Intent old;late.start(old,s,9,5);
    const auto sealed=late.part(0,true,terminal(s));late.reset();late.begin(9,6);
    require(late.snapshot().issues&W::outstandingIntent,"Unresolved prior owner remains sticky across reset");
    late.finish(old,FrameIntegrityOutcome::accepted);
    require((late.snapshot().issues&W::lateIntent)&&!sealed.complete()&&sealed.counts.outstanding==1,
        "A late successful callback cannot repair the prior immutable sealed packet");
    W::Accumulator video;video.begin(9,7);W::Intent v;auto vs=source(W::Kind::video,41,0);video.start(v,vs,9,7,true);
    require(!video.snapshot().counts.started&&video.snapshot().counts.videoOutstanding==1,"Video has separate intent counts, not invented source-proof tickets");
    auto videoPart=video.part(0,true,terminal(s));video.reset();video.begin(9,8);video.finish(v,FrameIntegrityOutcome::safeEmpty);
    require(!videoPart.complete()&&(video.snapshot().issues&W::lateIntent),"Late video-only evidence cannot escape the source interval");
    require(frozen.counts.started==3&&frozen.terminalSwapOccurrence==87,"Following operations leave retained evidence immutable");
}
void semanticIdentityContract() {
    FrameLifecycleSource source;source.enable(true);GuestLifecycleSnapshot a;
    a.application=1;a.client=2;a.localPlayerId=3;a.applicationKnown=a.clientKnown=a.playerReady=true;
    source.publish(a);const auto initial=source.read();
    FrameLifecycleAccumulator legacy,observed;legacy.begin(1,initial);observed.begin(1,initial);
    auto b=a;b.client=4;source.publish(b);source.publish(a);const auto later=source.read();
    legacy.observe(later);observed.observe(later);W::observeSemanticIdentity(observed,initial.identityChangeGeneration,later);
    require(later.identityChangeGeneration==initial.identityChangeGeneration+2&&legacy.snapshot().identityConsistent&&
        !observed.snapshot().identityConsistent,"Ready identity A-to-B-to-A is sticky ONLY in the new semantic proof; legacy remains unchanged");
    FrameLifecycleDetail::NonwrappingGeneration exhausted{UINT64_MAX};exhausted.mutate();
    auto bad=later;bad.identityChangeGeneration=exhausted.value;bad.identityChangeExhausted=exhausted.exhausted;
    FrameLifecycleAccumulator invalid;invalid.begin(2,later);W::observeSemanticIdentity(invalid,UINT64_MAX,bad);
    require(!invalid.snapshot().identityConsistent,"Even matching saturated identity generations cannot certify semantic stability");
}
struct Fp {
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    uint64_t control=0,status=0;
    static Fp get(){Fp x;asm volatile("mrs %0, fpcr\n\tmrs %1, fpsr":"=r"(x.control),"=r"(x.status)::"memory");return x;}
    void set()const{asm volatile("msr fpcr, %0\n\tmsr fpsr, %1\n\tisb"::"r"(control),"r"(status):"memory");}
    bool operator==(const Fp&)const=default;
#else
    int round=0,flags=0;
    static Fp get(){return {std::fegetround(),std::fetestexcept(FE_ALL_EXCEPT)};}
    void set()const{std::fesetround(round);std::feclearexcept(FE_ALL_EXCEPT);if(flags)std::feraiseexcept(flags);}
    bool operator==(const Fp&)const=default;
#endif
};
void directApiStateContract() {
    std::fenv_t original;std::fegetenv(&original);const int originalError=errno;
    struct Restore{std::fenv_t& fp;int error;~Restore(){std::fesetenv(&fp);errno=error;}} restore{original,originalError};
    struct Unwind{};
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    constexpr unsigned variants=16;
#else
    constexpr unsigned variants=1;
#endif
    static_assert(!std::is_copy_constructible_v<W::Detail::ApiState>&&!std::is_move_constructible_v<W::Detail::ApiState>);
    for(bool system:{false,true})for(int rounding:{FE_TONEAREST,FE_DOWNWARD,FE_UPWARD,FE_TOWARDZERO})
        for(bool sticky:{false,true})for(unsigned variant=0;variant<variants;++variant) {
        std::fesetround(rounding);std::feclearexcept(FE_ALL_EXCEPT);
        if(sticky)std::feraiseexcept(FE_INVALID|FE_OVERFLOW|FE_INEXACT);
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
        auto setup=Fp::get();constexpr uint64_t modes=(1ull<<19)|(1ull<<24)|(1ull<<25);
        setup.control=(setup.control&~modes)|((variant&1)?1ull<<19:0)|
            ((variant&2)?1ull<<24:0)|((variant&4)?1ull<<25:0);
        setup.status=(setup.status&~uint64_t(0x0800009f))|(sticky?0x9full:0)|((variant&8)?0x08000000ull:0);
        setup.set();require(Fp::get()==setup,"Direct fixture establishes supported FZ16/FZ/DN/QC/status combinations without trap or reserved writes");
#endif
        const auto entry=Fp::get();auto alternate=entry;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
        alternate.control^=uint64_t(1)<<22; // One writable rounding bit, no trap-enable changes.
        alternate.status^=1; // Toggle IOC to cover both setting and clearing a sticky bit.
#else
        alternate.round=rounding==FE_UPWARD?FE_DOWNWARD:FE_UPWARD;
        alternate.flags^=FE_INVALID;
#endif
        for(unsigned mutation=0;mutation<4;++mutation) {
            errno=213;
            {
                W::Detail::ApiState boundary(system);
                auto changed=entry;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
                if(mutation&1)changed.control=alternate.control;
                if(mutation&2)changed.status=alternate.status;
#else
                if(mutation&1)changed.round=alternate.round;
                if(mutation&2)changed.flags=alternate.flags;
#endif
                if(mutation)changed.set();
                require(Fp::get()==changed,"Direct guard fixture establishes the requested raw register mutation");
                errno=901;
            }
            const auto error=errno;const auto after=Fp::get();
            require(after==entry&&error==213,"Internal guard preserves unchanged, control-only, status-only and both-register states plus errno");
        }
        errno=213;
        {
            W::Detail::ApiState outer(system);alternate.set();errno=902;
            {
                W::Detail::ApiState inner(system);entry.set();errno=903;
            }
            const auto error=errno;const auto after=Fp::get();
            require(after==alternate&&error==902,"Nested guard restores its immediate entry rather than the outer entry");
        }
        const auto outerError=errno;const auto afterOuter=Fp::get();
        require(afterOuter==entry&&outerError==213,"Outer guard restores its own exact state after nested work");
        errno=213;
        try{W::Detail::ApiState boundary(system);alternate.set();errno=904;throw Unwind{};}catch(const Unwind&){}
        const auto unwindError=errno;const auto afterUnwind=Fp::get();
        require(afterUnwind==entry&&unwindError==213,"Exception unwinding restores both raw registers and errno");
    }
}
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
template<unsigned Fault>struct ControlledFenv {
    static inline unsigned gets=0,sets=0;
    static inline int nativeGet=-1,nativeSet=-1;
    static void corrupt() noexcept {auto fp=Fp::get();fp.control^=uint64_t(1)<<22;fp.status^=0x08000001;fp.set();}
    static int get(std::fenv_t* environment) noexcept {
        ++gets;nativeGet=std::fegetenv(environment);errno=811;
        if constexpr(Fault==1){corrupt();return 7;}
        return nativeGet;
    }
    static int set(const std::fenv_t* environment) noexcept {
        ++sets;
        if constexpr(Fault==2){corrupt();errno=812;return 11;}
        nativeSet=std::fesetenv(environment);
        if constexpr(Fault==3)corrupt();
        errno=813;return nativeSet;
    }
};
template<unsigned Fault>void providerCase(bool system) {
    using Provider=ControlledFenv<Fault>;Provider::gets=Provider::sets=0;Provider::nativeGet=Provider::nativeSet=-1;
    const auto entry=Fp::get();errno=213;
    {
        W::Detail::BasicApiState<Provider> boundary(system);
        auto body=entry;body.control^=uint64_t(2)<<22;body.status^=0x08000010;body.set();errno=901;
    }
    const auto error=errno;const auto after=Fp::get();
    require(after==entry&&error==213,"Typed snapshot/set failures or successful wrong-state restore retain exact raw fallback and errno");
    require(Provider::gets==unsigned(system)&&Provider::sets==unsigned(system&&Fault!=1),
        "Raw mode calls no optional API and failed snapshot is never passed to restore");
    if(system)require(Provider::nativeGet==0,"Forced-get failure uses valid native snapshot storage, never an invalid pointer");
    if(system&&Fault!=1&&Fault!=2)require(Provider::nativeSet==0,"Forced-state failure follows an actual successful native restore");
}
void providerFailureContract() {
    const auto original=Fp::get();int* errorSlot=&errno;const int originalError=*errorSlot;
    struct Restore{Fp fp;int* slot;int error;~Restore(){*slot=error;fp.set();}}restore{original,errorSlot,originalError};
    providerCase<0>(false);providerCase<1>(false);providerCase<2>(false);providerCase<3>(false);
    providerCase<0>(true);providerCase<1>(true);providerCase<2>(true);providerCase<3>(true);
}
void actualGuestRoundingContract() {
    const auto original=Fp::get();int* errorSlot=&errno;const int originalError=*errorSlot;
    struct Restore{Fp fp;int* slot;int error;~Restore(){*slot=error;fp.set();}}restore{original,errorSlot,originalError};
    constexpr std::array<uint32_t,4> inputs{0x3fa00000,0xbfa00000,0x3fc00000,0x40200000};
    struct Case{uint32_t guest;std::array<uint32_t,4> expected;};
    constexpr std::array cases{
        Case{PPC_ROUND_NEAREST,{0x3f800000,0xbf800000,0x40000000,0x40000000}},
        Case{PPC_ROUND_UP,{0x40000000,0xbf800000,0x40000000,0x40400000}},
        Case{PPC_ROUND_DOWN,{0x3f800000,0xc0000000,0x3f800000,0x40000000}},
        Case{PPC_ROUND_TOWARD_ZERO,{0x3f800000,0xbf800000,0x3f800000,0x40000000}}};
    const auto check=[&](const Case& test){for(size_t i=0;i<inputs.size();++i){
        const float input=std::bit_cast<float>(inputs[i]);float result;
        asm volatile("frinti %s0, %s1":"=w"(result):"w"(input):"memory");
        require(std::bit_cast<uint32_t>(result)==test.expected[i],"Actual FRINTI follows actual PPC setcsr rounding, including signed and halfway inputs");
    }};
    for(bool system:{false,true})for(const auto& test:cases){
        PPCFPSCRRegister mode{};mode.loadFromHost();mode.storeFromGuest(test.guest);check(test);
        const auto entry=Fp::get();errno=213;
        {W::Detail::ApiState boundary(system);auto changed=entry;changed.control^=uint64_t(1)<<22;changed.status^=1;changed.set();errno=901;}
        const auto error=errno;require(Fp::get()==entry&&error==213,"Guard preserves actual guest rounding setup and raw status");check(test);
    }
}
#else
void providerFailureContract(){}
void actualGuestRoundingContract(){}
#endif
std::array<uint8_t,sizeof(PPCContext)> bytes(const PPCContext& c){std::array<uint8_t,sizeof(c)> b;std::memcpy(b.data(),&c,b.size());return b;}
void nativeReceiptContract() {
    require(!W::enabled()&&!W::systemFenvEnabled()&&!W::source(nullptr,nullptr,0,W::Kind::draw).intervalOccurrence&&!W::takeBodyReceipt(),"Default OFF creates no witness or optional system restore policy");
    require(W::configure(true),"Allocate bounded immutable body receipt store");
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    const char* system=std::getenv("DARK_MAC_OBSERVER_SYSTEM_FENV");
    require(W::systemFenvEnabled()==bool(system&&std::strcmp(system,"1")==0),"Native public guards use the process-fixed exact startup environment policy");
#endif
    PPCContext context{};auto* saved=currentContext;currentContext=&context;
    struct RestoreContext{PPCContext* previous;~RestoreContext(){currentContext=previous;}} restore{saved};
    std::array<uint8_t,256> base{};
    auto reset=[&] {
        {W::SwapScope scope(context,base.data(),7,99,0);scope.tailPublished();scope.returned(123);}
        const auto* r=W::takeBodyReceipt();require(r&&!r->complete(),"Invalid reset call cannot fake a qualified body");
    };
    uint64_t frame=0;
    for(int rounding:{FE_TONEAREST,FE_DOWNWARD,FE_UPWARD,FE_TOWARDZERO})for(bool sticky:{false,true}) {
        ++frame;
        std::fenv_t original;std::fegetenv(&original);std::fesetround(rounding);std::feclearexcept(FE_ALL_EXCEPT);
        if(sticky)std::feraiseexcept(FE_INVALID|FE_OVERFLOW|FE_INEXACT);
        errno=123;const auto entryFp=Fp::get();const auto entryContext=bytes(context);
        auto s=W::source(&context,base.data(),7,W::Kind::draw);W::Accumulator a;FrameIntegrityAccumulator p;p.begin(11,frame);a.begin(11,frame);
        emit(a,p,s);
        require(Fp::get()==entryFp&&errno==123&&bytes(context)==entryContext,"Native identity/TLS/getter observations preserve whole guest context, FP and errno");
        {
            W::SwapScope scope(context,base.data(),7,99,0x82241DA8);
            auto present=W::source(&context,base.data(),7,W::Kind::present);emit(a,p,present);
            const auto part=a.part(0,true,W::terminal());require(part.complete(),"Actual native source/swap identity is structurally complete");
            W::noteTailPublication(part);scope.tailPublished();
            context.lr=0x828678D8;context.r31.u64=7;context.r25.u64=99;
            // Legitimate original-body state changes must survive observers.
            std::fesetround(rounding==FE_UPWARD?FE_DOWNWARD:FE_UPWARD);std::feraiseexcept(FE_DIVBYZERO);errno=777;
            const auto bodyFp=Fp::get();const auto bodyContext=bytes(context);
            W::vdSwap(context,base.data());scope.returned(0xfedcba9876543210ull);
            require(Fp::get()==bodyFp&&errno==777&&bytes(context)==bodyContext,"Original body changes are outside observer guards");
        }
        const auto* receipt=W::takeBodyReceipt();require(receipt&&receipt->complete()&&receipt->terminal.sourceEpoch==11&&
            receipt->terminal.sourceFrameId==frame&&receipt->rawReturnR3==0xfedcba9876543210ull&&receipt->returnKnown,
            "Normal-return receipt preserves raw non-HRESULT return and exact actual tail frame/epoch");
        require(errno==777,"Publication preserves original body errno");std::fesetenv(&original);
    }
    struct OriginalThrow{};
    for(unsigned kind=0;kind<9;++kind) {
        auto s=W::source(&context,base.data(),7,W::Kind::draw);W::Accumulator a;FrameIntegrityAccumulator p;p.begin(12,kind+1);a.begin(12,kind+1);emit(a,p,s);
        try {
            W::SwapScope scope(context,base.data(),7,99,kind==2?0x82873BC4:0x82241DA8);
            emit(a,p,W::source(&context,base.data(),7,W::Kind::present));const auto part=a.part(0,true,W::terminal());
            if(kind!=6)W::noteTailPublication(part);scope.tailPublished();
            context.lr=kind==3?0xdeadbeefu:0x828678D8;context.r31.u64=7;context.r25.u64=99;
            if(kind==7)context.r31.u64=8;if(kind==8)context.r25.u64=100;
            if(kind==4)(void)W::source(&context,base.data(),7,W::Kind::draw);
            if(kind!=0)W::vdSwap(context,base.data());if(kind==1)W::vdSwap(context,base.data());
            if(kind==5)throw OriginalThrow{};
            scope.returned(9);
        }catch(const OriginalThrow&){require(kind==5,"Only original-body throw escapes its scope");}
        const auto* r=W::takeBodyReceipt();require(r&&!r->complete()&&r->issues+r->terminal.issues,
            "No-swap/double/direct/wrongVD/postseal/aborted/missingtail branch cannot become positive evidence");
        if(kind==4)require(r->issues&W::postSealWork,"Late original-body source work poisons the OLD body receipt too");
        reset();
    }
    (void)W::source(&context,base.data(),7,W::Kind::draw);
    {
        W::SwapScope outer(context,base.data(),7,99,0x82241DA8);
        {W::SwapScope inner(context,base.data(),7,99,0x82241DA8);inner.returned(1);}
        outer.returned(2);
    }
    for(unsigned n=0;n<2;++n){const auto* r=W::takeBodyReceipt();require(r&&!r->complete()&&(r->issues&W::nestedSwap),"Nested actual scopes both retain explicit rejection evidence");}
    reset();
    require(!W::droppedBodyReceipts(),"All bounded receipts retained exactly once");
}
void actualQueueContract() {
    setFrameIntegrityCollectionEnabled(true);frameLifecycleSource().enable(true);enableEnginePreview();
    setPreviewFrameBackpressure(true,true);
    PPCContext context{};auto* saved=currentContext;currentContext=&context;
    struct RestoreContext{PPCContext* previous;~RestoreContext(){currentContext=previous;}} restore{saved};
    std::array<uint8_t,1600> base{};base[17]=64;
    GuestLifecycleSnapshot guest;guest.application=1;guest.client=2;guest.localPlayerId=3;
    guest.applicationKnown=guest.clientKnown=guest.playerReady=true;frameLifecycleSource().publish(guest);
    std::vector<DarkRecomp::SimpleMesh> commands;PreviewFramePart part;
    require(frameLifecycleSource().read().identityChangeGeneration>0,"Empty queue test observes a real nonzero identity generation");
    previewEndFrame();
    require(takePreviewFrame(commands,0,&part)&&commands.empty()&&part.integrity.proof.complete()&&
        !part.integrity.proof.counts.attempted&&part.lifecycle.known&&part.lifecycle.identityConsistent&&
        part.lifecycle.frameId==part.integrity.proof.frameId,
        "First empty queue packet retains its actual complete empty source proof and legacy lifecycle observation");
    const auto& emptyWitness=part.renderWitness;
    require(emptyWitness.version==1&&emptyWitness.sourceEpoch==part.integrity.proof.epoch&&
        emptyWitness.sourceFrameId==part.integrity.proof.frameId&&!emptyWitness.counts.started&&
        !emptyWitness.semanticSafety.known&&!emptyWitness.semanticSafety.frameId&&
        !emptyWitness.semanticIdentityFirst&&!emptyWitness.semanticIdentityLast&&!emptyWitness.semanticIdentityExhausted,
        "No first source intent means semantic identity generations remain unobserved, not borrowed from empty publication");
    W::SourceReceipt emptyReceipt;emptyReceipt.accept(emptyWitness,part.first,part.last,part.integrity);
    require(!emptyReceipt.snapshot().complete()&&!(emptyReceipt.snapshot().issues&W::invalidOrder),
        "An empty packet remains unqualified without contradicting its unknown semantic scope");
    // A real gamma-only queue packet proves source/part association, and MUST
    // remain non-render-complete: it has no world draw or actual Present.
    previewObserveDisplayGamma(base.data(),16,false,7);previewEndFrame();
    require(takePreviewFrame(commands,0,&part)&&commands.size()==1&&part.renderWitness.version==1&&
        part.renderWitness.sourceEpoch==part.integrity.proof.epoch&&
        part.renderWitness.sourceFrameId==part.integrity.proof.frameId&&
        part.renderWitness.counts.started==1&&part.renderWitness.counts.finished==1&&
        part.renderWitness.counts.commands==1&&commands[0].renderWitness.intervalOccurrence==part.renderWitness.intervalOccurrence&&
        !part.renderWitness.complete(),"Actual queue cannot certify a no-world/no-swap packet despite complete source proof");
    require(part.integrity.proof.complete()&&part.renderWitness.semanticSafety.frameId==part.lifecycle.frameId,
        "New witness cannot damage legacy completeness or invent semantic frame identity");
    const auto old=part;
    {PreviewCaptureScope empty;empty.empty();}previewEndFrame();takePreviewFrame(commands,0,&part);
    require(part.renderWitness.counts.started==1&&part.renderWitness.counts.safeEmpty==1&&
        !part.renderWitness.complete()&&old.renderWitness.counts.commands==1,"No-command intents remain captured; later packets cannot mutate old evidence");
    base[17]=128;previewObserveDisplayGamma(base.data(),16,false,7);
    auto changed=guest;changed.client=4;frameLifecycleSource().publish(changed);frameLifecycleSource().publish(guest);
    previewEndFrame();require(takePreviewFrame(commands,0,&part),"Identity transition packet delivered");
    require(part.lifecycle.identityConsistent&&!part.renderWitness.semanticSafety.identityConsistent&&
        part.renderWitness.semanticIdentityLast>part.renderWitness.semanticIdentityFirst,
        "Actual queue retains A-to-B-to-A generation evidence only in its new first-intent semantic scope");
    // A second producer can contribute a balanced no-command intent while a
    // real first producer waits. Completeness alone cannot confer ownership.
    base[17]=192;previewObserveDisplayGamma(base.data(),16,false,7);previewEndFrame();
    base[16]=1;base[17]=0;
    std::exception_ptr failure;
    std::thread producer([&]{PPCContext worker{};currentContext=&worker;try {
        previewObserveDisplayGamma(base.data(),16,false,7);previewEndFrame();
    }catch(...){failure=std::current_exception();}currentContext=nullptr;});
    struct Join{std::thread& thread;~Join(){if(thread.joinable()){setPreviewFrameBackpressure(false);thread.join();}}} join{producer};
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    while(!previewLifecycleQueueDiagnostic().waitingPublishers&&std::chrono::steady_clock::now()<deadline)std::this_thread::yield();
    require(previewLifecycleQueueDiagnostic().waitingPublishers==1,"Actual source publisher reached backpressure wait");
    {PreviewCaptureScope empty(true,FrameIntegrityReason::capture,{&context,base.data(),0,W::Kind::query});empty.empty();}
    require(takePreviewFrame(commands,0,&part),"Release prior ready packet");producer.join();if(failure)std::rethrow_exception(failure);
    require(takePreviewFrame(commands,0,&part)&&part.integrity.proof.complete()&&part.renderWitness.counts.started==2&&
        part.renderWitness.counts.finished==2&&part.renderWitness.counts.mixed&&!part.renderWitness.complete(),
        "Balanced actual foreign source outcomes are retained but never certify a single render owner");
    previewObserveVideo(base.data(),0,2);previewEndFrame();require(takePreviewFrame(commands,0,&part),"Actual failed video observation packet delivered");
    require(!part.integrity.proof.counts.attempted&&!part.renderWitness.counts.started&&
        part.renderWitness.counts.videoStarted==1&&part.renderWitness.counts.videoFinished==1&&
        !part.renderWitness.semanticSafety.videoProvenanceKnown,
        "Actual lifecycle-only video contributes separate complete evidence without inventing old source tickets");
    std::exception_ptr streamedFailure;
    std::thread streaming([&]{PPCContext worker{};currentContext=&worker;try {
        std::array<uint8_t,1600> pixels{};
        for(unsigned i=1;i<=520;++i){pixels[16]=uint8_t((i*64)>>8);pixels[17]=uint8_t(i*64);previewObserveDisplayGamma(pixels.data(),16,false,7);}
        previewEndFrame();
    }catch(...){streamedFailure=std::current_exception();}currentContext=nullptr;});
    Join joinStreaming{streaming};FrameIntegrityReceipt sourceReceipt;W::SourceReceipt witnessReceipt;
    unsigned parts=0;bool last=false,partialOutstanding=false;uint64_t interval=0;
    while(!last&&parts<4) {
        require(takePreviewFrame(commands,5000,&part),"Actual streamed witness packet delivered");
        if(!parts)interval=part.renderWitness.intervalOccurrence;
        require(interval&&part.renderWitness.intervalOccurrence==interval&&std::all_of(commands.begin(),commands.end(),
            [&](const auto& c){return c.renderWitness.intervalOccurrence==interval&&c.renderWitness.intentOrdinal;}),
            "Every actual source/command/part retains the first interval occurrence");
        sourceReceipt.accept(part.integrity,part.first,part.last);witnessReceipt.accept(part.renderWitness,part.first,part.last,part.integrity);
        if(!part.last)partialOutstanding|=part.renderWitness.counts.outstanding==1&&part.renderWitness.associationKnown();
        last=part.last;++parts;
    }
    if(!last)setPreviewFrameBackpressure(false);streaming.join();if(streamedFailure)std::rethrow_exception(streamedFailure);
    require(last&&parts==2&&partialOutstanding&&sourceReceipt.snapshot().complete()&&
        witnessReceipt.snapshot().counts.started==520&&witnessReceipt.snapshot().counts.finished==520&&
        witnessReceipt.snapshot().counts.commands==520&&!witnessReceipt.snapshot().counts.outstanding,
        "Real512 split retains the triggering source and exact cumulative520 outcomes without premature sealing");
    setPreviewFrameBackpressure(false);setFrameIntegrityCollectionEnabled(false);
}
// Uses the production leases, real queue waits/512 split, and actual witness
// return publication. No synthetic GPU completion or original SDK claim.
void captureCloseContract() {
    setFrameIntegrityCollectionEnabled(true);setPreviewFrameBackpressure(true,true);
    // The preceding fixture deliberately disabled backpressure after a sealed
    // frame. Publish its inherited cancellation instead of clearing the proof.
    std::vector<DarkRecomp::SimpleMesh> inheritedCommands;PreviewFramePart inheritedPart;
    previewEndFrame();
    require(takePreviewFrame(inheritedCommands,0,&inheritedPart)&&inheritedCommands.empty()&&
        inheritedPart.first&&inheritedPart.last&&inheritedPart.integrity.proof.epoch==integrityCollectionEpoch()&&
        inheritedPart.integrity.proof.frameId&&!inheritedPart.integrity.proof.known&&
        inheritedPart.integrity.proof.sealed&&!inheritedPart.integrity.proof.cancelled&&
        inheritedPart.integrity.proof.counts.balanced()&&!inheritedPart.integrity.proof.counts.attempted&&
        inheritedPart.integrity.proof.reasons==frameIntegrityReason(FrameIntegrityReason::cancelled)&&
        !inheritedPart.integrity.proof.complete(),"Actual empty packet preserves inherited cancellation without inventing source attempts");
    const auto inherited=inheritedPart;
    std::array<uint8_t,sizeof(inherited)> inheritedBytes;std::memcpy(inheritedBytes.data(),&inherited,sizeof(inherited));
    require(requestPreviewCaptureClose(),"Live evidence capture accepts a bounded close request");
    PreviewCaptureBoundary foreign(PreviewCaptureBoundaryKind::originalSdk);
    std::atomic<unsigned> phase{0},go{0};std::exception_ptr failure;
    auto await=[](const std::atomic<unsigned>& value,unsigned wanted) {
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        while(value.load(std::memory_order_acquire)<wanted&&std::chrono::steady_clock::now()<deadline)std::this_thread::yield();
        require(value.load(std::memory_order_acquire)>=wanted,"Close test reached its deterministic handshake");
    };
    std::thread producer([&] {
        PPCContext context{};currentContext=&context;std::array<uint8_t,1600> base{};
        try {
            auto gamma=[&](unsigned value){base[16]=uint8_t(value>>8);base[17]=uint8_t(value);previewObserveDisplayGamma(base.data(),16,false,7);};
            auto finish=[&](W::SwapScope& swap,PreviewCaptureBoundary& boundary,uint64_t raw) {
                // Model legitimate original-body changes, outside all guards.
                context.lr=0x828678D8;context.r31.u64=7;context.r25.u64=99;context.r3.u64=raw;
                base[3]^=0x41;std::fesetround(FE_UPWARD);std::feraiseexcept(FE_INEXACT);errno=771;
                const auto state=Fp::get();const auto registers=bytes(context);const auto memory=base;
                W::vdSwap(context,base.data());bool published=false;
                const auto body=swap.finishNormal(context.r3.u64,published);
                require(published&&body.normalReturn&&body.rawReturnR3==raw,"Real receipt publishes before the close attempt");
                boundary.returned(body,published);
                require(Fp::get()==state&&errno==771&&bytes(context)==registers&&base==memory,
                    "New return/lease operations preserve original body FP, errno, registers and memory");
            };
            // A world-active outer wrapper does not own a pageflip publication
            // lease. Its enclosed actual SDK boundary must remain eligible.
            PreviewCaptureBoundary worldOuter(PreviewCaptureBoundaryKind::outerPageFlip,false);
            for(unsigned i=1;i<=520;++i)gamma(i*64);
            {
                PreviewCaptureBoundary boundary(PreviewCaptureBoundaryKind::originalSdk);
                W::SwapScope swap(context,base.data(),7,99,0x82241DA8,boundary.captureAllowed());
                previewEndFrame(&boundary);swap.tailPublished();
                phase.store(1,std::memory_order_release);await(go,1);
                finish(swap,boundary,0x1111222233334444ull);
            }
            phase.store(2,std::memory_order_release);await(go,2);
            {
                PreviewCaptureScope held(true,FrameIntegrityReason::capture,{&context,base.data(),0,W::Kind::query});
                PreviewVideoCaptureScope video(base.data());video.known();gamma(40000);
                PreviewCaptureBoundary boundary(PreviewCaptureBoundaryKind::originalSdk);
                W::SwapScope swap(context,base.data(),7,99,0x82241DA8,boundary.captureAllowed());
                previewEndFrame(&boundary);swap.tailPublished();finish(swap,boundary,2);
                phase.store(3,std::memory_order_release);await(go,3);held.empty();
            } // Real late ordinary/video completion cannot repair the old tail.
            phase.store(4,std::memory_order_release);await(go,4);
            {
                // A pre-world terminator can enclose the first world SDK call.
                // Its own older tail must never be borrowed as that SDK tail.
                gamma(41024);PreviewCaptureBoundary outer(PreviewCaptureBoundaryKind::outerPageFlip);
                previewEndFrame(&outer);gamma(42048);
                PreviewCaptureBoundary boundary(PreviewCaptureBoundaryKind::originalSdk);
                W::SwapScope swap(context,base.data(),7,99,0x82241DA8,boundary.captureAllowed());
                previewEndFrame(&boundary);swap.tailPublished();finish(swap,boundary,3);outer.returned();
            }
            phase.store(5,std::memory_order_release);await(go,5);
            gamma(43072);
            {
                PreviewCaptureBoundary boundary(PreviewCaptureBoundaryKind::originalSdk);
                W::SwapScope swap(context,base.data(),7,99,0x82241DA8,boundary.captureAllowed());
                previewEndFrame(&boundary);swap.tailPublished();
                phase.store(6,std::memory_order_release);await(go,6);
                finish(swap,boundary,0xabcdef0123456789ull);
            }
            worldOuter.returned();
            require(previewCaptureCloseStatus().closed,"The final actual normal SDK return closes quiescent admission");
            phase.store(7,std::memory_order_release);await(go,7);
            // Teardown can disable the epoch before these late producers run.
            // Declining evidence must not suppress legitimate guest effects.
            PreviewCaptureScope denied(true,FrameIntegrityReason::capture,{&context,base.data(),7,W::Kind::draw});
            PreviewVideoCaptureScope deniedVideo(base.data());
            PreviewCaptureBoundary deniedBoundary(PreviewCaptureBoundaryKind::originalSdk);
            W::SwapScope deniedSwap(context,base.data(),7,99,0x82241DA8,deniedBoundary.captureAllowed());
            require(!denied.captureAllowed()&&!deniedVideo.captureAllowed()&&!deniedBoundary.captureAllowed(),
                "Future ordinary/video/SDK admission stays closed after collection is disabled");
            unsigned calls=0;auto original=[&]{++calls;context.r3.u64=0xfedcba9876543210ull;base[9]=117;errno=713;};
            original();previewObserveDisplayGamma(base.data(),16,false,7);previewObserveVideo(base.data(),0,2);previewEndFrame();
            bool published=true;const auto absent=deniedSwap.finishNormal(context.r3.u64,published);deniedBoundary.returned(absent,published);
            require(calls==1&&context.r3.u64==0xfedcba9876543210ull&&base[9]==117&&errno==713&&!published&&!absent.version,
                "Closed observation leaves original callback effects intact and invents no return receipt");
        } catch(...) {failure=std::current_exception();phase.store(UINT32_MAX,std::memory_order_release);}
        currentContext=nullptr;
    });
    struct Release {
        std::atomic<unsigned>& go;std::thread& producer;
        ~Release(){if(producer.joinable()){go.store(UINT32_MAX,std::memory_order_release);setPreviewFrameBackpressure(false);producer.join();}}
    } release{go,producer};
    std::vector<DarkRecomp::SimpleMesh> commands;PreviewFramePart part;FrameIntegrityReceipt stream;
    unsigned parts=0;bool last=false;
    while(!last&&parts<4) {
        require(takePreviewFrame(commands,5000,&part),"Real streamed close packet delivered");
        stream.accept(part.integrity,part.first,part.last);last=part.last;++parts;
    }
    await(phase,1);require(phase.load()!=UINT32_MAX&&last&&parts==2&&stream.snapshot().complete()&&
        stream.snapshot().counts.attempted==520&&!previewCaptureCloseStatus().closed,
        "Close request preserves the real512 split and all520 intents, and waits for body return");
    go.store(1,std::memory_order_release);await(phase,2);
    require(!previewCaptureCloseStatus().closed&&previewCaptureCloseStatus().boundaryScopes==1,
        "A foreign admitted boundary prevents premature closure after a published SDK receipt");
    foreign.returned();go.store(2,std::memory_order_release);
    require(takePreviewFrame(commands,5000,&part),"Outstanding ordinary/video tail delivered");
    const auto unsafe=part;await(phase,3);const auto held=previewCaptureCloseStatus();
    require(!held.closed&&held.sourceScopes==1&&held.videoScopes==1&&
        unsafe.integrity.proof.counts.outstanding==1&&unsafe.renderWitness.counts.videoOutstanding==1,
        "Ordinary and video-only lifetime obligations both block the real close cut");
    go.store(3,std::memory_order_release);await(phase,4);
    require(!previewCaptureCloseStatus().closed&&unsafe.integrity.proof.counts.outstanding==1&&
        unsafe.renderWitness.counts.videoOutstanding==1,"Late finish does not rewrite the old immutable tail");
    go.store(4,std::memory_order_release);
    require(takePreviewFrame(commands,5000,&part),"Actual pre-world outer tail delivered");const auto outerFrame=part.integrity.proof.frameId;
    require(takePreviewFrame(commands,5000,&part)&&part.integrity.proof.frameId==outerFrame+1,"Actual nested SDK tail has its own next source frame");
    await(phase,5);require(!previewCaptureCloseStatus().closed,"Pre-world-to-world transition cannot borrow an older outer tail");
    go.store(5,std::memory_order_release);require(takePreviewFrame(commands,5000,&part),"Final actual tail delivered");
    const auto finalFrame=part.integrity.proof.frameId,finalEpoch=part.integrity.proof.epoch;
    await(phase,6);require(!previewCaptureCloseStatus().closed,"Draining a tail cannot fake normal SDK return");
    go.store(6,std::memory_order_release);await(phase,7);const auto closed=previewCaptureCloseStatus();
    require(closed.closed&&closed.requested&&closed.supported&&closed.finalBodyPublished&&
        closed.boundaryKind==PreviewCaptureBoundaryKind::originalSdk&&closed.finalFrameId==finalFrame&&closed.finalEpoch==finalEpoch&&
        closed.finalSwapOccurrence==part.renderWitness.terminalSwapOccurrence&&!closed.sourceScopes&&!closed.videoScopes&&
        !closed.boundaryScopes&&!closed.failureReasons,"Final cut uses the exact real tail/body key and no remaining producer leases");
    setFrameIntegrityCollectionEnabled(false);go.store(7,std::memory_order_release);producer.join();if(failure)std::rethrow_exception(failure);
    require(!takePreviewFrame(commands,0,&part),"No future captured packet appears after the acknowledged final frame");
    unsigned receipts=0;uint64_t lastBodyFrame=0;
    while(const auto* body=W::takeBodyReceipt()){++receipts;lastBodyFrame=body->terminal.sourceFrameId;}
    require(receipts==4&&lastBodyFrame==finalFrame,"Every admitted SDK receipt is retained once, with no post-cut orphan");
    require(std::memcmp(inheritedBytes.data(),&inherited,sizeof(inherited))==0&&!inherited.integrity.proof.complete()&&
        inherited.integrity.proof.reasons==frameIntegrityReason(FrameIntegrityReason::cancelled),
        "Later successful capture closure cannot repair the copied cancelled packet");
    setPreviewFrameBackpressure(false);
}
void receiptCapacityContract() {
    PPCContext context{};auto* saved=currentContext;currentContext=&context;std::array<uint8_t,8> base{};
    struct RestoreContext{PPCContext* previous;~RestoreContext(){currentContext=previous;}} restore{saved};
    for(unsigned i=0;i<W::bodyReceiptCapacity+1;++i){W::SwapScope scope(context,base.data(),7,99,0);scope.returned(123);}
    require(W::droppedBodyReceipts()>0,"A full immutable receipt store reports loss explicitly");
    unsigned retained=0;while(const auto* r=W::takeBodyReceipt()){require(!r->complete(),"Overflow cannot fabricate successful completion");++retained;}
    require(retained>0&&retained<=W::bodyReceiptCapacity,"Bounded receipt store remains readable after exhaustion");
}
}
int main() {
    try {portableContract();semanticIdentityContract();directApiStateContract();providerFailureContract();actualGuestRoundingContract();nativeReceiptContract();actualQueueContract();captureCloseContract();receiptCapacityContract();std::puts("Original render witness source/body/queue contracts passed");return 0;}
    catch(const std::exception& e){setPreviewFrameBackpressure(false);setFrameIntegrityCollectionEnabled(false);std::fprintf(stderr,"Render witness: %s\n",e.what());return 1;}
}
