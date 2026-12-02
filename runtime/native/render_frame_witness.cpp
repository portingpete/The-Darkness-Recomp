#include "render_frame_witness.h"
#include "render_witness_api_state.h"
#include "runtime.h"
#include "ppc_context.h"
#include <array>
#include <atomic>
#include <cerrno>
#include <cfenv>
#include <cstdlib>
#include <cstring>
#include <new>
#if defined(__APPLE__)
#include <pthread.h>
#else
#include <windows.h>
#endif

namespace DarkRecomp::Native::RenderFrameWitness {
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
namespace Detail { bool systemFenvPolicy=false; }
#endif
namespace {
constexpr std::array countFields{
    &Counts::started,&Counts::finished,&Counts::accepted,&Counts::safeEmpty,&Counts::rejected,
    &Counts::outcomeUnknown,&Counts::commands,&Counts::deviceful,&Counts::deviceIndependent,
    &Counts::worldDraws,&Counts::presentCommands,&Counts::unknown,&Counts::mixed,&Counts::late,
    &Counts::videoStarted,&Counts::videoFinished};
void increment(uint64_t& value,uint64_t& issues) noexcept {
    if(value==UINT64_MAX)issues|=counterOverflow;else ++value;
}
bool independent(Kind k) noexcept {return k==Kind::query||k==Kind::video;}
bool balanced(const Counts& c) noexcept {
    return c.finished<=c.started && c.outstanding==c.started-c.finished &&
        c.accepted<=c.finished && c.safeEmpty<=c.finished-c.accepted &&
        c.rejected<=c.finished-c.accepted-c.safeEmpty &&
        c.outcomeUnknown==c.finished-c.accepted-c.safeEmpty-c.rejected &&
        c.videoFinished<=c.videoStarted && c.videoOutstanding==c.videoStarted-c.videoFinished &&
        c.deviceful<=c.started&&c.deviceIndependent==c.started-c.deviceful&&
        c.worldDraws<=c.deviceful&&c.presentCommands<=c.commands;
}
bool follows(const Counts& a,const Counts& b) noexcept {
    for(auto field:countFields)if(a.*field<b.*field)return false;
    return true;
}
bool compatible(const Owner& a,const Owner& b) noexcept {
    return sameThread(a,b)&&(!a.device||!b.device||a.device==b.device);
}
}
bool sameThread(const Owner& a,const Owner& b) noexcept {
    return a.producerTid==b.producerTid&&a.context==b.context&&a.base==b.base;
}
bool sameOwner(const Owner& a,const Owner& b) noexcept {return sameThread(a,b)&&a.device==b.device;}
void observeSemanticIdentity(FrameLifecycleAccumulator& value,uint64_t first,const LifecycleObservation& observation) noexcept {
    if(observation.identityChangeExhausted||observation.identityChangeGeneration!=first)value.noteIdentityChange();
}
bool Part::associationKnown() const noexcept {
    return version==schema&&sourceEpoch&&sourceFrameId&&intervalOccurrence&&owner.known()&&!issues&&
        !counts.unknown&&!counts.mixed&&!counts.late&&balanced(counts);
}
bool Part::complete() const noexcept {
    return associationKnown()&&sealed&&partCount==uint64_t(partIndex)+1&&terminalSwapOccurrence&&
        swapCaller==0x82241DA8&&frontbuffer&&counts.started&&counts.started==counts.finished&&
        !counts.outstanding&&!counts.videoOutstanding&&!counts.rejected&&!counts.outcomeUnknown&&
        counts.worldDraws&&counts.presentCommands==1&&counts.commands;
}
void Accumulator::merge(const Source& source) noexcept {
    value_.issues|=source.issues;
    if(!value_.intervalOccurrence) {
        value_.intervalOccurrence=source.intervalOccurrence;value_.owner=source.owner;
    } else if(value_.intervalOccurrence!=source.intervalOccurrence||!sameThread(value_.owner,source.owner)) {
        value_.issues|=mixedOwner;increment(value_.counts.mixed,value_.issues);
    }
    if(!source.intervalOccurrence||!source.owner.threadKnown()) {
        value_.issues|=missingOwner;increment(value_.counts.unknown,value_.issues);
    }
    if(value_.owner.device&&source.owner.device&&value_.owner.device!=source.owner.device) {
        value_.issues|=mixedDevice;increment(value_.counts.mixed,value_.issues);
    } else if(!value_.owner.device)value_.owner.device=source.owner.device;
    if(source.deviceIndependent!=independent(source.kind)||
       (!source.deviceIndependent&&!source.owner.device)) {
        value_.issues|=unknownDevice;increment(value_.counts.unknown,value_.issues);
    }
}
void Accumulator::start(Intent& intent,const Source& source,uint64_t epoch,uint64_t frame,bool video) noexcept {
    if(!value_.version)begin(epoch,frame);
    if(intent.active){value_.issues|=invalidOrder;return;}
    if(value_.sealed||value_.sourceEpoch!=epoch||value_.sourceFrameId!=frame)
        value_.issues|=invalidOrder;
    merge(source);
    intent={source,0,generation_,true,video};increment(nextIntent_,value_.issues);intent.ordinal=nextIntent_;
    intent.accumulator=this;increment(lifetimeOutstanding_,value_.issues);
    if(video) {
        increment(value_.counts.videoStarted,value_.issues);increment(value_.counts.videoOutstanding,value_.issues);
    } else {
        increment(value_.counts.started,value_.issues);increment(value_.counts.outstanding,value_.issues);
        increment(source.deviceIndependent?value_.counts.deviceIndependent:value_.counts.deviceful,value_.issues);
        if(source.kind==Kind::draw)increment(value_.counts.worldDraws,value_.issues);
    }
}
void Accumulator::begin(uint64_t epoch,uint64_t frame) noexcept {
    if(value_.version&&value_.sourceEpoch==epoch&&value_.sourceFrameId==frame)return;
    if(value_.version){reset();carryIssues_|=invalidOrder;}
    value_.version=schema;value_.sourceEpoch=epoch;value_.sourceFrameId=frame;
    value_.issues=carryIssues_;carryIssues_=0;
    if(lifetimeOutstanding_)value_.issues|=outstandingIntent;
}
void Accumulator::finish(Intent& intent,FrameIntegrityOutcome outcome) noexcept {
    if(!intent.active||intent.accumulator!=this) {
        value_.issues|=lateIntent;carryIssues_|=lateIntent;increment(value_.counts.late,value_.issues);return;
    }
    if(lifetimeOutstanding_)--lifetimeOutstanding_;
    if(intent.generation!=generation_||value_.sealed) {
        value_.issues|=lateIntent;carryIssues_|=lateIntent;increment(value_.counts.late,value_.issues);
        intent.active=false;return;
    }
    intent.active=false;
    auto& outstanding=intent.video?value_.counts.videoOutstanding:value_.counts.outstanding;
    if(!outstanding){value_.issues|=invalidOrder;return;}--outstanding;
    if(intent.video){increment(value_.counts.videoFinished,value_.issues);return;}
    increment(value_.counts.finished,value_.issues);
    switch(outcome) {
    case FrameIntegrityOutcome::accepted:case FrameIntegrityOutcome::fallback:increment(value_.counts.accepted,value_.issues);break;
    case FrameIntegrityOutcome::safeEmpty:increment(value_.counts.safeEmpty,value_.issues);break;
    case FrameIntegrityOutcome::rejected:increment(value_.counts.rejected,value_.issues);break;
    case FrameIntegrityOutcome::unknown:increment(value_.counts.outcomeUnknown,value_.issues);break;
    }
}
Command Accumulator::command(Intent& intent,const Source& current) noexcept {
    uint64_t issues=intent.source.issues|current.issues;
    if(!intent.active||intent.accumulator!=this||intent.video||intent.generation!=generation_||value_.sealed)issues|=lateIntent;
    if(intent.commandEmitted)issues|=invalidOrder;intent.commandEmitted=true;
    if(current.intervalOccurrence!=intent.source.intervalOccurrence||!sameThread(current.owner,intent.source.owner))issues|=mixedOwner;
    if(current.owner.device!=intent.source.owner.device)issues|=mixedDevice;
    value_.issues|=issues;
    if(issues){increment(value_.counts.unknown,value_.issues);}
    if(issues&(mixedOwner|mixedDevice))increment(value_.counts.mixed,value_.issues);
    if(issues&lateIntent)increment(value_.counts.late,value_.issues);
    increment(value_.counts.commands,value_.issues);
    if(intent.source.kind==Kind::present)increment(value_.counts.presentCommands,value_.issues);
    return {intent.source.intervalOccurrence,intent.ordinal,issues,intent.source.owner.device,intent.source.kind};
}
Part Accumulator::part(uint32_t index,bool last,const Terminal& terminal) noexcept {
    if(!value_.version){value_.version=schema;value_.issues|=missingOwner;}
    value_.partIndex=index;value_.partCount=last?(index==UINT32_MAX?0:index+1):0;value_.sealed=last;
    if(last) {
        if(!value_.owner.threadKnown())value_.issues|=missingOwner;
        value_.terminalSwapOccurrence=terminal.swapOccurrence;value_.swapCaller=terminal.caller;
        value_.frontbuffer=terminal.frontbuffer;value_.issues|=terminal.issues;
        if(!terminal.swapOccurrence||terminal.intervalOccurrence!=value_.intervalOccurrence||
           !sameOwner(terminal.owner,value_.owner))value_.issues|=mixedOwner;
        if(terminal.caller!=0x82241DA8)value_.issues|=invalidCaller;
        if(!terminal.frontbuffer)value_.issues|=badFrontbuffer;
        if(value_.counts.presentCommands!=1)value_.issues|=missingPresent;
        if(value_.counts.outstanding||value_.counts.videoOutstanding)value_.issues|=outstandingIntent;
        if(index==UINT32_MAX)value_.issues|=counterOverflow;
    }
    return value_;
}
void Accumulator::reset() noexcept {
    if(lifetimeOutstanding_)carryIssues_|=outstandingIntent;
    value_={};if(generation_==UINT64_MAX)carryIssues_|=counterOverflow;else ++generation_;
}
void SourceReceipt::accept(const Part& part,bool first,bool last,const FrameIntegrityPart& integrity) noexcept {
    const auto previous=value_;
    if(first){valid_=!open_;observedParts_=0;}else valid_&=open_&&
        part.intervalOccurrence==previous.intervalOccurrence&&compatible(part.owner,previous.owner)&&
        follows(part.counts,previous.counts)&&part.semanticIdentityFirst==previous.semanticIdentityFirst&&
        part.semanticIdentityLast>=previous.semanticIdentityLast&&
        (!previous.semanticIdentityExhausted||part.semanticIdentityExhausted);
    if(part.semanticSafety.identityConsistent&&
       (part.semanticIdentityExhausted||part.semanticIdentityFirst!=part.semanticIdentityLast))valid_=false;
    valid_&=part.version==schema&&part.sourceEpoch==integrity.proof.epoch&&
        part.sourceFrameId==integrity.proof.frameId&&part.partIndex==observedParts_&&
        part.partIndex==integrity.partIndex&&part.partCount==integrity.partCount&&part.sealed==last&&
        balanced(part.counts)&&integrity.proof.counts.balanced()&&part.counts.started==integrity.proof.counts.attempted&&
        part.counts.finished==integrity.proof.counts.attempted-integrity.proof.counts.outstanding&&
        part.counts.accepted==integrity.proof.counts.accepted&&
        part.counts.safeEmpty==integrity.proof.counts.safeEmpty&&part.counts.rejected==integrity.proof.counts.rejected&&
        part.counts.outcomeUnknown==integrity.proof.counts.unknown&&part.counts.outstanding==integrity.proof.counts.outstanding;
    if(observedParts_==UINT32_MAX)valid_=false;else ++observedParts_;
    if(last)valid_&=part.partCount==observedParts_;
    value_=part;if(!first)value_.issues|=previous.issues;
    if(!first)value_.semanticIdentityExhausted|=previous.semanticIdentityExhausted;
    semanticReceipt_.accept(part.semanticSafety,first,last);value_.semanticSafety=semanticReceipt_.snapshot();
    if(!valid_)value_.issues|=invalidOrder;
    open_=!last;
}
bool BodyReceipt::complete() const noexcept {
    return version==schema&&terminal.sourceEpoch&&terminal.sourceFrameId&&terminal.swapOccurrence&&terminal.intervalOccurrence&&terminal.owner.known()&&
        terminal.caller==0x82241DA8&&terminal.frontbuffer&&!terminal.issues&&!issues&&tailPublished&&
        normalReturn&&returnKnown&&vdSwapCount==1&&vdSwapCaller==0x828678D8&&
        vdSwapDevice==terminal.owner.device&&vdSwapFrontbuffer==terminal.frontbuffer;
}

namespace {
struct Slot {BodyReceipt receipt;std::atomic<bool> ready{false};};
struct Store {
    std::array<Slot,bodyReceiptCapacity> slots;
    std::atomic<uint32_t> claimed{0};uint32_t taken=0;
    std::atomic<uint64_t> intervals{0},swaps{0},dropped{0};
};
Store* store=nullptr;bool configurationAttempted=false;
struct Local {
    bool tidChecked=false;uint64_t tid=0,interval=0,issues=0;Owner owner;
    unsigned depth=0;std::array<BodyReceipt,4> bodies;
};
thread_local Local local;
using Detail::ApiState;
uint64_t next(std::atomic<uint64_t>& counter) noexcept {
    auto old=counter.load(std::memory_order_relaxed);
    while(old!=UINT64_MAX&&!counter.compare_exchange_weak(old,old+1,std::memory_order_relaxed)){}
    return old==UINT64_MAX?0:old+1;
}
Owner identity(const PPCContext* context,const uint8_t* base,uint32_t device) noexcept {
    // Guest entry has already established currentContext's image TLS. The
    // integer-only warm path performs no API, allocation, clock or logging.
    if(!context||currentContext!=context||!base)return {};
    if(!local.tidChecked) {
        ApiState preserve;local.tidChecked=true;
#if defined(__APPLE__)
        if(pthread_threadid_np(nullptr,&local.tid))local.tid=0;
#else
        local.tid=GetCurrentThreadId();
#endif
    }
    return {local.tid,reinterpret_cast<uintptr_t>(context),reinterpret_cast<uintptr_t>(base),device};
}
bool publish(const BodyReceipt& receipt) noexcept {
    auto index=store->claimed.load(std::memory_order_relaxed);
    while(index<bodyReceiptCapacity&&!store->claimed.compare_exchange_weak(index,index+1,std::memory_order_relaxed)){}
    if(index==bodyReceiptCapacity){next(store->dropped);return false;}
    store->slots[index].receipt=receipt;store->slots[index].ready.store(true,std::memory_order_release);
    return true;
}
BodyReceipt finishBody(bool& published) noexcept {
    published=false;
    if(!local.depth)return {};
    const auto index=--local.depth;
    if(index>=local.bodies.size())return {};
    auto body=local.bodies[index];
    if(!body.normalReturn)body.issues|=bodyAborted;
    if(!body.tailPublished)body.issues|=missingTail;
    if(!body.vdSwapCount)body.issues|=noVdSwap;
    if(body.vdSwapCount>1)body.issues|=multipleVdSwap;
    published=publish(body);
    if(!index&&!body.tailPublished){local.interval=0;local.owner={};local.issues=0;}
    return body;
}
}
bool configure(bool requested) noexcept {
    if(configurationAttempted)return requested==enabled();configurationAttempted=true;
    if(!requested)return true;
    ApiState preserve(false); // Startup environment access is itself protected.
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    const char* policy=std::getenv("DARK_MAC_OBSERVER_SYSTEM_FENV");
    Detail::systemFenvPolicy=policy&&std::strcmp(policy,"1")==0;
#endif
    store=new(std::nothrow) Store;return store!=nullptr;
}
bool enabled() noexcept {return store!=nullptr;}
bool systemFenvEnabled() noexcept {
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    return store&&Detail::systemFenvPolicy;
#else
    return false;
#endif
}
Source source(const PPCContext* context,const uint8_t* base,uint32_t device,Kind kind) noexcept {
    if(!store)return {};
    ApiState preserve; // Includes first resolution/initialization of observer TLS.
    const auto owner=identity(context,base,device);
    if(!local.interval) {
        local.interval=next(store->intervals);local.owner=owner;local.issues=0;
        if(!local.interval)local.issues|=counterOverflow;
    }
    if(!sameThread(owner,local.owner))local.issues|=mixedOwner;
    if(local.owner.device&&device&&local.owner.device!=device)local.issues|=mixedDevice;
    if(!local.owner.device)local.owner.device=device;
    if(local.depth&&local.bodies[(local.depth-1)%local.bodies.size()].tailPublished) {
        local.issues|=postSealWork;local.bodies[(local.depth-1)%local.bodies.size()].issues|=postSealWork;
    }
    uint64_t issues=local.issues;
    if(!owner.threadKnown())issues|=missingOwner;
    if(!independent(kind)&&!device)issues|=unknownDevice;
    return {owner,local.interval,issues,kind,independent(kind)};
}
SwapScope::SwapScope(const PPCContext& context,const uint8_t* base,uint32_t device,uint32_t frontbuffer,uint64_t caller,bool collect) noexcept {
    if(!store||!collect)return;
    ApiState preserve;
    const auto owner=identity(&context,base,device);active_=true;
    const auto index=local.depth++;
    if(index>=local.bodies.size()){local.issues|=nestedSwap;return;}
    auto& body=local.bodies[index];body={};body.version=schema;
    body.terminal={owner,local.interval,next(store->swaps),caller,local.issues,frontbuffer};
    if(index){body.issues|=nestedSwap;body.terminal.issues|=nestedSwap;for(unsigned n=0;n<index;++n){local.bodies[n].issues|=nestedSwap;local.bodies[n].terminal.issues|=nestedSwap;}}
    if(!owner.known()||!local.interval||!sameOwner(owner,local.owner))body.terminal.issues|=missingOwner;
    if(caller!=0x82241DA8)body.terminal.issues|=invalidCaller;
    if(!frontbuffer)body.terminal.issues|=badFrontbuffer;
    if(!body.terminal.swapOccurrence)body.terminal.issues|=counterOverflow;
}
Terminal terminal() noexcept {
    if(!store)return {};ApiState preserve;
    if(!local.depth||local.depth>local.bodies.size())return {};
    auto value=local.bodies[local.depth-1].terminal;value.issues|=local.bodies[local.depth-1].issues;return value;
}
void noteTailPublication(const Part& part) noexcept {
    if(!store)return;ApiState preserve;
    if(!local.depth||local.depth>local.bodies.size())return;
    auto& body=local.bodies[local.depth-1];
    if(body.tailPublished||!part.sealed||!part.sourceEpoch||!part.sourceFrameId||
       part.intervalOccurrence!=body.terminal.intervalOccurrence||
       part.terminalSwapOccurrence!=body.terminal.swapOccurrence||!sameOwner(part.owner,body.terminal.owner)) {
        body.issues|=missingTail;return;
    }
    body.terminal.sourceEpoch=part.sourceEpoch;body.terminal.sourceFrameId=part.sourceFrameId;body.tailPublished=true;
}
void SwapScope::tailPublished() noexcept {
    if(!active_)return;ApiState preserve;
    if(!local.depth||local.depth>local.bodies.size())return;
    if(!local.bodies[local.depth-1].tailPublished)local.bodies[local.depth-1].issues|=missingTail;
    local.interval=0;local.owner={};local.issues=0;
}
void SwapScope::returned(uint64_t rawR3) noexcept {
    if(!active_)return;ApiState preserve;
    if(!local.depth||local.depth>local.bodies.size())return;
    auto& body=local.bodies[local.depth-1];body.normalReturn=body.returnKnown=true;body.rawReturnR3=rawR3;
}
SwapScope::~SwapScope() noexcept {
    if(!active_)return;ApiState preserve;
    bool published=false;finishBody(published);
}
BodyReceipt SwapScope::finishNormal(uint64_t rawR3,bool& published) noexcept {
    published=false;if(!active_)return {};ApiState preserve;
    if(local.depth&&local.depth<=local.bodies.size()) {
        auto& body=local.bodies[local.depth-1];body.normalReturn=body.returnKnown=true;body.rawReturnR3=rawR3;
    }
    active_=false;return finishBody(published);
}
void vdSwap(const PPCContext& context,const uint8_t* base) noexcept {
    if(!store)return;ApiState preserve;
    if(!local.depth||local.depth>local.bodies.size())return;
    auto& body=local.bodies[local.depth-1];
    if(body.vdSwapCount==UINT32_MAX)body.issues|=counterOverflow;else ++body.vdSwapCount;
    body.vdSwapCaller=context.lr;body.vdSwapDevice=context.r31.u32;body.vdSwapFrontbuffer=context.r25.u32;
    const auto owner=identity(&context,base,context.r31.u32);
    if(!sameOwner(owner,body.terminal.owner)||context.lr!=0x828678D8||context.r25.u32!=body.terminal.frontbuffer)
        body.issues|=invalidVdSwap;
}
const BodyReceipt* takeBodyReceipt() noexcept {
    if(!store||store->taken>=bodyReceiptCapacity)return nullptr;
    auto& slot=store->slots[store->taken];if(!slot.ready.load(std::memory_order_acquire))return nullptr;
    ++store->taken;return &slot.receipt;
}
uint64_t droppedBodyReceipts() noexcept {return store?store->dropped.load(std::memory_order_acquire):0;}
} // namespace DarkRecomp::Native::RenderFrameWitness
