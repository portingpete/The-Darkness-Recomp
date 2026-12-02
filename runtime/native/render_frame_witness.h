#pragma once
#include "frame_integrity.h"
#include "frame_lifecycle.h"
#include <cstdint>

struct PPCContext;
namespace DarkRecomp::Native::RenderFrameWitness {
constexpr uint32_t schema = 1, bodyReceiptCapacity = 65536;
enum class Kind : uint8_t { unknown, draw, clear, resolve, gamma, present, query, video, legacyGui };
enum Issue : uint64_t {
    missingOwner=1ull<<0, mixedOwner=1ull<<1, unknownDevice=1ull<<2, mixedDevice=1ull<<3,
    lateIntent=1ull<<4, outstandingIntent=1ull<<5, nestedSwap=1ull<<6, invalidCaller=1ull<<7,
    badFrontbuffer=1ull<<8, invalidOrder=1ull<<9, missingPresent=1ull<<10, counterOverflow=1ull<<11,
    postSealWork=1ull<<12, bodyAborted=1ull<<13, noVdSwap=1ull<<14, multipleVdSwap=1ull<<15,
    invalidVdSwap=1ull<<16, missingTail=1ull<<17, unanchored=1ull<<18
};
constexpr uint64_t issueMask=(1ull<<19)-1;
struct Owner {
    uint64_t producerTid=0, context=0, base=0;
    uint32_t device=0;
    bool threadKnown() const noexcept { return producerTid && context && base; }
    bool known() const noexcept { return threadKnown() && device; }
};
bool sameThread(const Owner&,const Owner&) noexcept;
bool sameOwner(const Owner&,const Owner&) noexcept;
void observeSemanticIdentity(FrameLifecycleAccumulator&,uint64_t first,const LifecycleObservation&) noexcept;
struct Source {
    Owner owner;
    uint64_t intervalOccurrence=0, issues=0;
    Kind kind=Kind::unknown;
    bool deviceIndependent=false;
};
struct SourceSpec {
    const PPCContext* context=nullptr;
    const uint8_t* base=nullptr;
    uint32_t device=0;
    Kind kind=Kind::unknown;
};
class Accumulator;
struct Intent {
    Source source;
    uint64_t ordinal=0, generation=0;
    bool active=false, video=false;
    bool commandEmitted=false;
    const Accumulator* accumulator=nullptr;
};
struct Command {
    uint64_t intervalOccurrence=0, intentOrdinal=0, issues=0;
    uint32_t device=0;
    Kind kind=Kind::unknown;
};
struct Counts {
    uint64_t started=0, finished=0, accepted=0, safeEmpty=0, rejected=0, outcomeUnknown=0;
    uint64_t outstanding=0, commands=0, deviceful=0, deviceIndependent=0;
    uint64_t worldDraws=0, presentCommands=0;
    uint64_t unknown=0, mixed=0, late=0, videoStarted=0, videoFinished=0, videoOutstanding=0;
};
struct Terminal {
    Owner owner;
    uint64_t intervalOccurrence=0, swapOccurrence=0, caller=0, issues=0;
    uint32_t frontbuffer=0;
    uint64_t sourceEpoch=0, sourceFrameId=0; // Bound only at actual final queue publication.
};
struct Part {
    uint32_t version=0;
    uint64_t sourceEpoch=0, sourceFrameId=0, intervalOccurrence=0;
    Owner owner;
    Counts counts;
    uint64_t issues=0, terminalSwapOccurrence=0, swapCaller=0;
    uint32_t frontbuffer=0, partIndex=0, partCount=0;
    bool sealed=false;
    FrameLifecycle semanticSafety; // Separate first-intent accumulator; legacy LC is untouched.
    uint64_t semanticIdentityFirst=0, semanticIdentityLast=0;
    bool semanticIdentityExhausted=false;
    bool associationKnown() const noexcept;
    bool complete() const noexcept;
};
// Queue-owned scalar accumulator. The caller serializes with queueMutex.
class Accumulator {
    Part value_;
    uint64_t generation_=1, nextIntent_=0, carryIssues_=0, lifetimeOutstanding_=0;
    void merge(const Source&) noexcept;
public:
    bool started() const noexcept { return value_.version!=0; }
    void begin(uint64_t epoch,uint64_t frame) noexcept;
    void start(Intent&,const Source&,uint64_t epoch,uint64_t frame,bool video=false) noexcept;
    void finish(Intent&,FrameIntegrityOutcome) noexcept;
    Command command(Intent&,const Source& current) noexcept;
    Part part(uint32_t index,bool last,const Terminal&) noexcept;
    Part snapshot() const noexcept { return value_; }
    void invalidate(uint64_t issues) noexcept { value_.issues|=issues; }
    void reset() noexcept;
};
// Ordered, cumulative receipt; no source/proof/readiness predicate is changed.
class SourceReceipt {
    Part value_;
    uint32_t observedParts_=0;
    bool open_=false, valid_=false;
    FrameLifecycleReceipt semanticReceipt_;
public:
    void accept(const Part&,bool first,bool last,const FrameIntegrityPart&) noexcept;
    Part snapshot() const noexcept { return value_; }
    uint32_t observedParts() const noexcept { return observedParts_; }
};
struct BodyReceipt {
    uint32_t version=0;
    Terminal terminal;
    uint64_t issues=0, vdSwapCaller=0, rawReturnR3=0;
    uint32_t vdSwapCount=0, vdSwapDevice=0, vdSwapFrontbuffer=0;
    bool tailPublished=false, normalReturn=false, returnKnown=false;
    bool complete() const noexcept;
};
bool configure(bool enabled) noexcept; // Once before workers; false by default.
bool enabled() noexcept;
bool systemFenvEnabled() noexcept;
Source source(const PPCContext*,const uint8_t* base,uint32_t device,Kind) noexcept;
Terminal terminal() noexcept;
void noteTailPublication(const Part&) noexcept;
const BodyReceipt* takeBodyReceipt() noexcept; // Main only; immutable publication.
uint64_t droppedBodyReceipts() noexcept;
class SwapScope {
    bool active_=false;
public:
    SwapScope(const PPCContext&,const uint8_t* base,uint32_t device,uint32_t frontbuffer,uint64_t caller,bool collect=true) noexcept;
    ~SwapScope() noexcept;
    SwapScope(const SwapScope&)=delete;
    SwapScope& operator=(const SwapScope&)=delete;
    void tailPublished() noexcept;
    void returned(uint64_t rawR3) noexcept;
    // Publish the same immutable destructor receipt before a capture-close cut.
    BodyReceipt finishNormal(uint64_t rawR3,bool& published) noexcept;
};
void vdSwap(const PPCContext&,const uint8_t* base) noexcept;
} // namespace DarkRecomp::Native::RenderFrameWitness
