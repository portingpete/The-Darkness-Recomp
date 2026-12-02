#include "runtime/native/observer_cpu_diagnostic.h"
#include <atomic>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

using namespace DarkRecomp::Native::ObserverCpu;
namespace {
void require(bool value, const char *message) { if (!value) throw std::runtime_error(message); }
bool same(FpState a, FpState b) { return a.control == b.control && a.status == b.status; }
struct Fake {
    uint64_t tid = 73, cpuCalls = 0, wallCalls = 0, cpuValue = 0, wallValue = 0;
    uint64_t faultAt = 0, wallFaultAt = 0;
    enum Fault { none, failure, negative, badNsec, wideNsec, overflow, backwards, changeFp } fault = none;
    FpState state{0x400000, 0};
    int error = 41, idResult = 0;
    bool zero = false, refuseRestore = false, idChangesFp = false;
    static uint64_t wall(void *p) noexcept {
        auto &f = *static_cast<Fake *>(p); ++f.wallCalls; f.wallValue += 10;
        return f.wallCalls == f.wallFaultAt ? 0 : f.wallValue;
    }
    static ClockRead cpu(void *p) noexcept {
        auto &f = *static_cast<Fake *>(p); ++f.cpuCalls; f.cpuValue += 100; f.error = 92;
        ClockRead r; r.result = 0; r.error = 92; r.nanoseconds = f.zero ? 0 : int32_t(f.cpuValue);
        if (f.cpuCalls == f.faultAt) switch (f.fault) {
            case failure: r.result = -1; r.error = 22; break;
            case negative: r.seconds = -1; break;
            case badNsec: r.nanoseconds = 1000000000; break;
            case wideNsec: r.nanoseconds = (int64_t{1} << 32) + 17; break;
            case overflow: r.seconds = std::numeric_limits<int64_t>::max(); break;
            case backwards: r.nanoseconds = 1; break;
            case changeFp: f.state.status ^= 0x10; break;
            case none: break;
        }
        return r;
    }
    static FpState fp(void *p) noexcept { return static_cast<Fake *>(p)->state; }
    static void restore(void *p, FpState state) noexcept {
        auto &f = *static_cast<Fake *>(p); if (!f.refuseRestore) f.state = state;
    }
    static int getError(void *p) noexcept { return static_cast<Fake *>(p)->error; }
    static void setError(void *p, int error) noexcept { static_cast<Fake *>(p)->error = error; }
    static uint64_t threadId(void *p, int &result) noexcept {
        auto &f = *static_cast<Fake *>(p); f.error = 93; result = f.idResult;
        if (f.idChangesFp) f.state.status ^= 1;
        return f.tid;
    }
    Detail::Backend backend() {
        ClockRead resolution; resolution.result = 0; // Successful zero resolution is valid raw data.
        return {this, wall, cpu, fp, restore, getError, setError, threadId, resolution, 125, 3};
    }
};
struct Scoped {
    Detail::Recorder &recorder;
    Detail::Token token;
    Scoped(Detail::Recorder &r, Detail::LocalState &local) : recorder(r) { recorder.enter(local, token); }
    ~Scoped() { recorder.leave(token); }
};
constexpr uint64_t seed = 0x58c0ffee7a3d192bULL;
uint64_t nextRandom(uint64_t x) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; return x; }
const Publication *finishFault(Detail::Recorder &recorder, Detail::LocalState &local) {
    for (unsigned i = 0; i < 256; ++i) {
        { Scoped body(recorder, local); }
        if (const auto *p = recorder.take()) return p;
    }
    throw std::runtime_error("Failed window did not publish at a following safe outer boundary");
}

void completeSelectionAndPublication() {
    Fake f; auto recorder = std::make_unique<Detail::Recorder>(f.backend(), seed); Detail::LocalState local;
    for (unsigned i = 0; i < 3; ++i) { Scoped body(*recorder, local); }
    require(!recorder->take() && f.cpuCalls == 0 && f.wallCalls == 0,
            "Unarmed diagnostic read clocks or published mutable data");
    recorder->arm();
    for (unsigned i = 3; i < sampleStride; ++i) { Scoped body(*recorder, local); }
    require(f.cpuCalls == 0, "Arming started before the next block boundary");
    uint64_t nestedExpected = 0;
    for (uint64_t i = 0; i < outerCallLimit; ++i) {
        Scoped body(*recorder, local);
        if (i % 128 == 17) { Scoped nested(*recorder, local); ++nestedExpected; }
        if (body.token.sample) f.cpuValue += 700; // A deterministic original-body CPU change.
    }
    require(!recorder->take(), "Last body destructor published without the following outer boundary");
    const Publication *p;
    { Scoped following(*recorder, local); p = recorder->take();
      require(p && p->header.complete, "Complete fixed population did not publish immutably"); }
    require(p->header.ownerTid == 73 && p->header.firstCallOrdinal == 128 &&
            p->header.followingCallOrdinal == outerCallLimit + 128 &&
            p->header.populationCalls == outerCallLimit && p->header.completedCalls == outerCallLimit &&
            p->header.nestedCalls == nestedExpected && p->header.flags == 0 &&
            p->samples.size() == sampleCapacity && p->controls.size() == controlCapacity &&
            p->header.resolution.ns == 0 && (p->header.resolution.flags & known),
            "Owner/counts/block boundary, zero resolution, or nested population changed");
    uint64_t random = seed, nestedSamples = 0;
    for (size_t i = 0; i < p->samples.size(); ++i) {
        random = nextRandom(random); const auto offset = random & 127; const auto &s = p->samples[i];
        require(s.blockOrdinal == i && s.chosenOffset == offset &&
                s.callOrdinal == 128 + i * 128 + offset && s.flags == 0 &&
                (s.entry.cpu.flags & known) && s.exit.cpu.ns - s.entry.cpu.ns == 800 &&
                s.nestedCalls == (offset == 17 ? 1u : 0u),
                "One-per-block seed selection, body delta, or nested sample identity changed");
        nestedSamples += s.nestedCalls;
    }
    require(nestedSamples > 0, "Nested fixture did not exercise a selected outer body");
    for (size_t i = 0; i < p->controls.size(); ++i) {
        const auto &control = p->controls[i]; const auto &body = p->samples[(i + 1) * 32 - 1];
        require(control.flags == emptyControl && control.callOrdinal == body.callOrdinal &&
                control.entry.cpu.ns >= body.exit.cpu.ns && control.exit.cpu.ns - control.entry.cpu.ns == 100,
                "Empty controls overlap the body delta or are not every32 selected bodies");
    }
    std::array<unsigned char, sizeof(Header)> saved{};
    std::memcpy(saved.data(), &p->header, saved.size());
    for (unsigned i = 0; i < 100; ++i) { Scoped after(*recorder, local); }
    Detail::LocalState late; f.tid = 999; { Scoped other(*recorder, late); }
    require(!recorder->take() && !std::memcmp(&p->header, saved.data(), saved.size()),
            "Late owner/nonowner calls mutated the sealed one-shot publication");
    FILE *file = std::tmpfile(); require(file, "tmpfile failed for real writer contract");
    require(writePublication(file, *p), "Immutable raw publication writer failed");
    std::rewind(file); char prefix[32]{};
    require(std::fread(prefix, 1, 23, file) == 23 && std::strncmp(prefix, "[ObserverCPU] {\"schema\":1", 23) == 0,
            "Writer omitted its single deferred marker/schema");
    require(std::fseek(file, -2, SEEK_END) == 0 && std::fgetc(file) == '}' && std::fgetc(file) == '\n',
            "Raw publication was not a complete single JSON document");
    std::fclose(file);
    require(!writePublication(nullptr, *p), "Null stream was accepted");
}

void successfulZeroAndImmutableHandoff() {
    Fake f; f.zero = true;
    auto recorder = std::make_unique<Detail::Recorder>(f.backend(), seed); recorder->arm();
    std::atomic<bool> start{false}, handed{false};
    std::thread producer([&] {
        Detail::LocalState local;
        while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
        for (uint64_t i = 0; i <= outerCallLimit; ++i) { Scoped body(*recorder, local); }
        while (!handed.load(std::memory_order_acquire)) std::this_thread::yield();
        for (unsigned i = 0; i < 64; ++i) { Scoped body(*recorder, local); }
    });
    start.store(true, std::memory_order_release);
    const Publication *p = nullptr;
    while (!(p = recorder->take())) std::this_thread::yield();
    // Read only after the production release/acquire publication, never live cursors.
    const bool good = p->header.complete && p->header.samples == sampleCapacity &&
        p->samples.front().entry.cpu.ns == 0 && p->samples.back().exit.cpu.ns == 0 &&
        (p->samples.front().entry.cpu.flags & known) && p->samples.front().flags == 0;
    std::array<unsigned char, sizeof(Header)> saved{};
    std::memcpy(saved.data(), &p->header, saved.size());
    handed.store(true, std::memory_order_release); producer.join();
    require(good && !std::memcmp(&p->header, saved.data(), saved.size()) && !recorder->take(),
            "Successful raw zero or cross-thread immutable handoff changed");
}

void rawClockFailures() {
    for (auto fault : {Fake::failure, Fake::negative, Fake::badNsec, Fake::wideNsec, Fake::overflow, Fake::backwards}) {
        Fake f; f.fault = fault; f.faultAt = fault == Fake::backwards ? 3 : 2;
        auto recorder = std::make_unique<Detail::Recorder>(f.backend(), seed); Detail::LocalState local; recorder->arm();
        const auto *p = finishFault(*recorder, local);
        require(!p->header.complete && p->header.populationCalls < outerCallLimit && p->samples.size() == 1 &&
                (p->header.flags & (fault == Fake::backwards ? cpuBackwards : clockInvalid)) &&
                (p->samples[0].flags & invalidCpuDelta), "Clock error/backward/overflow was silently discarded or repaired");
        const auto &raw = fault == Fake::backwards ? p->samples[0].exit.cpu : p->samples[0].entry.cpu;
        if (fault == Fake::failure) require(raw.result == -1 && raw.error == 22 && !(raw.flags & known),
                "Raw API failure status/errno was lost");
        if (fault == Fake::negative) require(raw.seconds == -1 && !(raw.flags & known), "Negative timespec was clamped");
        if (fault == Fake::badNsec) require(raw.nanoseconds == 1000000000 && !(raw.flags & known), "Invalid timespec normalized");
        if (fault == Fake::wideNsec) require(raw.nanoseconds == (int64_t{1} << 32) + 17 && !(raw.flags & known),
                "Wide raw nanoseconds were narrowed into a valid value");
        if (fault == Fake::overflow) require(raw.seconds == std::numeric_limits<int64_t>::max() && !(raw.flags & known),
                "Overflowing raw seconds were lost");
        require(f.error == 41, "Failed CPU API changed observer caller errno");
    }
    Fake wall; wall.wallFaultAt = 5;
    auto recorder = std::make_unique<Detail::Recorder>(wall.backend(), seed); Detail::LocalState local; recorder->arm();
    const auto *p = finishFault(*recorder, local);
    require(!p->header.complete && (p->header.flags & wallBackwards) &&
            p->samples[0].exit.wallBefore == 0 && (p->samples[0].flags & invalidWallDelta),
            "Backward raw wall ticks were dropped or clamped");
}

void boundaryFpErrnoAndUnwind() {
    for (uint64_t round = 0; round < 4; ++round) for (uint64_t sticky : {uint64_t(0), uint64_t(0x9f)}) {
        for (uint64_t faultAt : {uint64_t(2), uint64_t(3)}) {
            Fake f; f.state = {round << 22, sticky}; const auto initial = f.state;
            f.fault = Fake::changeFp; f.faultAt = faultAt;
            auto recorder = std::make_unique<Detail::Recorder>(f.backend(), seed); Detail::LocalState local; recorder->arm();
            bool bodySeen = false;
            for (unsigned i = 0; i < sampleStride; ++i) {
                Scoped body(*recorder, local);
                if (!body.token.sample) continue;
                require(same(f.state, initial) && f.error == 41, "Entry instrumentation changed original FP/errno state");
                f.state = {0x3000000 + round, sticky ^ 4}; f.error = 77; bodySeen = true;
                break;
            }
            require(bodySeen && same(f.state, FpState{0x3000000 + round, sticky ^ 4}) && f.error == 77,
                    "Exit instrumentation restored entry state over legitimate original-body FP/errno changes");
            const auto *p = finishFault(*recorder, local);
            const auto &b = faultAt == 2 ? p->samples[0].entry : p->samples[0].exit;
            require(!p->header.complete && (p->header.flags & floatingStateChanged) &&
                    (b.cpu.flags & (fpChanged | fpRestored)) == (fpChanged | fpRestored) &&
                    !same(b.fpBefore, b.fpAfter) && same(b.fpBefore, b.fpAfterRestore),
                    "Boundary FP mismatch was not retained before restoration or became valid");
        }
    }
    Fake f; f.refuseRestore = true; f.fault = Fake::changeFp; f.faultAt = 2;
    auto recorder = std::make_unique<Detail::Recorder>(f.backend(), seed); Detail::LocalState local; recorder->arm();
    const auto *p = finishFault(*recorder, local);
    require(!p->header.complete && (p->header.flags & floatingRestoreFailed) &&
            (p->samples[0].entry.cpu.flags & fpRestoreFailed), "Failed FP restoration was falsely certified");

    Fake u; auto unwindRecorder = std::make_unique<Detail::Recorder>(u.backend(), seed); Detail::LocalState unwindLocal;
    unwindRecorder->arm(); bool threw = false;
    for (unsigned i = 0; i < sampleStride; ++i) {
        try { Scoped body(*unwindRecorder, unwindLocal); if (body.token.sample) throw 17; }
        catch (int) { threw = true; break; }
    }
    require(threw && unwindLocal.depth == 0, "Sampled exception failed to unwind nesting state");
    // Force a later explicit clock fault, so the preceding unwinding row can be inspected immutably.
    u.fault = Fake::failure; u.faultAt = u.cpuCalls + 1;
    const auto *up = finishFault(*unwindRecorder, unwindLocal);
    require((up->samples.front().flags & unwinding) && up->header.completedCalls == up->header.populationCalls,
            "Rejected/unwinding observer attempts were omitted or left outstanding");
}

void callerIdentityAndPartial() {
    Fake f; auto recorder = std::make_unique<Detail::Recorder>(f.backend(), seed); Detail::LocalState owner;
    { Scoped body(*recorder, owner); }
    // Distinct TLS registrations with the SAME OS TID must not take ownership.
    Detail::LocalState reusedTid; { Scoped other(*recorder, reusedTid); }
    require(owner.owner && !reusedTid.owner && f.error == 41, "OS TID reuse claimed a second owner or changed errno");
    for (uint64_t tid = 74; tid < 80; ++tid) { f.tid = tid; Detail::LocalState other; Scoped foreign(*recorder, other); }
    recorder->arm(); f.fault = Fake::failure; f.faultAt = 2;
    const auto *p = finishFault(*recorder, owner);
    require(!p->header.complete && (p->header.flags & foreignCaller) && p->header.foreignTidCount == 4 &&
            p->header.foreignTidOverflow == 3 && p->header.foreignTids[0] == 73,
            "Bounded foreign registration evidence or same-TID rejection was lost");
    Fake bad; bad.idResult = 5; bad.idChangesFp = true;
    auto badRecorder = std::make_unique<Detail::Recorder>(bad.backend(), seed); Detail::LocalState invalid;
    const auto before = bad.state; { Scoped body(*badRecorder, invalid); }
    require(!invalid.owner && same(before, bad.state) && bad.error == 41, "Registration failure changed caller FP/errno");
    bad.idResult = 0; bad.idChangesFp = false; Detail::LocalState valid; badRecorder->arm();
    bad.fault = Fake::failure; bad.faultAt = 2; const auto *bp = finishFault(*badRecorder, valid);
    require((bp->header.flags & registrationFailed) && (bp->header.flags & floatingStateChanged) && !bp->header.complete,
            "Failed registration evidence was omitted from the sealed result");
    Fake partial; auto partialRecorder = std::make_unique<Detail::Recorder>(partial.backend(), seed); Detail::LocalState l;
    partialRecorder->arm(); for (unsigned i = 0; i < 512; ++i) { Scoped body(*partialRecorder, l); }
    require(!partialRecorder->take(), "Early shutdown exposed mutable partial storage");
}
}

int main() {
    try {
        // Ordinary OFF path must be safe before/after arming, including recursive scopes.
        require(configure(false, seed), "Default-OFF configuration failed");
        arm(); { Scope a; Scope b; } require(!takePublication(), "OFF path allocated/published a recorder");
        completeSelectionAndPublication(); successfulZeroAndImmutableHandoff(); rawClockFailures();
        boundaryFpErrnoAndUnwind(); callerIdentityAndPartial();
        std::puts("Observer CPU diagnostic contracts passed"); return 0;
    } catch (const std::exception &e) { std::fprintf(stderr, "Observer CPU diagnostic failure: %s\n", e.what()); return 1; }
}
