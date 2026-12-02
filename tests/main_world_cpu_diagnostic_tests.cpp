#include "runtime/native/main_world_cpu_diagnostic.h"
#include "renderer/metal/uniform_activity.h"
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <stdexcept>
#include <type_traits>

using namespace DarkRecomp::MetalWorldCpu;
namespace {
void require(bool value, const char *message) { if (!value) throw std::runtime_error(message); }
bool same(FpState a, FpState b) { return a.control == b.control && a.status == b.status; }
constexpr uint64_t seed = 0x64c0ffee7a3d192bULL;
constexpr uint64_t owner = 73;
struct Fake {
    enum Fault { none, failure, negative, badNsec, wideNsec, overflow, backwards, changeFp } fault = none;
    uint64_t tid = owner, cpuCalls = 0, wallCalls = 0, fpCalls = 0, errorCalls = 0, restoreCalls = 0;
    uint64_t idCalls = 0, uncaughtCalls = 0, cpuValue = 0, wallValue = 0;
    uint64_t faultAt = 0, wallFaultAt = 0, uncaughtFaultAt = 0;
    FpState state{0x400000, 0};
    int error = 41, idResult = 0;
    bool zero = false, refuseRestore = false, idChangesFp = false, uncaughtChangesFp = false;
    uint64_t calls() const { return cpuCalls + wallCalls + fpCalls + errorCalls + restoreCalls + idCalls + uncaughtCalls; }
    static uint64_t wall(void *p) noexcept {
        auto &f = *static_cast<Fake *>(p); ++f.wallCalls; f.wallValue += 10;
        return f.wallCalls == f.wallFaultAt ? 0 : f.wallValue;
    }
    static ClockRead cpu(void *p) noexcept {
        auto &f = *static_cast<Fake *>(p); ++f.cpuCalls; f.cpuValue += 100; f.error = 92;
        ClockRead r; r.result = 0; r.error = 92;
        const auto value = f.zero ? uint64_t{0} : f.cpuValue;
        r.seconds = int64_t(value / 1000000000); r.nanoseconds = int64_t(value % 1000000000);
        if (f.cpuCalls == f.faultAt) switch (f.fault) {
            case failure: r.result = -1; r.error = 22; break;
            case negative: r.seconds = -1; break;
            case badNsec: r.nanoseconds = 1000000000; break;
            case wideNsec: r.nanoseconds = (int64_t{1} << 32) + 17; break;
            case overflow: r.seconds = std::numeric_limits<int64_t>::max(); break;
            case backwards: r.seconds = 0; r.nanoseconds = 1; break;
            case changeFp: f.state.status ^= 0x10; break;
            case none: break;
        }
        return r;
    }
    static FpState fp(void *p) noexcept { auto &f = *static_cast<Fake *>(p); ++f.fpCalls; return f.state; }
    static void restore(void *p, FpState value) noexcept {
        auto &f = *static_cast<Fake *>(p); ++f.restoreCalls; if (!f.refuseRestore) f.state = value;
    }
    static int getError(void *p) noexcept { auto &f = *static_cast<Fake *>(p); ++f.errorCalls; return f.error; }
    static void setError(void *p, int value) noexcept {
        auto &f = *static_cast<Fake *>(p); ++f.errorCalls; f.error = value;
    }
    static uint64_t threadId(void *p, int &result) noexcept {
        auto &f = *static_cast<Fake *>(p); ++f.idCalls; result = f.idResult; f.error = 93;
        if (f.idChangesFp) f.state.status ^= 1;
        return f.tid;
    }
    static int uncaught(void *p) noexcept {
        auto &f = *static_cast<Fake *>(p); ++f.uncaughtCalls; f.error = 94;
        if (f.uncaughtChangesFp || f.uncaughtCalls == f.uncaughtFaultAt) f.state.status ^= 2;
        return std::uncaught_exceptions();
    }
    Detail::Backend backend() {
        ClockRead resolution; resolution.result = 0; // Successful raw zero is valid.
        return {this, wall, cpu, fp, restore, getError, setError, threadId, uncaught, resolution, 125, 3};
    }
};
Context validContext() { return {19, 19, 7, 0, 1, 23, sourceKnown | partFirst | partLast}; }
struct Scoped {
    Detail::Recorder &recorder;
    Detail::Token token;
    explicit Scoped(Detail::Recorder &r) : recorder(r) { recorder.enter(token); }
    ~Scoped() { recorder.leave(token); }
    void context(Context c = validContext()) { if (token.sample) recorder.context(token, c); }
    void mark(unsigned index) { if (token.sample) recorder.mark(token, index); }
    void activity(uint8_t known, uint8_t active) { if (token.sample) recorder.uniformActivity(token, known, active); }
    void begin(unsigned helper, uint64_t uploads, uint64_t skips) {
        if (token.sample) recorder.helperBegin(token, helper, uploads, skips);
    }
    void end(unsigned helper, uint64_t uploads, uint64_t skips) {
        if (token.sample) recorder.helperEnd(token, helper, uploads, skips);
    }
    bool returning(bool value) { return token.sample ? recorder.returning(token, value) : value; }
};
uint64_t nextRandom(uint64_t x) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; return x; }
template<class Body> void firstSample(Detail::Recorder &r, Body body) {
    for (unsigned i = 0; i < sampleStride; ++i) {
        Scoped scope(r);
        if (scope.token.sample) { body(scope); return; }
    }
    throw std::runtime_error("No selected body in first block");
}
const Publication *finishFailed(Detail::Recorder &r, Fake &f, bool requestOwnerStop = true) {
    // Ordinary errors retain the full cohort. These short raw-inspection
    // fixtures deliberately request the real sampled-owner stop instead, with
    // the original row untouched. No early-publication API/live-array reads.
    if (requestOwnerStop) f.tid = owner + 1;
    for (unsigned i = 0; i < 2 * sampleStride + 2; ++i) {
        Scoped scope(r); scope.context(); scope.returning(true);
        if (const auto *p = r.take()) return p;
    }
    throw std::runtime_error("Owner-stopped window did not seal at a following outer entry");
}

void conservedHelpers(const Publication &p) {
    uint64_t attempts[helperCount][activityClassCount]{}, completed[helperCount][activityClassCount]{};
    for (const auto &s : p.samples) {
        const auto flags = s.context.flags;
        const auto known = fieldMask(flags, knownShift), active = fieldMask(flags, activeShift);
        const auto attempted = fieldMask(flags, attemptedShift), done = fieldMask(flags, completedShift);
        require(!(active & ~known) && !(done & ~attempted), "Packed helper subset invariant failed");
        for (unsigned h = 0; h < helperCount; ++h) {
            const auto bit = 1u << h;
            const auto c = unsigned(!(known & bit) ? ActivityClass::unknown :
                                    (active & bit) ? ActivityClass::active : ActivityClass::inactive);
            attempts[h][c] += bool(attempted & bit); completed[h][c] += bool(done & bit);
        }
    }
    for (unsigned h = 0; h < helperCount; ++h) for (unsigned c = 0; c < activityClassCount; ++c) {
        const auto &cell = p.header.helperLedger[h][c];
        require(cell.attempts == attempts[h][c] && cell.completed == completed[h][c] &&
                cell.attempts >= cell.completed && cell.completed == cell.uploads + cell.skips + cell.otherDelta,
                "Selected helper/activity ledger does not conserve packed attempts/completions");
    }
    for (const auto &s : p.controls) require(s.context.flags == 0, "Controls borrowed selected helper activity");
}

void fixedPopulationAndImmutablePublication() {
    static_assert(outerCallLimit == 2097152 && sampleCapacity == 16384 && controlCapacity == 512);
    static_assert(sizeof(Sample) <= 480 && sizeof(Detail::Recorder) <= 8 * 1024 * 1024);
    Fake f; auto r = std::make_unique<Detail::Recorder>(f.backend(), owner, seed);
    require(r->canObserveUniformActivity(), "Configured-but-unarmed PSO activity capture was disabled");
    for (unsigned i = 0; i < 3; ++i) { Scoped scope(*r); }
    require(!r->take() && f.calls() == 0, "Unarmed recorder invoked optional APIs or published");
    r->arm();
    for (unsigned i = 3; i < sampleStride; ++i) { Scoped scope(*r); }
    require(f.calls() == 0, "Arming started before the next block boundary");
    uint64_t unsampledChecked = 0, uploads = 0, skips = 0;
    for (uint64_t i = 0; i < outerCallLimit; ++i) {
        const auto before = f.calls();
        bool selected = false;
        { Scoped scope(*r);
          if (scope.token.sample) {
              selected = true;
              scope.context(); f.cpuValue += 700; scope.mark(1);
              f.cpuValue += 1100; scope.mark(2); f.cpuValue += 3000;
              const auto category = (i / sampleStride) % 3;
              scope.activity(category == 2 ? 0 : 0x7f, category == 0 ? 0x7f : 0);
              // Preserve production's FS6-before-FS5 order and use real
              // monotonic fake counters, not an inferred cache-hit label.
              for (unsigned h : {0u, 1u, 2u, 3u, 4u, 6u, 5u}) {
                  scope.begin(h, uploads, skips);
                  if ((h + i / sampleStride) & 1) ++uploads; else ++skips;
                  scope.end(h, uploads, skips);
              }
              require(scope.returning((i & 1) != 0) == ((i & 1) != 0), "Body boolean changed");
          } else if (i) {
              require(f.calls() == before, "Unsampled entry invoked optional APIs");
          }
        }
        if (i && !selected) {
            require(f.calls() == before, "Unsampled exit invoked optional APIs");
            ++unsampledChecked;
        }
    }
    require(unsampledChecked > outerCallLimit / 2, "Unsampled path was not exercised");
    require(!r->take(), "Last body published without its following outer entry");
    const Publication *p;
    { Scoped following(*r); p = r->take(); }
    require(p && p->header.complete && p->header.flags == 0 &&
            p->header.expectedMainTid == owner && p->header.firstCallOrdinal == 128 &&
            p->header.followingCallOrdinal == outerCallLimit + 128 &&
            p->header.populationCalls == outerCallLimit && p->header.completedCalls == outerCallLimit &&
            p->samples.size() == sampleCapacity && p->controls.size() == controlCapacity &&
            (p->header.resolution.flags & known) && p->header.resolution.ns == 0,
            "Fixed population, explicit owner, following-entry seal, or valid zero resolution changed");
    uint64_t random = seed;
    HelperCounts expectedLedger[helperCount][activityClassCount]{};
    for (size_t i = 0; i < p->samples.size(); ++i) {
        random = nextRandom(random); const auto offset = random & 127; const auto &s = p->samples[i];
        require(s.callOrdinal == 128 + i * 128 + offset && s.blockOrdinal == i && s.chosenOffset == offset &&
                s.boundaryMask == 15 && s.flags == 0 && s.context.sourceFrameId == 19 &&
                s.context.sourceEpoch == 7 && s.context.meshIndex == 23 &&
                (s.context.flags & sourceIdentityMask) == validContext().flags &&
                fieldMask(s.context.flags, attemptedShift) == 0x7f &&
                fieldMask(s.context.flags, completedShift) == 0x7f &&
                fieldMask(s.context.flags, knownShift) == (i % 3 == 2 ? 0 : 0x7f) &&
                fieldMask(s.context.flags, activeShift) == (i % 3 == 0 ? 0x7f : 0) &&
                (s.context.flags & uint32_t{0x80000000}) != 0 &&
                s.outcome == ((offset & 1) ? Outcome::returnedTrue : Outcome::returnedFalse),
                "Seeded one-per-block identity, context, mask, or actual result changed");
        const auto &b = s.boundaries;
        require(b[1].cpu.ns - b[0].cpu.ns == 800 && b[2].cpu.ns - b[1].cpu.ns == 1200 &&
                b[3].cpu.ns - b[2].cpu.ns == 3100, "Four boundary deltas lost original-body work");
        for (unsigned h = 0; h < helperCount; ++h) {
            auto &cell = expectedLedger[h][i % 3]; ++cell.attempts; ++cell.completed;
            if ((h + i) & 1) ++cell.uploads; else ++cell.skips;
        }
    }
    conservedHelpers(*p);
    for (unsigned h = 0; h < helperCount; ++h) for (unsigned c = 0; c < activityClassCount; ++c) {
        const auto &actual = p->header.helperLedger[h][c], &expected = expectedLedger[h][c];
        require(actual.attempts == expected.attempts && actual.completed == expected.completed &&
                actual.uploads == expected.uploads && actual.skips == expected.skips && actual.otherDelta == 0,
                "Selected helper/class ledger disagreed with independent original counter actions");
    }
    require(p->header.helperIssueCount == 0 && p->header.firstHelperIssue.kind == HelperIssueKind::none,
            "Valid selected helper ledger invented a protocol issue");
    for (size_t i = 0; i < p->controls.size(); ++i) {
        const auto &c = p->controls[i]; const auto &s = p->samples[(i + 1) * 32 - 1];
        require(c.flags == emptyControl && c.boundaryMask == 15 && c.callOrdinal == s.callOrdinal &&
                c.boundaries[0].cpu.ns > s.boundaries[3].cpu.ns &&
                c.boundaries[3].cpu.ns - c.boundaries[0].cpu.ns == 300,
                "Empty four-boundary controls overlapped body work or lost every32 cadence");
    }
    std::array<unsigned char, sizeof(Header)> header{};
    std::memcpy(header.data(), &p->header, header.size());
    std::array<unsigned char, sizeof(Sample)> first{}, last{};
    std::memcpy(first.data(), &p->samples.front(), first.size());
    std::memcpy(last.data(), &p->samples.back(), last.size());
    const auto calls = f.calls();
    for (unsigned i = 0; i < 128; ++i) { Scoped scope(*r); scope.mark(1); scope.mark(2); }
    require(!r->take() && !r->canObserveUniformActivity() && f.calls() == calls && !std::memcmp(header.data(), &p->header, header.size()) &&
            !std::memcmp(first.data(), &p->samples.front(), first.size()) &&
            !std::memcmp(last.data(), &p->samples.back(), last.size()), "Sealed payload changed or was published twice");
    FILE *file = std::tmpfile(); require(file, "tmpfile failed");
    require(writePublication(file, *p), "Deferred immutable writer failed");
    std::rewind(file); char prefix[64]{}; const auto n = std::fread(prefix, 1, sizeof(prefix) - 1, file);
    require(n > 20 && std::strstr(prefix, "\"schema\":2") != nullptr, "Deferred writer omitted schema2");
    require(std::fseek(file, -2, SEEK_END) == 0 && std::fgetc(file) == '}' && std::fgetc(file) == '\n',
            "Publication was not a complete single document");
    std::fclose(file); require(!writePublication(nullptr, *p), "Null output stream accepted");
}

void masksCleanupAndUnwind() {
    for (unsigned phase = 0; phase < 3; ++phase) for (unsigned mode = 0; mode < 5; ++mode) {
        Fake f; auto r = std::make_unique<Detail::Recorder>(f.backend(), owner, seed); r->arm();
        bool threw = false;
        try { firstSample(*r, [&](Scoped &scope) {
            scope.context();
            struct Cleanup {
                Fake &f; bool throws;
                ~Cleanup() noexcept(false) {
                    f.cpuValue += 700; f.state = {0xabcdef, 0x9f}; f.error = 81;
                    if (throws) throw 17;
                }
            } cleanup{f, mode == 4};
            if (phase >= 1) scope.mark(1);
            if (phase >= 2) scope.mark(2);
            f.state = {0x123456, 4}; f.error = 77;
            if (mode == 2) throw 17;
            if (mode != 3) require(scope.returning(mode == 1 || mode == 4) == (mode == 1 || mode == 4), "Return value changed");
        }); } catch (int value) { threw = value == 17; }
        require(threw == (mode == 2 || mode == 4) && same(f.state, {0xabcdef, 0x9f}) && f.error == 81,
                "Scope swallowed exception or restored entry state over cleanup effects");
        const auto *p = finishFailed(*r, f); const auto &s = p->samples.front();
        const auto mask = phase == 0 ? 9 : phase == 1 ? 11 : 15;
        const auto outcome = (mode == 2 || mode == 4) ? Outcome::unwinding : mode == 3 ? Outcome::unmarked :
            mode == 1 ? Outcome::returnedTrue : Outcome::returnedFalse;
        require(s.boundaryMask == mask && s.outcome == outcome &&
                bool(s.flags & unmarkedReturn) == (mode == 3) &&
                same(s.boundaries[3].fpBefore, {0xabcdef, 0x9f}) &&
                (s.boundaries[3].cpu.flags & known), "Reached masks, outcome, or post-cleanup CPU3 changed");
        for (unsigned b = 1; b < 3; ++b) if (!(mask & (1 << b)))
            require(s.boundaries[b].cpu.result == -1 && s.boundaries[b].wallBefore == 0 &&
                    !(s.boundaries[b].cpu.flags & known), "Missing boundary was filled with a clock observation");
    }
}

void ordinaryErrorsRetainFullCohort() {
    Fake f; auto r = std::make_unique<Detail::Recorder>(f.backend(), owner, seed); r->arm();
    bool injected = false;
    for (uint64_t i = 0; i < outerCallLimit; ++i) {
        Scoped s(*r);
        if (!s.token.sample) continue;
        require(r->canObserveUniformActivity(), "Ordinary diagnostic errors disabled the remainder of the fixed cohort");
        if (!injected) {
            auto c = validContext(); ++c.sourceFrameId; s.context(c);
            f.fault = Fake::failure; f.faultAt = f.cpuCalls + 1;
            s.mark(1); s.mark(1); s.mark(2);
            injected = true; // Deliberately no return tag for this single body.
        } else { s.context(); s.mark(1); s.mark(2); s.returning(true); }
        require(!r->take(), "Ordinary errors prematurely published the live fixed cohort");
    }
    require(!r->take(), "Ordinary errors sealed before the following outer entry");
    { Scoped following(*r); }
    const auto *p = r->take();
    const uint64_t expected = clockInvalid | contextInvalid | boundaryOrder | unmarkedOutcome;
    require(injected && p && !p->header.complete && (p->header.flags & expected) == expected &&
            !(p->header.flags & (ownerMismatch | samplingMismatch)) &&
            p->header.populationCalls == outerCallLimit && p->header.completedCalls == outerCallLimit &&
            p->samples.size() == sampleCapacity && p->controls.size() == controlCapacity &&
            p->header.ownerCheckFailures == 0 && p->header.followingCallOrdinal == outerCallLimit,
            "Ordinary failures trimmed population, repaired flags, or changed the exact cohort");
    const auto &bad = p->samples.front();
    require(bad.boundaryMask == 15 && bad.context.sourceFrameId == 20 &&
            bad.outcome == Outcome::unmarked && bad.boundaries[1].cpu.result == -1 &&
            bad.boundaries[1].cpu.error == 22 &&
            (bad.flags & (invalidCpuDelta | duplicateBoundary | unmarkedReturn)) ==
                (invalidCpuDelta | duplicateBoundary | unmarkedReturn) &&
            p->samples.back().outcome == Outcome::returnedTrue,
            "Early error row was filtered/overwritten or prevented later original bodies");
}

void unfinishedWindowIsNotPublished() {
    Fake f; auto r = std::make_unique<Detail::Recorder>(f.backend(), owner, seed); r->arm();
    for (unsigned i = 0; i < 4 * sampleStride; ++i) {
        Scoped s(*r); s.context(); s.mark(1); s.mark(2); s.returning(true);
        require(!r->take(), "Partial live storage escaped through take");
    }
    require(!r->take(), "Early shutdown fabricated a completed window");
}

void successfulZeroAndRawFailures() {
    Fake zero; zero.zero = true;
    auto z = std::make_unique<Detail::Recorder>(zero.backend(), owner, seed); z->arm();
    for (uint64_t i = 0; i < outerCallLimit; ++i) {
        Scoped s(*z); s.context(); s.mark(1); s.mark(2); s.returning(true);
    }
    { Scoped following(*z); }
    const auto *zp = z->take(); require(zp && zp->header.complete && zp->header.flags == 0,
            "Successful zero CPU clocks were rejected");
    for (const auto &s : zp->samples) for (const auto &b : s.boundaries)
        require(b.cpu.ns == 0 && b.cpu.result == 0 && (b.cpu.flags & known), "Valid raw zero was lost");
    for (auto fault : {Fake::failure, Fake::negative, Fake::wideNsec, Fake::overflow, Fake::changeFp}) {
        Fake f; f.fault = fault; f.faultAt = 2; // Population entry is read1, sampled CPU0 is read2.
        auto r = std::make_unique<Detail::Recorder>(f.backend(), owner, seed); r->arm();
        const auto before = f.state;
        firstSample(*r, [&](Scoped &s) {
            require(same(f.state, before) && f.error == 41, "CPU0 changed the original entry state");
            s.context(); s.returning(true);
        });
        const auto *p = finishFailed(*r, f); const auto &b = p->samples.front().boundaries[0];
        require(!p->header.complete && (p->samples.front().boundaryMask & 9) == 9,
                "Failed CPU0 row or reached exit was discarded");
        if (fault == Fake::changeFp)
            require((b.cpu.flags & (fpChanged | fpRestored)) == (fpChanged | fpRestored), "CPU0 FP evidence lost");
        else require(!(b.cpu.flags & known) && (p->header.flags & clockInvalid), "CPU0 malformed clock became known");
    }
    for (auto fault : {Fake::failure, Fake::negative, Fake::badNsec, Fake::wideNsec, Fake::overflow, Fake::backwards}) {
        for (unsigned boundary = 1; boundary <= 3; ++boundary) {
            Fake f; auto r = std::make_unique<Detail::Recorder>(f.backend(), owner, seed); r->arm();
            firstSample(*r, [&](Scoped &s) {
                s.context(); if (boundary > 1) s.mark(1); if (boundary > 2) s.mark(2);
                f.fault = fault; f.faultAt = f.cpuCalls + 1;
                if (boundary < 3) s.mark(boundary);
                s.returning(true);
            });
            const auto *p = finishFailed(*r, f); const auto &s = p->samples.front();
            const auto &raw = s.boundaries[boundary].cpu;
            require(!p->header.complete && (p->header.flags & (fault == Fake::backwards ? cpuBackwards : clockInvalid)) &&
                    (s.flags & invalidCpuDelta), "Clock error/backward/overflow disappeared from failed window");
            if (fault == Fake::failure) require(raw.result == -1 && raw.error == 22 && !(raw.flags & known), "Raw errno lost");
            if (fault == Fake::negative) require(raw.seconds == -1 && !(raw.flags & known), "Negative raw clock clamped");
            if (fault == Fake::badNsec) require(raw.nanoseconds == 1000000000 && !(raw.flags & known), "Bad nsec normalized");
            if (fault == Fake::wideNsec) require(raw.nanoseconds == (int64_t{1} << 32) + 17 && !(raw.flags & known), "Wide nsec narrowed");
            if (fault == Fake::overflow) require(raw.seconds == std::numeric_limits<int64_t>::max() && !(raw.flags & known), "Overflow raw seconds lost");
            if (fault == Fake::backwards) require(raw.ns == 1 && (raw.flags & known), "Backward valid reading changed");
            require(f.error == 41, "Failed API changed caller errno");
        }
    }
    Fake f; auto r = std::make_unique<Detail::Recorder>(f.backend(), owner, seed); r->arm();
    firstSample(*r, [&](Scoped &s) { s.context(); f.wallFaultAt = f.wallCalls + 1; s.mark(1); s.returning(false); });
    const auto *p = finishFailed(*r, f);
    require((p->header.flags & wallBackwards) && (p->samples.front().flags & invalidWallDelta) &&
            p->samples.front().boundaries[1].wallBefore == 0, "Backward wall observation was repaired");
    for (unsigned boundary = 0; boundary < 4; ++boundary) {
        Fake f; auto r = std::make_unique<Detail::Recorder>(f.backend(), owner, seed); r->arm();
        unsigned selected = 0;
        for (unsigned i = 0; i < 32 * sampleStride; ++i) {
            Scoped s(*r);
            if (!s.token.sample) continue;
            s.context(); s.mark(1); s.mark(2); s.returning(true);
            if (++selected == 32) {
                f.fault = Fake::failure; f.faultAt = f.cpuCalls + 2 + boundary;
                break; // Destructor reads CPU3, then all four empty control points.
            }
        }
        require(selected == 32, "Every32 control fixture did not reach its selected body");
        const auto *p = finishFailed(*r, f);
        require(p->controls.size() == 1 && p->controls.front().boundaryMask == 15 &&
                p->controls.front().boundaries[boundary].cpu.result == -1 &&
                p->controls.front().boundaries[boundary].cpu.error == 22 &&
                (p->controls.front().flags & (emptyControl | invalidCpuDelta)) == (emptyControl | invalidCpuDelta) &&
                (p->header.flags & clockInvalid), "Malformed control clock was dropped or repaired");
    }
}

void sampledOwnerAndAuxiliaryGuards() {
    // These are sequential owner-check error witnesses under the main-only
    // contract, not tests or claims of foreign concurrent-caller safety.
    for (unsigned kind = 0; kind < 3; ++kind) {
        Fake f;
        if (kind == 0) f.tid = owner + 1;
        if (kind == 1) f.tid = 0;
        if (kind == 2) f.idResult = 22;
        auto r = std::make_unique<Detail::Recorder>(f.backend(), owner, seed); r->arm();
        firstSample(*r, [&](Scoped &s) { s.context(); s.mark(1); s.mark(2); s.returning(false); });
        require(!r->canObserveUniformActivity(), "Failed owner check still allowed new cold-PSO observations");
        const auto calls = f.calls(); const auto *p = finishFailed(*r, f, false);
        require(!p->header.complete && (p->header.flags & ownerMismatch) &&
                p->header.ownerCheckFailures == 1 && p->header.sampledOwnerChecks == 1 &&
                p->header.lastObservedTid == f.tid && p->header.lastThreadIdResult == f.idResult &&
                p->samples.size() == 1 && p->samples.front().boundaryMask == 0 &&
                (p->samples.front().flags & ownerCheckFailed) && f.calls() == calls && f.error == 41,
                "Failed sampled owner getter borrowed identity or continued optional clocks");
    }
    for (unsigned operation = 1; operation <= 3; ++operation) {
        Fake f; const auto initial = f.state;
        if (operation == 1) f.idChangesFp = true;
        else f.uncaughtFaultAt = operation - 1;
        auto r = std::make_unique<Detail::Recorder>(f.backend(), owner, seed); r->arm();
        firstSample(*r, [&](Scoped &s) { s.context(); s.returning(true); });
        require(same(f.state, initial) && f.error == 41, "Owner/uncaught getter changed original FP/errno");
        const auto *p = finishFailed(*r, f); const auto &issue = p->header.auxiliaryIssue;
        require(issue.present && issue.operation == int(operation) &&
                !same(issue.before, issue.after) && same(issue.before, issue.restored) &&
                (p->header.flags & floatingStateChanged), "First auxiliary FP issue was omitted or overwritten");
    }
    for (bool populationFailure : {false, true}) {
        Fake f; f.refuseRestore = true;
        if (populationFailure) { f.fault = Fake::changeFp; f.faultAt = 1; }
        else f.idChangesFp = true;
        auto r = std::make_unique<Detail::Recorder>(f.backend(), owner, seed); r->arm();
        if (populationFailure) { Scoped s(*r); }
        else firstSample(*r, [&](Scoped &s) { s.context(); s.mark(1); s.returning(false); });
        require(!r->canObserveUniformActivity(), "Failed FP restoration still allowed new cold-PSO observations");
        const auto calls = f.calls(); const auto *p = finishFailed(*r, f);
        require((p->header.flags & floatingRestoreFailed) && !p->header.complete &&
                p->header.populationEntryPresent && !p->header.followingEntryPresent &&
                f.cpuCalls == 1 && f.calls() == calls,
                "Failed restoration allowed later diagnostic callbacks or fabricated following clocks");
        if (populationFailure) require(f.idCalls == 0 && f.uncaughtCalls == 0,
                "Population-boundary restoration failure continued into sampled getters");
    }
}

void boundaryStateAndContextFailures() {
    for (unsigned round = 0; round < 4; ++round) for (uint64_t sticky : {uint64_t{0}, uint64_t{0x9f}})
        for (unsigned boundary = 1; boundary <= 3; ++boundary) {
            Fake f; f.state = {uint64_t(round) << 22, sticky};
            auto r = std::make_unique<Detail::Recorder>(f.backend(), owner, seed); r->arm();
            firstSample(*r, [&](Scoped &s) {
                s.context(); if (boundary > 1) s.mark(1); if (boundary > 2) s.mark(2);
                f.state = {0x3000000 + round, sticky ^ 4}; f.error = 77;
                f.fault = Fake::changeFp; f.faultAt = f.cpuCalls + 1;
                if (boundary < 3) s.mark(boundary); s.returning(true);
            });
            require(same(f.state, {0x3000000 + round, sticky ^ 4}) && f.error == 77,
                    "Boundary guard erased real body FP/errno changes");
            const auto *p = finishFailed(*r, f); const auto &b = p->samples.front().boundaries[boundary];
            require((p->header.flags & floatingStateChanged) &&
                    (b.cpu.flags & (fpChanged | fpRestored)) == (fpChanged | fpRestored) &&
                    !same(b.fpBefore, b.fpAfter) && same(b.fpBefore, b.fpAfterRestore),
                    "Observed FP mutation/restoration evidence lost");
        }
    for (unsigned kind = 0; kind < 8; ++kind) {
        Fake f; auto r = std::make_unique<Detail::Recorder>(f.backend(), owner, seed); r->arm();
        firstSample(*r, [&](Scoped &s) {
            auto c = validContext();
            if (kind == 1) c.flags &= ~sourceKnown;
            if (kind == 2) ++c.sourceFrameId;
            if (kind == 3) c.flags |= meshIndexOverflow;
            if (kind == 4) c.sourceEpoch = 0;
            if (kind == 5) c.flags |= 0x80000000u;
            if (kind == 6) { c.partIndex = 511; c.partCount = 0; c.flags &= ~partLast; }
            if (kind == 7) c.partIndex = c.partCount;
            if (kind) s.context(c);
            s.returning(false);
        });
        const auto *p = finishFailed(*r, f);
        require(bool(p->header.flags & contextInvalid) == ((kind >= 2 && kind <= 5) || kind == 7) && !p->header.complete,
                "Unknown context was fabricated or known mismatch/overflow was accepted");
        if (kind == 2) require(p->samples.front().context.sourceFrameId == 20, "Context mismatch was relabeled");
        if (kind == 0) require(p->samples.front().context.sourceFrameId == 0 &&
                p->samples.front().context.flags == 0, "Absent context was filled from unrelated state");
        if (kind == 1) require(!(p->samples.front().context.flags & sourceKnown), "Unknown source became known");
        if (kind == 6) require(p->samples.front().context.partIndex == 511 &&
                p->samples.front().context.partCount == 0, "Open partial identity was relabeled as a sealed part count");
    }
    for (unsigned kind = 0; kind < 4; ++kind) {
        Fake f; auto r = std::make_unique<Detail::Recorder>(f.backend(), owner, seed); r->arm();
        firstSample(*r, [&](Scoped &s) {
            s.context();
            if (kind == 0) { s.mark(2); s.mark(1); }
            if (kind == 1) { s.mark(1); s.mark(1); }
            if (kind == 2) { Scoped nested(*r); }
            if (kind == 3) { f.refuseRestore = true; f.fault = Fake::changeFp; f.faultAt = f.cpuCalls + 1; s.mark(1); }
            s.returning(true);
        });
        const auto *p = finishFailed(*r, f);
        const auto reason = kind < 2 ? boundaryOrder : kind == 2 ? unexpectedNesting : floatingRestoreFailed;
        require((p->header.flags & reason) && !p->header.complete, "Invalid ordering/nesting/restore became complete");
    }
}

void portableUniformActivity() {
    namespace U = DarkRecomp::MetalUniformActivity;
    static_assert(std::is_same_v<decltype(Context{}.flags), uint32_t>);
    static_assert(completedShift == 25 && (uint32_t{1} << (completedShift + fragmentLodBias)) == 0x80000000u);
    static_assert(helperBytes == std::array<uint32_t, 7>{112, 256, 16, 16, 16, 16, 64});
    const auto check = [](const U::Builder &b, unsigned known, unsigned active) {
        const auto v = b.finish(); require(v.known == known && v.active == active && !(v.active & ~v.known),
                                         "Portable uniform-activity decoder changed known/active semantics");
    };
    check(U::Builder(false, false), 0, 0); // Missing/nil stages are unknown, never known-empty.
    check(U::Builder(true, true), 0x7f, 0); // Complete empty arrays establish known inactivity.
    check(U::Builder(true, false), 1, 0); check(U::Builder(false, true), 0x7e, 0);
    U::Builder all(true, true);
    all.observe(U::Stage::vertex, 3, U::BindingKind::buffer, true);
    for (unsigned slot = 1; slot <= 6; ++slot) all.observe(U::Stage::fragment, slot, U::BindingKind::buffer, true);
    check(all, 0x7f, 0x7f);
    for (auto stage : {U::Stage::vertex, U::Stage::fragment}) {
        U::Builder namespaces(true, true);
        for (unsigned slot = 0; slot < 8; ++slot) {
            namespaces.observe(stage, slot, U::BindingKind::other, true);
            namespaces.observe(stage, slot, U::BindingKind::other, false);
        }
        namespaces.observe(stage, std::numeric_limits<uint64_t>::max(), U::BindingKind::buffer, true);
        check(namespaces, 0x7f, 0);
        const auto index = stage == U::Stage::vertex ? 3u : 6u;
        const auto bit = stage == U::Stage::vertex ? 1u : 64u;
        namespaces.observe(stage, index, U::BindingKind::buffer, true); check(namespaces, 0x7f, bit);
        namespaces.observe(stage, index, U::BindingKind::other, true); check(namespaces, 0x7f, bit);
        namespaces.observe(stage, index, U::BindingKind::buffer, true); check(namespaces, 0x7f ^ bit, 0);
        namespaces.observe(stage, index, U::BindingKind::buffer, false); check(namespaces, 0x7f ^ bit, 0);
        U::Builder unexpected(true, true);
        unexpected.observe(stage, index, U::BindingKind::buffer, true);
        unexpected.observe(stage, 99, U::BindingKind::unknown, false);
        check(unexpected, stage == U::Stage::vertex ? 0x7e : 1, 0);
    }
    U::Builder unknown(false, false);
    unknown.observe(U::Stage::vertex, 3, U::BindingKind::buffer, true); check(unknown, 0, 0);
    all.observe(static_cast<U::Stage>(255), 3, U::BindingKind::buffer, true); check(all, 0, 0);
}

void helperOutcomesAndRawDeltas() {
    for (unsigned category = 0; category < activityClassCount; ++category) for (unsigned kind = 0; kind < 9; ++kind) {
        Fake f; auto r = std::make_unique<Detail::Recorder>(f.backend(), owner, seed); r->arm();
        uint64_t beforeU = 17, beforeS = 23, afterU = 17, afterS = 23;
        if (kind == 0) ++afterU;
        if (kind == 1) ++afterS;
        if (kind == 3) { ++afterU; ++afterS; }
        if (kind == 4) afterU += 2;
        if (kind == 5) --afterU;
        if (kind == 6) --afterS;
        if (kind == 7) { beforeU = std::numeric_limits<uint64_t>::max() - 1; afterU = beforeU + 1; }
        if (kind == 8) { beforeU = std::numeric_limits<uint64_t>::max(); afterU = 0; }
        firstSample(*r, [&](Scoped &s) {
            s.context(); s.mark(1); s.mark(2);
            s.activity(category == 2 ? 0 : 4, category == 0 ? 4 : 0);
            s.begin(fragmentAlpha, beforeU, beforeS); s.end(fragmentAlpha, afterU, afterS); s.returning(true);
        });
        const auto *p = finishFailed(*r, f); conservedHelpers(*p);
        const auto &cell = p->header.helperLedger[fragmentAlpha][category];
        const auto &issue = p->header.firstHelperIssue;
        const bool upload = kind == 0 || kind == 7, skip = kind == 1;
        require(cell.attempts == 1 && cell.completed == 1 && cell.uploads == unsigned(upload) &&
                cell.skips == unsigned(skip) && cell.otherDelta == unsigned(!upload && !skip),
                "Actual counter delta was mislabeled as upload/cache hit or lost its activity class");
        if (upload || skip) require(p->header.helperIssueCount == 0, "Exact monotonic single delta rejected");
        else require(p->header.helperIssueCount == 1 && (p->header.flags & helperCounterInvalid) &&
                issue.kind == ((kind == 5 || kind == 6 || kind == 8) ? HelperIssueKind::counterDecrease :
                               HelperIssueKind::unexpectedCounterDelta) &&
                issue.helper == fragmentAlpha && issue.beforeUploads == beforeU && issue.beforeSkips == beforeS &&
                issue.afterUploads == afterU && issue.afterSkips == afterS &&
                issue.counterBeforeKnown && issue.counterAfterKnown,
                "Counter decrease/unexpected delta was wrapped, hidden, or replaced by fabricated skip evidence");
    }
    for (bool throws : {false, true}) {
        Fake f; auto r = std::make_unique<Detail::Recorder>(f.backend(), owner, seed); r->arm();
        try { firstSample(*r, [&](Scoped &s) {
            s.context(); s.mark(1); s.mark(2); s.activity(64, 0);
            s.begin(fragmentLodBias, 31, 37);
            if (throws) throw 17;
            s.returning(false);
        }); } catch (int value) { require(throws && value == 17, "Helper exception changed"); }
        const auto *p = finishFailed(*r, f); conservedHelpers(*p);
        const auto &row = p->samples.front(); const auto &cell = p->header.helperLedger[fragmentLodBias][1];
        require(fieldMask(row.context.flags, attemptedShift) == 64 && fieldMask(row.context.flags, completedShift) == 0 &&
                cell.attempts == 1 && cell.completed == 0 && cell.uploads == 0 && cell.skips == 0 && cell.otherDelta == 0 &&
                row.outcome == (throws ? Outcome::unwinding : Outcome::returnedFalse),
                "Incomplete/throwing helper was silently completed or counted as cache hit");
        require(throws ? p->header.helperIssueCount == 0 :
                (p->header.helperIssueCount == 1 && p->header.firstHelperIssue.kind == HelperIssueKind::incompleteNormalReturn),
                "Normal pending helper or original unwind was misclassified");
        if (!throws) require(p->header.firstHelperIssue.beforeUploads == 31 &&
                p->header.firstHelperIssue.beforeSkips == 37 && p->header.firstHelperIssue.counterBeforeKnown &&
                !p->header.firstHelperIssue.counterAfterKnown,
                "Pending helper fabricated post-call counters or lost its actual pre-call snapshot");
    }
}

void helperProtocolAndSourceImmutability() {
    for (unsigned kind = 0; kind < 10; ++kind) {
        Fake f; auto r = std::make_unique<Detail::Recorder>(f.backend(), owner, seed); r->arm();
        firstSample(*r, [&](Scoped &s) {
            s.context(); s.mark(1); s.mark(2);
            if (kind == 0) { s.activity(1, 3); s.activity(0, 0); }
            else if (kind == 1) s.activity(128, 128);
            else {
                s.activity(0x7f, 64);
                if (kind == 2) {
                    s.begin(fragmentLodBias, 1, 2); s.end(fragmentLodBias, 2, 2);
                    auto changed = validContext(); changed.localFrameId = changed.sourceFrameId = 999;
                    changed.sourceEpoch = 888; changed.meshIndex = 777; changed.flags = sourceKnown;
                    s.context(changed);
                } else if (kind == 3) { s.begin(0, 1, 2); s.activity(0, 0); s.end(0, 2, 2); }
                else if (kind == 4) { s.begin(0, 1, 2); s.begin(1, 3, 4); s.end(0, 2, 2); }
                else if (kind == 5) { s.begin(0, 1, 2); s.end(1, 2, 2); }
                else if (kind == 6) s.end(6, 1, 2);
                else if (kind == 7) { s.begin(0, 1, 2); s.end(0, 2, 2); s.begin(0, 2, 2); }
                else if (kind == 8) s.begin(helperCount, 1, 2);
                else if (kind == 9) s.end(std::numeric_limits<unsigned>::max(), 1, 2);
            }
            s.returning(true);
        });
        const auto *p = finishFailed(*r, f); conservedHelpers(*p);
        const auto &row = p->samples.front(); const auto &issue = p->header.firstHelperIssue;
        const HelperIssueKind expected[] = {HelperIssueKind::activeNotKnown, HelperIssueKind::invalidActivityMask,
            HelperIssueKind::sourceContextRepeated, HelperIssueKind::activityAfterAttempt,
            HelperIssueKind::helperAlreadyPending, HelperIssueKind::helperMismatch,
            HelperIssueKind::helperNotPending, HelperIssueKind::helperRepeated,
            HelperIssueKind::invalidHelper, HelperIssueKind::invalidHelper};
        require(p->header.helperIssueCount > 0 && issue.kind == expected[kind] &&
                (row.context.flags & sourceIdentityMask) == validContext().flags &&
                row.context.localFrameId == 19 && row.context.sourceFrameId == 19 && row.context.sourceEpoch == 7 &&
                row.context.meshIndex == 23, "Helper protocol overwrote packet source identity or first issue");
        if (kind == 0) require(issue.observedKnown == 1 && issue.observedActive == 3 &&
                fieldMask(row.context.flags, knownShift) == 1 && fieldMask(row.context.flags, activeShift) == 1 &&
                p->header.helperIssueCount >= 2, "Invalid active/known masks were repaired without raw first evidence");
        if (kind == 1) require(issue.observedKnown == 128 && issue.observedActive == 128,
                "Out-of-seven-bit activity values were truncated before recording");
        if (kind == 2) require((row.context.flags & 0x80000000u) &&
                fieldMask(row.context.flags, attemptedShift) == 64 && fieldMask(row.context.flags, completedShift) == 64 &&
                issue.sourceContext.sourceFrameId == 999 && issue.sourceContext.sourceEpoch == 888,
                "Repeated context erased helper bit31 or lost rejected original source fields");
        if (kind == 4 || kind == 5) require(issue.pendingHelper == 0, "Wrong-helper issue lost the actual pending owner");
    }
}
}

int main() {
    try {
        require(configure(false, seed), "Default-OFF configure failed");
        require(!isConfigured(), "Default-OFF advertised configured pipeline diagnostics");
        require(!canObserveUniformActivity(), "Default-OFF allowed cold-PSO observations");
        arm(); {
            Scope outer; Scope nested; require(!outer.selected() && !nested.selected(), "OFF selected work");
            outer.context(validContext()); outer.uniformActivity(0x7f, 0x7f);
            outer.helperBegin(fragmentLodBias, 0, 0); outer.helperEnd(fragmentLodBias, 1, 0);
            require(outer.returning(true) && !nested.returning(false), "OFF helper hooks changed body results");
        }
        require(!takePublication(), "OFF exposed a publication");
        fixedPopulationAndImmutablePublication(); masksCleanupAndUnwind(); ordinaryErrorsRetainFullCohort();
        unfinishedWindowIsNotPublished(); successfulZeroAndRawFailures();
        sampledOwnerAndAuxiliaryGuards(); boundaryStateAndContextFailures();
        portableUniformActivity(); helperOutcomesAndRawDeltas(); helperProtocolAndSourceImmutability();
        std::puts("Main-world CPU diagnostic contracts passed"); return 0;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "Main-world CPU diagnostic failure: %s\n", e.what()); return 1;
    }
}
