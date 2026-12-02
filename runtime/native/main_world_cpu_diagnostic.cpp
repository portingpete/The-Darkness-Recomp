#include "main_world_cpu_diagnostic.h"
#include <cerrno>
#include <cinttypes>
#include <exception>
#include <limits>
#include <new>

#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
#include <mach/mach_time.h>
#include <pthread.h>
#include <time.h>
static_assert(int(CLOCK_THREAD_CPUTIME_ID) == 16);
#endif

namespace DarkRecomp::MetalWorldCpu {
namespace {
Detail::Recorder *configured = nullptr; // Set before workers; process-lived, main owner only.
bool configurationAttempted = false;
bool same(FpState a, FpState b) noexcept { return a.control == b.control && a.status == b.status; }
ClockRead normalize(ClockRead r) noexcept {
    r.flags &= ~known;
    r.ns = 0;
    constexpr uint64_t billion = 1000000000;
    if (!r.result && r.seconds >= 0 && r.nanoseconds >= 0 && r.nanoseconds < int64_t(billion) &&
        uint64_t(r.seconds) <= (std::numeric_limits<uint64_t>::max() - uint64_t(r.nanoseconds)) / billion) {
        r.ns = uint64_t(r.seconds) * billion + uint64_t(r.nanoseconds);
        r.flags |= known;
    }
    return r;
}
bool pairKnown(const Boundary &a, const Boundary &b) noexcept {
    return (a.cpu.flags & known) && (b.cpu.flags & known);
}
}

namespace Detail {
Recorder::Recorder(Backend backend, uint64_t tid, uint64_t seed) noexcept
    : backend_(backend), random_(seed) {
    header_.seed = seed;
    header_.expectedMainTid = tid;
    header_.resolution = normalize(backend.resolution);
    header_.wallNumer = backend.wallNumer;
    header_.wallDenom = backend.wallDenom;
    if (!tid || !seed || !backend.wall || !backend.cpu || !backend.fp || !backend.restoreFp ||
        !backend.getError || !backend.setError || !backend.threadId || !backend.uncaught ||
        !backend.wallNumer || !backend.wallDenom || !(header_.resolution.flags & known))
        header_.flags |= clockInvalid;
}

Boundary Recorder::boundary() noexcept {
    Boundary b;
    b.fpBefore = backend_.fp(backend_.context);
    const int savedError = backend_.getError(backend_.context);
    b.wallBefore = backend_.wall(backend_.context);
    b.cpu = normalize(backend_.cpu(backend_.context));
    b.wallAfter = backend_.wall(backend_.context);
    backend_.setError(backend_.context, savedError);
    // fpAfter includes errno restoration: no diagnostic callback is left
    // outside the final restoration of this immediate boundary's state.
    b.fpAfter = backend_.fp(backend_.context);
    backend_.restoreFp(backend_.context, b.fpBefore);
    b.fpAfterRestore = backend_.fp(backend_.context);
    if (!same(b.fpBefore, b.fpAfter)) {
        b.cpu.flags |= fpChanged;
        header_.flags |= floatingStateChanged;
        if (same(b.fpBefore, b.fpAfterRestore)) b.cpu.flags |= fpRestored;
    }
    if (!same(b.fpBefore, b.fpAfterRestore)) {
        b.cpu.flags |= fpRestoreFailed;
        header_.flags |= floatingRestoreFailed;
        closeRequested_ = true;
    }
    if (!(b.cpu.flags & known)) header_.flags |= clockInvalid;
    if (b.wallAfter < b.wallBefore) header_.flags |= wallBackwards;
    return b;
}

void Recorder::restoreAuxiliary(FpState before, int error, int operation) noexcept {
    backend_.setError(backend_.context, error);
    const auto after = backend_.fp(backend_.context);
    backend_.restoreFp(backend_.context, before);
    const auto restored = backend_.fp(backend_.context);
    if (!same(before, after) || !same(before, restored)) {
        if (!header_.auxiliaryIssue.present)
            header_.auxiliaryIssue = {before, after, restored, operation, true};
        if (!same(before, after)) header_.flags |= floatingStateChanged;
        if (!same(before, restored)) { header_.flags |= floatingRestoreFailed; closeRequested_ = true; }
    }
}

bool Recorder::checkOwner() noexcept {
    const auto before = backend_.fp(backend_.context);
    const int error = backend_.getError(backend_.context);
    int result = -1;
    const auto tid = backend_.threadId(backend_.context, result);
    restoreAuxiliary(before, error, 1);
    ++header_.sampledOwnerChecks;
    header_.lastObservedTid = tid;
    header_.lastThreadIdResult = result;
    if (result || !tid || tid != header_.expectedMainTid) {
        ++header_.ownerCheckFailures;
        header_.flags |= ownerMismatch;
        closeRequested_ = true;
        return false;
    }
    return true;
}

int Recorder::uncaught(int operation) noexcept {
    const auto before = backend_.fp(backend_.context);
    const int error = backend_.getError(backend_.context);
    const int value = backend_.uncaught(backend_.context);
    restoreAuxiliary(before, error, operation);
    return value;
}

void Recorder::enter(Token &token) noexcept {
    token = {};
    if (sealed_.load(std::memory_order_relaxed) || !backend_.wall || !backend_.cpu || !backend_.fp ||
        !backend_.restoreFp || !backend_.getError || !backend_.setError || !backend_.threadId || !backend_.uncaught)
        return;
    if (depth_ == std::numeric_limits<uint32_t>::max()) {
        header_.flags |= counterOverflow;
        closeRequested_ = true;
        return;
    }
    token.recorder = this;
    if (depth_++) {
        if (nested_ != std::numeric_limits<uint64_t>::max()) ++nested_;
        else { header_.flags |= counterOverflow; closeRequested_ = true; }
        header_.flags |= unexpectedNesting;
        return;
    }
    token.outer = true;
    const auto ordinal = outerOrdinal_;
    if (outerOrdinal_ != std::numeric_limits<uint64_t>::max()) ++outerOrdinal_;
    else { header_.flags |= counterOverflow; closeRequested_ = true; }
    if (started_ && (header_.populationCalls == outerCallLimit || closeRequested_)) {
        header_.followingCallOrdinal = ordinal;
        if (!(header_.flags & (ownerMismatch | floatingRestoreFailed))) {
            header_.followingEntry = boundary();
            header_.followingEntryPresent = true;
        }
        seal();
        return;
    }
    if (!started_) {
        if ((ordinal % sampleStride) || !armed_) return;
        started_ = true;
        header_.firstCallOrdinal = ordinal;
        nestedStart_ = nested_;
        header_.populationEntry = boundary();
        header_.populationEntryPresent = true;
        if (header_.flags & floatingRestoreFailed) return;
    }
    const auto index = header_.populationCalls++;
    token.population = true;
    const auto offset = uint16_t(index % sampleStride);
    if (!offset) {
        random_ ^= random_ << 13;
        random_ ^= random_ >> 7;
        random_ ^= random_ << 17;
        offset_ = uint16_t(random_ & (sampleStride - 1));
    }
    if (offset != offset_) return;
    if (header_.samples >= sampleCapacity) {
        header_.flags |= samplingMismatch;
        closeRequested_ = true;
        return;
    }
    auto &sample = samples_[header_.samples++];
    sample.callOrdinal = ordinal;
    sample.blockOrdinal = uint32_t(index / sampleStride);
    sample.chosenOffset = offset;
    token.sample = &sample;
    token.nestedAtEntry = nested_;
    if (!checkOwner()) { sample.flags |= ownerCheckFailed; return; }
    if (header_.flags & floatingRestoreFailed) return;
    token.uncaughtAtEntry = uncaught(2);
    if (header_.flags & floatingRestoreFailed) return;
    sample.boundaries[0] = boundary();
    sample.boundaryMask = 1;
}

void Recorder::context(Token &token, const Context &value) noexcept {
    if (!token.sample) return;
    if (token.contextCaptured) {
        HelperIssue problem;
        problem.kind = HelperIssueKind::sourceContextRepeated;
        problem.sourceContext = value;
        issue(token, problem);
        return;
    }
    token.contextCaptured = true;
    const auto helperFields = token.sample->context.flags & ~sourceIdentityMask;
    token.sample->context = value;
    token.sample->context.flags = helperFields | (value.flags & sourceIdentityMask);
    constexpr uint32_t allowed = sourceKnown | partFirst | partLast | meshIndexOverflow;
    if (value.flags & ~allowed) {
        HelperIssue problem;
        problem.kind = HelperIssueKind::sourceContextFlags;
        problem.sourceContext = value;
        issue(token, problem);
    }
    if ((value.flags & meshIndexOverflow) ||
        (value.partCount && value.partIndex >= value.partCount) ||
        ((value.flags & sourceKnown) && (!value.sourceEpoch || !value.sourceFrameId ||
                                        value.sourceFrameId != value.localFrameId))) {
        header_.flags |= contextInvalid;
    }
}

void Recorder::issue(Token &token, HelperIssue problem) noexcept {
    ++header_.helperIssueCount;
    problem.callOrdinal = token.sample ? token.sample->callOrdinal : 0;
    problem.pendingHelper = token.pendingHelper;
    if (header_.firstHelperIssue.kind == HelperIssueKind::none) header_.firstHelperIssue = problem;
    if (problem.kind == HelperIssueKind::sourceContextFlags || problem.kind == HelperIssueKind::sourceContextRepeated)
        header_.flags |= contextInvalid;
    else if (problem.kind == HelperIssueKind::counterDecrease || problem.kind == HelperIssueKind::unexpectedCounterDelta)
        header_.flags |= helperCounterInvalid;
    else header_.flags |= helperProtocol;
}

void Recorder::uniformActivity(Token &token, uint8_t knownMask, uint8_t activeMask) noexcept {
    if (!token.sample) return;
    HelperIssue problem;
    problem.observedKnown = knownMask;
    problem.observedActive = activeMask;
    if (fieldMask(token.sample->context.flags, attemptedShift)) {
        problem.kind = HelperIssueKind::activityAfterAttempt;
        issue(token, problem);
        return;
    }
    if (token.activityCaptured) {
        problem.kind = HelperIssueKind::activityRepeated;
        issue(token, problem);
        return;
    }
    token.activityCaptured = true;
    if ((knownMask | activeMask) & ~helperMask) {
        problem.kind = HelperIssueKind::invalidActivityMask;
        issue(token, problem);
    }
    const auto k = uint32_t(knownMask) & helperMask;
    const auto a = uint32_t(activeMask) & helperMask;
    if (a & ~k) {
        problem.kind = HelperIssueKind::activeNotKnown;
        issue(token, problem);
    }
    constexpr auto fields = (helperMask << knownShift) | (helperMask << activeShift);
    token.sample->context.flags = (token.sample->context.flags & ~fields) |
        (k << knownShift) | ((a & k) << activeShift);
}

void Recorder::helperBegin(Token &token, unsigned helper, uint64_t uploads, uint64_t skips) noexcept {
    if (!token.sample) return;
    HelperIssue problem;
    problem.helper = helper;
    if (helper >= helperCount) {
        problem.kind = HelperIssueKind::invalidHelper;
        issue(token, problem);
        return;
    }
    if (token.pendingHelper < helperCount) {
        problem.kind = HelperIssueKind::helperAlreadyPending;
        issue(token, problem);
        return;
    }
    const auto bit = uint32_t{1} << helper;
    if (fieldMask(token.sample->context.flags, attemptedShift) & bit) {
        problem.kind = HelperIssueKind::helperRepeated;
        issue(token, problem);
        return;
    }
    const auto flags = token.sample->context.flags;
    token.pendingActivity = !(fieldMask(flags, knownShift) & bit) ? ActivityClass::unknown :
        (fieldMask(flags, activeShift) & bit) ? ActivityClass::active : ActivityClass::inactive;
    token.pendingHelper = uint8_t(helper);
    token.beforeUploads = uploads;
    token.beforeSkips = skips;
    token.sample->context.flags |= bit << attemptedShift;
    ++header_.helperLedger[helper][unsigned(token.pendingActivity)].attempts;
}

void Recorder::helperEnd(Token &token, unsigned helper, uint64_t uploads, uint64_t skips) noexcept {
    if (!token.sample) return;
    HelperIssue problem;
    problem.helper = helper;
    if (helper >= helperCount) {
        problem.kind = HelperIssueKind::invalidHelper;
        issue(token, problem);
        return;
    }
    if (token.pendingHelper >= helperCount) {
        problem.kind = HelperIssueKind::helperNotPending;
        issue(token, problem);
        return;
    }
    if (token.pendingHelper != helper) {
        problem.kind = HelperIssueKind::helperMismatch;
        issue(token, problem);
        return;
    }
    auto &counts = header_.helperLedger[helper][unsigned(token.pendingActivity)];
    ++counts.completed;
    token.sample->context.flags |= uint32_t{1} << (completedShift + helper);
    problem.beforeUploads = token.beforeUploads;
    problem.beforeSkips = token.beforeSkips;
    problem.afterUploads = uploads;
    problem.afterSkips = skips;
    problem.counterBeforeKnown = problem.counterAfterKnown = true;
    if (uploads < token.beforeUploads || skips < token.beforeSkips) {
        ++counts.otherDelta;
        problem.kind = HelperIssueKind::counterDecrease;
        issue(token, problem);
    } else {
        const auto up = uploads - token.beforeUploads, skip = skips - token.beforeSkips;
        if (up == 1 && skip == 0) ++counts.uploads;
        else if (up == 0 && skip == 1) ++counts.skips;
        else {
            ++counts.otherDelta;
            problem.kind = HelperIssueKind::unexpectedCounterDelta;
            issue(token, problem);
        }
    }
    token.pendingHelper = helperCount;
}

void Recorder::mark(Token &token, unsigned index) noexcept {
    if (!token.sample || (token.sample->flags & ownerCheckFailed) ||
        (header_.flags & floatingRestoreFailed)) return;
    auto &sample = *token.sample;
    if (index != 1 && index != 2) { header_.flags |= boundaryOrder; return; }
    const auto bit = uint8_t(1u << index);
    if (sample.boundaryMask & bit) {
        sample.flags |= duplicateBoundary;
        header_.flags |= boundaryOrder;
        return; // Preserve the first actual reading; no overwrite.
    }
    if (sample.boundaryMask != (index == 1 ? 1 : 3)) {
        header_.flags |= boundaryOrder;
    }
    sample.boundaries[index] = boundary();
    sample.boundaryMask |= bit;
}

bool Recorder::returning(Token &token, bool value) noexcept {
    if (token.sample) {
        if (token.sample->outcome != Outcome::unmarked) {
            header_.flags |= boundaryOrder;
        }
        token.sample->outcome = value ? Outcome::returnedTrue : Outcome::returnedFalse;
    }
    return value;
}

void Recorder::validate(Sample &sample) noexcept {
    const Boundary *previous = nullptr;
    for (unsigned i = 0; i < 4; ++i) {
        if (!(sample.boundaryMask & (1u << i))) continue;
        const auto &b = sample.boundaries[i];
        if (!(b.cpu.flags & known)) { sample.flags |= invalidCpuDelta; header_.flags |= clockInvalid; }
        if (b.wallAfter < b.wallBefore || (previous && b.wallBefore < previous->wallAfter)) {
            sample.flags |= invalidWallDelta;
            header_.flags |= wallBackwards;
        }
        if (previous && pairKnown(*previous, b) && b.cpu.ns < previous->cpu.ns) {
            sample.flags |= invalidCpuDelta;
            header_.flags |= cpuBackwards;
        }
        previous = &b;
    }
    if (!(sample.flags & ownerCheckFailed) && sample.boundaryMask != 9 &&
        sample.boundaryMask != 11 && sample.boundaryMask != 15)
        header_.flags |= boundaryOrder;
    const auto flags = sample.context.flags;
    if ((fieldMask(flags, activeShift) & ~fieldMask(flags, knownShift)) ||
        (fieldMask(flags, completedShift) & ~fieldMask(flags, attemptedShift))) {
        Token token;
        token.sample = &sample;
        HelperIssue problem;
        problem.kind = HelperIssueKind::packedInvariant;
        problem.sourceContext = sample.context;
        issue(token, problem);
    }
}

void Recorder::leave(Token &token) noexcept {
    if (token.recorder != this) return;
    if (token.sample) {
        auto &sample = *token.sample;
        if (!(sample.flags & ownerCheckFailed)) {
            if (!(header_.flags & floatingRestoreFailed)) {
                sample.boundaries[3] = boundary();
                sample.boundaryMask |= 8;
                if (!(header_.flags & floatingRestoreFailed) && uncaught(3) > token.uncaughtAtEntry)
                    sample.outcome = Outcome::unwinding;
            }
            if (sample.outcome == Outcome::unmarked && !(header_.flags & floatingRestoreFailed)) {
                sample.flags |= unmarkedReturn;
                header_.flags |= unmarkedOutcome;
            }
            if (token.pendingHelper < helperCount &&
                (sample.outcome == Outcome::returnedFalse || sample.outcome == Outcome::returnedTrue)) {
                HelperIssue problem;
                problem.kind = HelperIssueKind::incompleteNormalReturn;
                problem.helper = token.pendingHelper;
                problem.beforeUploads = token.beforeUploads;
                problem.beforeSkips = token.beforeSkips;
                problem.counterBeforeKnown = true;
                issue(token, problem);
            }
            const auto nested = nested_ - token.nestedAtEntry;
            if (nested > std::numeric_limits<uint32_t>::max()) {
                sample.nestedCalls = std::numeric_limits<uint32_t>::max();
                header_.flags |= counterOverflow;
            } else sample.nestedCalls = uint32_t(nested);
            validate(sample);
            if (!closeRequested_ && !(header_.samples % 32)) {
                if (header_.controls >= controlCapacity) header_.flags |= samplingMismatch;
                else {
                    auto &control = controls_[header_.controls++];
                    control.callOrdinal = sample.callOrdinal;
                    control.blockOrdinal = sample.blockOrdinal;
                    control.chosenOffset = sample.chosenOffset;
                    control.flags = emptyControl;
                    for (unsigned i = 0; i < 4; ++i) {
                        if (header_.flags & floatingRestoreFailed) break;
                        control.boundaries[i] = boundary();
                        control.boundaryMask |= uint8_t(1u << i);
                    }
                    validate(control);
                }
            }
        }
    }
    if (token.population) ++header_.completedCalls;
    if (depth_) --depth_;
    token = {};
}

void Recorder::seal() noexcept {
    header_.nestedCalls = nested_ - nestedStart_;
    if (header_.populationEntryPresent && header_.followingEntryPresent) {
        Sample whole;
        whole.boundaries[0] = header_.populationEntry;
        whole.boundaries[3] = header_.followingEntry;
        whole.boundaryMask = 9;
        validate(whole);
    }
    if (header_.populationCalls != outerCallLimit || header_.completedCalls != outerCallLimit ||
        header_.samples != sampleCapacity || header_.controls != controlCapacity ||
        header_.sampledOwnerChecks != sampleCapacity ||
        header_.followingCallOrdinal - header_.firstCallOrdinal != outerCallLimit)
        header_.flags |= samplingMismatch;
    std::array<std::array<HelperCounts, activityClassCount>, helperCount> expected{};
    for (uint32_t i = 0; i < header_.samples; ++i) {
        const auto flags = samples_[i].context.flags;
        const auto k = fieldMask(flags, knownShift), a = fieldMask(flags, activeShift);
        for (unsigned helper = 0; helper < helperCount; ++helper) {
            const auto bit = uint32_t{1} << helper;
            const auto activity = !(k & bit) ? ActivityClass::unknown :
                (a & bit) ? ActivityClass::active : ActivityClass::inactive;
            auto &cell = expected[helper][unsigned(activity)];
            cell.attempts += bool(fieldMask(flags, attemptedShift) & bit);
            cell.completed += bool(fieldMask(flags, completedShift) & bit);
        }
    }
    for (unsigned helper = 0; helper < helperCount; ++helper)
        for (unsigned activity = 0; activity < activityClassCount; ++activity) {
            const auto &observed = header_.helperLedger[helper][activity];
            const auto &wanted = expected[helper][activity];
            if (observed.attempts != wanted.attempts || observed.completed != wanted.completed ||
                observed.attempts < observed.completed ||
                observed.completed != observed.uploads + observed.skips + observed.otherDelta)
                header_.flags |= helperProtocol;
        }
    header_.complete = !header_.flags && header_.expectedMainTid &&
        header_.populationEntryPresent && header_.followingEntryPresent;
    publication_ = {header_, std::span<const Sample>(samples_.data(), header_.samples),
                    std::span<const Sample>(controls_.data(), header_.controls)};
    sealed_.store(true, std::memory_order_release);
}

const Publication *Recorder::take() noexcept {
    if (!sealed_.load(std::memory_order_acquire) || taken_) return nullptr;
    taken_ = true;
    return &publication_;
}

void enterConfigured(Token &token) noexcept {
    if (auto *recorder = configured) recorder->enter(token); // OFF before any optional call/TLS.
}
void leaveConfigured(Token &token) noexcept { if (token.recorder) token.recorder->leave(token); }
} // namespace Detail

namespace {
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
FpState nativeFp(void *) noexcept {
    FpState s;
    asm volatile("mrs %0, fpcr\n\tmrs %1, fpsr" : "=r"(s.control), "=r"(s.status) :: "memory");
    return s;
}
void nativeRestore(void *, FpState s) noexcept {
    asm volatile("msr fpcr, %0\n\tmsr fpsr, %1\n\tisb" :: "r"(s.control), "r"(s.status) : "memory");
}
struct NativeGuard {
    FpState before = nativeFp(nullptr);
    int error = errno;
    ~NativeGuard() { errno = error; nativeRestore(nullptr, before); }
};
uint64_t nativeWall(void *) noexcept { return mach_absolute_time(); }
ClockRead nativeCpu(void *) noexcept {
    timespec time{};
    errno = 0;
    ClockRead r;
    r.result = clock_gettime(CLOCK_THREAD_CPUTIME_ID, &time);
    r.error = errno;
    r.seconds = time.tv_sec;
    r.nanoseconds = time.tv_nsec;
    return r;
}
int nativeError(void *) noexcept { return errno; }
void nativeSetError(void *, int value) noexcept { errno = value; }
uint64_t nativeTid(void *, int &result) noexcept {
    uint64_t tid = 0;
    result = pthread_threadid_np(nullptr, &tid);
    return tid;
}
int nativeUncaught(void *) noexcept { return std::uncaught_exceptions(); }
#endif
}

bool configure(bool requested, uint64_t seed) noexcept {
    if (configurationAttempted) return false;
    configurationAttempted = true;
    if (!requested) return true;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    NativeGuard preserve;
    if (!seed || pthread_main_np() != 1) return false;
    int result = -1;
    const auto tid = nativeTid(nullptr, result);
    if (result || !tid) return false;
    timespec resolution{};
    errno = 0;
    ClockRead r;
    r.result = clock_getres(CLOCK_THREAD_CPUTIME_ID, &resolution);
    r.error = errno;
    r.seconds = resolution.tv_sec;
    r.nanoseconds = resolution.tv_nsec;
    r = normalize(r);
    mach_timebase_info_data_t timebase{};
    if (!(r.flags & known) || mach_timebase_info(&timebase) != KERN_SUCCESS ||
        !timebase.numer || !timebase.denom) return false;
    Detail::Backend b{nullptr, nativeWall, nativeCpu, nativeFp, nativeRestore, nativeError,
                      nativeSetError, nativeTid, nativeUncaught, r, timebase.numer, timebase.denom};
    configured = new (std::nothrow) Detail::Recorder(b, tid, seed);
    return configured != nullptr;
#else
    (void)seed;
    return false;
#endif
}
void arm() noexcept { if (configured) configured->arm(); }
bool isConfigured() noexcept { return configured != nullptr; }
bool canObserveUniformActivity() noexcept {
    return configured && configured->canObserveUniformActivity();
}
const Publication *takePublication() noexcept { return configured ? configured->take() : nullptr; }

namespace {
struct Writer {
    FILE *file;
    bool ok = true;
    template<class... Args> void put(const char *format, Args... args) noexcept {
        if (ok && std::fprintf(file, format, args...) < 0) ok = false;
    }
    void fp(FpState s) noexcept { put("[%" PRIu64 ",%" PRIu64 "]", s.control, s.status); }
    void clock(const ClockRead &r) noexcept {
        put("{\"seconds\":%" PRId64 ",\"nanoseconds\":%" PRId64 ",\"result\":%" PRId32
            ",\"error\":%" PRId32 ",\"flags\":%" PRIu32 ",\"ns\":%" PRIu64 "}",
            r.seconds, r.nanoseconds, r.result, r.error, r.flags, r.ns);
    }
    void boundary(const Boundary &b) noexcept {
        put("{\"wall_before\":%" PRIu64 ",\"wall_after\":%" PRIu64 ",\"cpu\":", b.wallBefore, b.wallAfter);
        clock(b.cpu);
        put(",\"fp_before\":"); fp(b.fpBefore);
        put(",\"fp_after\":"); fp(b.fpAfter);
        put(",\"fp_after_restore\":"); fp(b.fpAfterRestore); put("}");
    }
    void sample(const Sample &s) noexcept {
        put("{\"call_ordinal\":%" PRIu64 ",\"block_ordinal\":%" PRIu32 ",\"chosen_offset\":%" PRIu16
            ",\"boundary_mask\":%u,\"outcome\":%u,\"nested_calls\":%" PRIu32 ",\"flags\":%" PRIu32
            ",\"context\":{\"local_frame_id\":%" PRIu64 ",\"source_frame_id\":%" PRIu64
            ",\"source_epoch\":%" PRIu64 ",\"part_index\":%" PRIu32 ",\"part_count\":%" PRIu32
            ",\"mesh_index\":%" PRIu32 ",\"flags\":%" PRIu32 "},\"boundaries\":[",
            s.callOrdinal, s.blockOrdinal, s.chosenOffset, unsigned(s.boundaryMask), unsigned(s.outcome),
            s.nestedCalls, s.flags, s.context.localFrameId, s.context.sourceFrameId, s.context.sourceEpoch,
            s.context.partIndex, s.context.partCount, s.context.meshIndex, s.context.flags);
        for (unsigned i = 0; i < 4; ++i) { if (i) put(","); boundary(s.boundaries[i]); }
        put("]}");
    }
    void helperIssue(const HelperIssue &i) noexcept {
        put("{\"kind\":%" PRIu32 ",\"helper\":%" PRIu32 ",\"pending_helper\":%" PRIu32
            ",\"call_ordinal\":%" PRIu64 ",\"before_uploads\":%" PRIu64 ",\"before_skips\":%" PRIu64
            ",\"after_uploads\":%" PRIu64 ",\"after_skips\":%" PRIu64
            ",\"counter_before_known\":%s,\"counter_after_known\":%s,\"observed_known\":%" PRIu32
            ",\"observed_active\":%" PRIu32 ",\"source_context\":{\"local_frame_id\":%" PRIu64
            ",\"source_frame_id\":%" PRIu64 ",\"source_epoch\":%" PRIu64 ",\"part_index\":%" PRIu32
            ",\"part_count\":%" PRIu32 ",\"mesh_index\":%" PRIu32 ",\"flags\":%" PRIu32 "}}",
            uint32_t(i.kind), i.helper, i.pendingHelper, i.callOrdinal, i.beforeUploads, i.beforeSkips,
            i.afterUploads, i.afterSkips, i.counterBeforeKnown ? "true" : "false", i.counterAfterKnown ? "true" : "false",
            i.observedKnown, i.observedActive, i.sourceContext.localFrameId, i.sourceContext.sourceFrameId,
            i.sourceContext.sourceEpoch, i.sourceContext.partIndex, i.sourceContext.partCount,
            i.sourceContext.meshIndex, i.sourceContext.flags);
    }
    void helperLedger(const Header &h) noexcept {
        put("[");
        for (unsigned helper = 0; helper < helperCount; ++helper) {
            if (helper) put(",");
            put("[");
            for (unsigned activity = 0; activity < activityClassCount; ++activity) {
                if (activity) put(",");
                const auto &c = h.helperLedger[helper][activity];
                put("{\"attempts\":%" PRIu64 ",\"completed\":%" PRIu64 ",\"uploads\":%" PRIu64
                    ",\"skips\":%" PRIu64 ",\"other_delta\":%" PRIu64 "}",
                    c.attempts, c.completed, c.uploads, c.skips, c.otherDelta);
            }
            put("]");
        }
        put("]");
    }
};
}

bool writePublication(FILE *file, const Publication &p) noexcept {
    if (!file || p.samples.size() > sampleCapacity || p.controls.size() > controlCapacity ||
        p.header.samples != p.samples.size() || p.header.controls != p.controls.size()) return false;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    NativeGuard preserve;
#endif
    const auto &h = p.header;
    Writer w{file};
    w.put("{\"schema\":2,\"scope\":\"main-thread drawWorld inclusive CPU containers\","
          "\"diagnostic_only\":true,\"per_call_owner_check\":false,\"sampled_owner_check\":true,"
          "\"clock_domain\":\"mach_absolute_time\",\"clock_origin_aligned_to_steady_clock\":false,"
          "\"helper_skipping_certified\":false,\"helper_ledger_scope\":\"selected rows; upload/skip deltas only for completed helper calls; incomplete attempts unknown\","
          "\"activity_classes\":[\"active\",\"inactive\",\"unknown\"],"
          "\"context_packing\":{\"source_low_bits\":4,\"helper_width\":7,\"known_shift\":%u,"
          "\"active_shift\":%u,\"attempted_shift\":%u,\"completed_shift\":%u},\"helpers\":[",
          knownShift, activeShift, attemptedShift, completedShift);
    constexpr const char *names[helperCount] = {"clip", "scales", "alpha", "colorLookup", "bloom", "shadow", "lodBias"};
    for (unsigned helper = 0; helper < helperCount; ++helper) {
        if (helper) w.put(",");
        w.put("{\"bit\":%u,\"stage\":\"%s\",\"slot\":%u,\"name\":\"%s\",\"bytes\":%" PRIu32 "}",
              helper, helper == 0 ? "vertex" : "fragment", helper == 0 ? 3 : helper, names[helper], helperBytes[helper]);
    }
    w.put("],"
          "\"header\":{\"complete\":%s,\"seed\":%" PRIu64 ",\"expected_main_tid\":%" PRIu64
          ",\"flags\":%" PRIu64 ",\"first_call_ordinal\":%" PRIu64 ",\"following_call_ordinal\":%" PRIu64
          ",\"population_calls\":%" PRIu64 ",\"completed_calls\":%" PRIu64 ",\"nested_calls\":%" PRIu64
          ",\"sampled_owner_checks\":%" PRIu64 ",\"last_observed_tid\":%" PRIu64
          ",\"last_thread_id_result\":%" PRId32 ",\"owner_check_failures\":%" PRIu32
          ",\"samples\":%" PRIu32 ",\"controls\":%" PRIu32 ",\"clock_id\":%" PRIu32
          ",\"wall_numer\":%" PRIu32 ",\"wall_denom\":%" PRIu32
          ",\"sizeof_boundary\":%zu,\"sizeof_sample\":%zu,\"sizeof_recorder\":%zu,\"maximum_recorder_bytes\":%zu,"
          "\"population_entry_present\":%s,\"following_entry_present\":%s,\"resolution\":",
          h.complete ? "true" : "false", h.seed, h.expectedMainTid, h.flags, h.firstCallOrdinal,
          h.followingCallOrdinal, h.populationCalls, h.completedCalls, h.nestedCalls,
          h.sampledOwnerChecks, h.lastObservedTid, h.lastThreadIdResult, h.ownerCheckFailures,
          h.samples, h.controls, h.clockId, h.wallNumer, h.wallDenom, sizeof(Boundary), sizeof(Sample),
          sizeof(Detail::Recorder), maximumRecorderBytes, h.populationEntryPresent ? "true" : "false",
          h.followingEntryPresent ? "true" : "false");
    w.clock(h.resolution);
    w.put(",\"population_entry\":"); w.boundary(h.populationEntry);
    w.put(",\"following_entry\":"); w.boundary(h.followingEntry);
    w.put(",\"auxiliary_issue\":{\"present\":%s,\"operation\":%" PRId32 ",\"fp_before\":",
          h.auxiliaryIssue.present ? "true" : "false", h.auxiliaryIssue.operation);
    w.fp(h.auxiliaryIssue.before); w.put(",\"fp_after\":"); w.fp(h.auxiliaryIssue.after);
    w.put(",\"fp_after_restore\":"); w.fp(h.auxiliaryIssue.restored);
    w.put("},\"helper_issue_count\":%" PRIu64 ",\"first_helper_issue\":", h.helperIssueCount);
    w.helperIssue(h.firstHelperIssue);
    w.put(",\"helper_ledger\":"); w.helperLedger(h);
    w.put("},\"samples\":[");
    for (size_t i = 0; i < p.samples.size(); ++i) { if (i) w.put(","); w.sample(p.samples[i]); }
    w.put("],\"controls\":[");
    for (size_t i = 0; i < p.controls.size(); ++i) { if (i) w.put(","); w.sample(p.controls[i]); }
    w.put("]}\n");
    return w.ok && !std::ferror(file);
}
} // namespace DarkRecomp::MetalWorldCpu
