#include "observer_cpu_diagnostic.h"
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

namespace DarkRecomp::Native::ObserverCpu {
namespace {
Detail::Recorder *configured = nullptr; // Set once, before guest threads; deliberately never deleted.
bool configurationAttempted = false;
bool same(FpState a, FpState b) noexcept { return a.control == b.control && a.status == b.status; }
ClockRead normalize(ClockRead r) noexcept {
    r.flags &= ~known;
    r.ns = 0;
    constexpr uint64_t billion = 1000000000;
    if (r.result == 0 && r.seconds >= 0 && r.nanoseconds >= 0 && r.nanoseconds < int64_t(billion) &&
        uint64_t(r.seconds) <= (std::numeric_limits<uint64_t>::max() - uint64_t(r.nanoseconds)) / billion) {
        r.ns = uint64_t(r.seconds) * billion + uint64_t(r.nanoseconds);
        r.flags |= known;
    }
    return r;
}
struct ErrorGuard {
    const Detail::Backend &b;
    int value;
    explicit ErrorGuard(const Detail::Backend &backend) noexcept : b(backend), value(b.getError(b.context)) {}
    ~ErrorGuard() { b.setError(b.context, value); }
};
struct RegistryGuard {
    std::atomic_flag &lock;
    explicit RegistryGuard(std::atomic_flag &l) noexcept : lock(l) {
        while (lock.test_and_set(std::memory_order_acquire)) {}
    }
    ~RegistryGuard() { lock.clear(std::memory_order_release); }
};
}

namespace Detail {
Recorder::Recorder(Backend backend, uint64_t seed) noexcept : backend_(backend), random_(seed) {
    header_.seed = seed;
    header_.resolution = normalize(backend.resolution);
    header_.wallNumer = backend.wallNumer;
    header_.wallDenom = backend.wallDenom;
    if (!seed || !backend.wall || !backend.cpu || !backend.fp || !backend.restoreFp ||
        !backend.getError || !backend.setError || !backend.threadId || !backend.wallNumer || !backend.wallDenom ||
        !(header_.resolution.flags & known)) header_.flags |= clockInvalid;
}

void Recorder::registerCaller(LocalState &local) noexcept {
    // The lock is used once per caller and once at seal, never by main/take().
    // Registry evidence is separate from the owner-written Header until seal.
    ErrorGuard error(backend_);
    RegistryGuard lock(registrationLock_);
    local.recorder = this;
    if (sealed_.load(std::memory_order_relaxed)) { local.finished = true; return; }
    const auto before = backend_.fp(backend_.context);
    int result = 0;
    const auto tid = backend_.threadId(backend_.context, result);
    const auto after = backend_.fp(backend_.context);
    if (!same(before, after)) {
        registrationFlags_ |= floatingStateChanged;
        backend_.restoreFp(backend_.context, before);
        if (!same(before, backend_.fp(backend_.context))) registrationFlags_ |= floatingRestoreFailed;
    }
    if (result || !tid) { registrationFlags_ |= registrationFailed; return; }
    if (!ownerTid_) {
        ownerTid_ = tid;
        local.owner = true; // Ownership belongs to this registration, not a reusable OS TID.
        return;
    }
    registrationFlags_ |= foreignCaller;
    for (uint32_t i = 0; i < foreignCount_; ++i) if (foreignTids_[i] == tid) return;
    if (foreignCount_ < foreignTids_.size()) foreignTids_[foreignCount_++] = tid;
    else if (foreignOverflow_ != std::numeric_limits<uint32_t>::max()) ++foreignOverflow_;
}

Boundary Recorder::boundary() noexcept {
    ErrorGuard error(backend_);
    Boundary b;
    b.fpBefore = backend_.fp(backend_.context);
    b.wallBefore = backend_.wall(backend_.context);
    b.cpu = normalize(backend_.cpu(backend_.context));
    b.wallAfter = backend_.wall(backend_.context);
    b.fpAfter = backend_.fp(backend_.context);
    b.fpAfterRestore = b.fpAfter;
    if (!same(b.fpBefore, b.fpAfter)) {
        b.cpu.flags |= fpChanged;
        header_.flags |= floatingStateChanged;
        backend_.restoreFp(backend_.context, b.fpBefore);
        b.fpAfterRestore = backend_.fp(backend_.context);
        if (same(b.fpBefore, b.fpAfterRestore)) b.cpu.flags |= fpRestored;
        else { b.cpu.flags |= fpRestoreFailed; header_.flags |= floatingRestoreFailed; }
    }
    if (!(b.cpu.flags & known)) header_.flags |= clockInvalid;
    if (b.wallAfter < b.wallBefore) header_.flags |= wallBackwards;
    if (header_.flags) closeRequested_ = true;
    return b;
}

bool Recorder::validPair(Sample &s) noexcept {
    if (!(s.entry.cpu.flags & known) || !(s.exit.cpu.flags & known)) {
        s.flags |= invalidCpuDelta; header_.flags |= clockInvalid;
    } else if (s.exit.cpu.ns < s.entry.cpu.ns) {
        s.flags |= invalidCpuDelta; header_.flags |= cpuBackwards;
    }
    if (s.entry.wallAfter < s.entry.wallBefore || s.exit.wallAfter < s.exit.wallBefore ||
        s.exit.wallBefore < s.entry.wallAfter) {
        s.flags |= invalidWallDelta; header_.flags |= wallBackwards;
    }
    if (header_.flags) closeRequested_ = true;
    return !(s.flags & (invalidCpuDelta | invalidWallDelta)) && !header_.flags;
}

void Recorder::enter(LocalState &local, Token &token) noexcept {
    token = {};
    // Invalid injected backends fail closed without dereferencing callbacks.
    if (!backend_.getError || !backend_.setError || !backend_.fp || !backend_.restoreFp ||
        !backend_.threadId || !backend_.cpu || !backend_.wall) return;
    if (!local.recorder) registerCaller(local);
    if (local.recorder != this || !local.owner || local.finished) return;
    if (local.depth == std::numeric_limits<uint32_t>::max()) {
        header_.flags |= counterOverflow; closeRequested_ = true; return;
    }
    token.recorder = this; token.local = &local;
    if (local.depth++) {
        if (local.nested != std::numeric_limits<uint64_t>::max()) ++local.nested;
        else { header_.flags |= counterOverflow; closeRequested_ = true; }
        return;
    }
    token.outer = true;
    const auto ordinal = local.outerOrdinal;
    if (local.outerOrdinal != std::numeric_limits<uint64_t>::max()) ++local.outerOrdinal;
    else { header_.flags |= counterOverflow; closeRequested_ = true; }
    if (started_ && (header_.populationCalls == outerCallLimit || closeRequested_)) {
        header_.followingCallOrdinal = ordinal;
        header_.followingEntry = boundary();
        seal(local);
        return;
    }
    if (!started_) {
        if ((ordinal % sampleStride) || !armed_.load(std::memory_order_acquire)) return;
        started_ = true;
        header_.ownerTid = ownerTid_;
        header_.firstCallOrdinal = ordinal;
        nestedStart_ = local.nested;
        header_.populationEntry = boundary();
    }
    const auto index = header_.populationCalls++;
    token.population = true;
    const auto offset = uint16_t(index % sampleStride);
    if (!offset) {
        // Xorshift64: one deterministic, recorded choice per complete block.
        random_ ^= random_ << 13; random_ ^= random_ >> 7; random_ ^= random_ << 17;
        offset_ = uint16_t(random_ & (sampleStride - 1));
    }
    if (offset != offset_) return;
    if (header_.samples >= sampleCapacity) {
        header_.flags |= samplingMismatch; closeRequested_ = true; return;
    }
    auto &s = samples_[header_.samples++];
    s.callOrdinal = ordinal; s.blockOrdinal = uint32_t(index / sampleStride); s.chosenOffset = offset;
    s.entry = boundary();
    token.sample = &s; token.nestedAtEntry = local.nested;
    { ErrorGuard error(backend_); token.uncaught = std::uncaught_exceptions(); }
}

void Recorder::leave(Token &token) noexcept {
    if (!token.recorder || !token.local) return;
    auto &local = *token.local;
    if (token.sample) {
        ErrorGuard error(backend_);
        auto &s = *token.sample;
        s.exit = boundary(); s.nestedCalls = local.nested - token.nestedAtEntry;
        if (std::uncaught_exceptions() > token.uncaught) s.flags |= unwinding;
        validPair(s);
        if (!closeRequested_ && !(header_.samples % 32)) {
            if (header_.controls == controlCapacity) {
                header_.flags |= samplingMismatch; closeRequested_ = true;
            } else {
                auto &control = controls_[header_.controls++];
                control.callOrdinal = s.callOrdinal; control.blockOrdinal = s.blockOrdinal;
                control.chosenOffset = s.chosenOffset; control.flags = emptyControl;
                control.entry = boundary(); control.exit = boundary(); validPair(control);
            }
        }
    }
    if (token.population) ++header_.completedCalls;
    if (local.depth) --local.depth;
    token = {};
}

void Recorder::seal(LocalState &local) noexcept {
    Sample whole;
    whole.entry = header_.populationEntry; whole.exit = header_.followingEntry; validPair(whole);
    header_.nestedCalls = local.nested - nestedStart_;
    RegistryGuard lock(registrationLock_);
    header_.flags |= registrationFlags_;
    header_.foreignTids = foreignTids_; header_.foreignTidCount = foreignCount_;
    header_.foreignTidOverflow = foreignOverflow_;
    if (header_.populationCalls != outerCallLimit || header_.completedCalls != outerCallLimit ||
        header_.samples != sampleCapacity || header_.controls != controlCapacity ||
        header_.followingCallOrdinal - header_.firstCallOrdinal != outerCallLimit)
        header_.flags |= samplingMismatch;
    header_.complete = !header_.flags && header_.ownerTid;
    publication_ = {header_, std::span<const Sample>(samples_.data(), header_.samples),
                   std::span<const Sample>(controls_.data(), header_.controls)};
    local.finished = true;
    sealed_.store(true, std::memory_order_release);
}

const Publication *Recorder::take() noexcept {
    if (!sealed_.load(std::memory_order_acquire) || taken_.exchange(true, std::memory_order_relaxed)) return nullptr;
    return &publication_;
}

void enterConfigured(Token &token) noexcept {
    auto *r = configured;
    if (!r) return; // In particular, do not touch TLS on the ordinary OFF path.
    static thread_local LocalState local;
    r->enter(local, token);
}
void leaveConfigured(Token &token) noexcept { if (token.recorder) token.recorder->leave(token); }
} // namespace Detail

namespace {
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
uint64_t nativeWall(void *) noexcept { return mach_absolute_time(); }
ClockRead nativeCpu(void *) noexcept {
    timespec t{}; errno = 0;
    ClockRead r; r.result = clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); r.error = errno;
    r.seconds = t.tv_sec; r.nanoseconds = t.tv_nsec; return r;
}
FpState nativeFp(void *) noexcept {
    FpState s;
    asm volatile("mrs %0, fpcr\n\tmrs %1, fpsr" : "=r"(s.control), "=r"(s.status) :: "memory");
    return s;
}
void nativeRestore(void *, FpState s) noexcept {
    asm volatile("msr fpcr, %0\n\tmsr fpsr, %1\n\tisb" :: "r"(s.control), "r"(s.status) : "memory");
}
int nativeError(void *) noexcept { return errno; }
void nativeSetError(void *, int value) noexcept { errno = value; }
uint64_t nativeThread(void *, int &result) noexcept {
    uint64_t tid = 0; result = pthread_threadid_np(nullptr, &tid); return tid;
}
#endif
}

bool configure(bool requested, uint64_t seed) noexcept {
    if (configurationAttempted) return false;
    configurationAttempted = true;
    if (!requested) return true;
    if (!seed) return false;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    const int savedError = errno;
    const auto before = nativeFp(nullptr);
    timespec t{}; errno = 0;
    ClockRead resolution; resolution.result = clock_getres(CLOCK_THREAD_CPUTIME_ID, &t); resolution.error = errno;
    resolution.seconds = t.tv_sec; resolution.nanoseconds = t.tv_nsec;
    mach_timebase_info_data_t timebase{};
    const auto timebaseResult = mach_timebase_info(&timebase);
    const auto after = nativeFp(nullptr);
    const bool fpPreserved = same(before, after);
    if (!fpPreserved) nativeRestore(nullptr, before);
    errno = savedError;
    if (!fpPreserved || timebaseResult != KERN_SUCCESS || !timebase.numer || !timebase.denom ||
        !(normalize(resolution).flags & known)) return false;
    Detail::Backend backend{nullptr, nativeWall, nativeCpu, nativeFp, nativeRestore, nativeError,
        nativeSetError, nativeThread, resolution, timebase.numer, timebase.denom};
    configured = new (std::nothrow) Detail::Recorder(backend, seed);
    errno = savedError;
    return configured != nullptr;
#else
    return false;
#endif
}
void arm() noexcept { if (configured) configured->arm(); }
const Publication *takePublication() noexcept { return configured ? configured->take() : nullptr; }

namespace {
struct Writer {
    FILE *file;
    bool ok = true;
    template<class... Args> void put(const char *format, Args... args) noexcept {
        if (ok && std::fprintf(file, format, args...) < 0) ok = false;
    }
    void clock(const ClockRead &c) noexcept {
        put("{\"seconds\":%" PRId64 ",\"nanoseconds\":%" PRId64 ",\"result\":%" PRId32
            ",\"errno\":%" PRId32 ",\"flags\":%" PRIu32 ",\"ns\":", c.seconds, c.nanoseconds, c.result, c.error, c.flags);
        if (c.flags & known) put("%" PRIu64, c.ns); else put("null");
        put("}");
    }
    void state(FpState s) noexcept { put("[%" PRIu64 ",%" PRIu64 "]", s.control, s.status); }
    void boundary(const Boundary &b) noexcept {
        put("{\"wall_before\":%" PRIu64 ",\"wall_after\":%" PRIu64 ",\"cpu\":", b.wallBefore, b.wallAfter);
        clock(b.cpu); put(",\"fp_before\":"); state(b.fpBefore); put(",\"fp_after\":"); state(b.fpAfter);
        put(",\"fp_after_restore\":"); state(b.fpAfterRestore); put("}");
    }
    void samples(std::span<const Sample> rows) noexcept {
        put("["); bool first = true;
        for (const auto &s : rows) {
            put("%s{\"call\":%" PRIu64 ",\"block\":%" PRIu32 ",\"offset\":%" PRIu16 ",\"flags\":%" PRIu16
                ",\"nested\":%" PRIu64 ",\"entry\":", first ? "" : ",", s.callOrdinal, s.blockOrdinal,
                s.chosenOffset, s.flags, s.nestedCalls);
            boundary(s.entry); put(",\"exit\":"); boundary(s.exit); put("}"); first = false;
        }
        put("]");
    }
};
}

bool writePublication(FILE *file, const Publication &p) noexcept {
    if (!file || p.samples.size() != p.header.samples || p.controls.size() != p.header.controls ||
        p.samples.size() > sampleCapacity || p.controls.size() > controlCapacity) return false;
    Writer w{file}; const auto &h = p.header;
    w.put("[ObserverCPU] {\"schema\":1,\"diagnostic\":true,\"scope\":\"native_observer_container\","
        "\"excluded\":\"ownSource_construction_destruction\",\"cpu_unit\":\"nanoseconds\","
        "\"wall_unit\":\"mach_ticks\",\"overhead_subtracted\":false,\"exclusive_AOT\":false,"
        "\"outer_limit\":%" PRIu64 ",\"stride\":%" PRIu32 ",\"recorder_bytes\":%zu,\"header\":{"
        "\"seed\":%" PRIu64 ",\"owner_tid\":%" PRIu64 ",\"flags\":%" PRIu64 ",\"complete\":%s,"
        "\"first_call\":%" PRIu64 ",\"following_call\":%" PRIu64 ",\"population_calls\":%" PRIu64
        ",\"completed_calls\":%" PRIu64 ",\"nested\":%" PRIu64 ",\"samples\":%" PRIu32
        ",\"controls\":%" PRIu32 ",\"clock_id\":%" PRIu32 ",\"wall_numer\":%" PRIu32
        ",\"wall_denom\":%" PRIu32 ",\"foreign_count\":%" PRIu32 ",\"foreign_overflow\":%" PRIu32 ",\"foreign_tids\":[",
        outerCallLimit, sampleStride, sizeof(Detail::Recorder), h.seed, h.ownerTid, h.flags, h.complete ? "true" : "false",
        h.firstCallOrdinal, h.followingCallOrdinal, h.populationCalls, h.completedCalls, h.nestedCalls,
        h.samples, h.controls, h.clockId, h.wallNumer, h.wallDenom, h.foreignTidCount, h.foreignTidOverflow);
    for (size_t i = 0; i < h.foreignTids.size(); ++i) w.put("%s%" PRIu64, i ? "," : "", h.foreignTids[i]);
    w.put("],\"resolution\":"); w.clock(h.resolution); w.put(",\"population_entry\":"); w.boundary(h.populationEntry);
    w.put(",\"following_entry\":"); w.boundary(h.followingEntry); w.put("},\"samples\":"); w.samples(p.samples);
    w.put(",\"controls\":"); w.samples(p.controls); w.put("}\n");
    return w.ok && std::fflush(file) == 0 && !std::ferror(file);
}
} // namespace DarkRecomp::Native::ObserverCpu
