#include "runtime/native/guest_thread_dispatch_trace.h"
#include "ppc_context.h"
#include <array>
#include <cerrno>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <vector>

namespace G = DarkRecomp::Native::GuestThreadDispatchTrace;
namespace D = G::Detail;
namespace {
void require(bool value, const char *why) { if (!value) throw std::runtime_error(why); }
bool same(D::FpState a, D::FpState b) { return a.control == b.control && a.status == b.status; }
struct Fake {
    D::FpState state{0, 0};
    int error = 41, idResult = 0, qosResult = 0;
    uint64_t tid = (uint64_t{1} << 43) + 123;
    uint32_t qosClass = 33;
    int relative = -2;
    unsigned ids = 0, getters = 0, logs = 0;
    bool changeGetter = false, changeLog = false, refuseRestore = false, logFailure = false;
    std::array<D::Record, G::capacity> rows{};
    static D::FpState fp(void *p) noexcept { return static_cast<Fake *>(p)->state; }
    static void restore(void *p, D::FpState value) noexcept {
        auto &f = *static_cast<Fake *>(p); if (!f.refuseRestore) f.state = value;
    }
    static int getError(void *p) noexcept { return static_cast<Fake *>(p)->error; }
    static void setError(void *p, int value) noexcept { static_cast<Fake *>(p)->error = value; }
    static uint64_t id(void *p, int &result) noexcept {
        auto &f = *static_cast<Fake *>(p); ++f.ids; f.error = 93; result = f.idResult; return f.tid;
    }
    static int qos(void *p, uint32_t &value, int &relative) noexcept {
        auto &f = *static_cast<Fake *>(p); ++f.getters; f.error = 94;
        value = f.qosClass; relative = f.relative;
        if (f.changeGetter) f.state.status ^= 0x10;
        return f.qosResult;
    }
    static bool emit(void *p, const D::Record &row) noexcept {
        auto &f = *static_cast<Fake *>(p);
        if (f.logs < f.rows.size()) f.rows[f.logs] = row;
        ++f.logs; f.error = 95;
        if (f.changeLog) f.state.status ^= 0x80;
        return !f.logFailure;
    }
    D::Backend backend() { return {this, fp, restore, getError, setError, id, qos, emit}; }
};
static_assert(std::is_trivially_copyable_v<PPCContext>);

void actualRegisterExtractionAndNoMutation() {
    PPCContext ctx{};
    std::memset(&ctx, 0xa5, sizeof(ctx)); // Valid integer/IEEE/vector representations; no guest access.
    ctx.r31.u64 = 0xffff0000ccd35930ULL; ctx.r3.u64 = 0xfedcba9876543210ULL;
    ctx.r30.u64 = 0x111122228205555cULL; ctx.r4.u64 = 0x777788889999aaaaULL;
    Fake f; D::Recorder recorder; D::LocalState local;
    for (uint64_t lr : {uint64_t(0x821FBB58), uint64_t(0x821FBB6C), uint64_t(0x821FBB80)}) {
        ctx.lr = lr;
        std::array<unsigned char, sizeof(PPCContext)> before{};
        std::memcpy(before.data(), &ctx, sizeof(ctx));
        require(D::observeContext(recorder, local, ctx, 0x820DE068, f.backend()), "Actual register extraction dropped a site");
        require(!std::memcmp(before.data(), &ctx, sizeof(ctx)), "Diagnostic mutated guest registers/trace/FPSCR/context bytes");
    }
    require(f.rows[0].input.lr == 0x821FBB58 && f.rows[0].siteOffset == 0 &&
            !f.rows[0].tableKnown && !f.rows[0].resultKnown &&
            f.rows[0].input.table == 0 && f.rows[0].input.result == 0,
            "Initializer trace borrowed an unavailable table or result");
    require(f.rows[1].tableKnown && !f.rows[1].resultKnown && f.rows[1].siteOffset == 48 &&
            f.rows[1].input.table == ctx.r30.u64 && f.rows[1].input.result == 0 &&
            f.rows[2].tableKnown && f.rows[2].resultKnown && f.rows[2].siteOffset == 52 &&
            f.rows[2].input.table == ctx.r30.u64 && f.rows[2].input.result == ctx.r4.u64,
            "Post-init/retained table or actual method result was truncated/substituted");
    for (const auto &r : {f.rows[0], f.rows[1], f.rows[2]})
        require(r.input.object == ctx.r31.u64 && r.input.argument == ctx.r3.u64 &&
                r.input.target == 0x820DE068 && r.tid == f.tid && r.threadIdResult == 0 &&
                r.qosResult == 0 && r.requestedClass == 33 && r.relativePriority == -2,
                "Context/target/full64-bit TID/requested QoS extraction lost raw fields");
    for (uint64_t lr : {uint64_t(0x821FBB58), uint64_t(0x821FBB6C), uint64_t(0x821FBB80),
                        uint64_t(0x1821FBB58), uint64_t(0x821FBB54), uint64_t(0)}) {
        ctx.lr = lr;
        require(!D::observeContext(recorder, local, ctx, 1, f.backend()), "Duplicate/unknown/full64LR alias was accepted");
    }
    const auto s = recorder.summary();
    require(s.claimed == 3 && s.emitted == 3 && f.ids == 3 && f.getters == 3 && f.logs == 3 && f.error == 41,
            "Filtered sites invoked callbacks, lost once-per-site ownership, or changed errno");
}

void guardAndGetterFailures() {
    for (uint64_t round = 0; round < 4; ++round) for (uint64_t sticky : {uint64_t(0), uint64_t(0x9f)}) {
        Fake f; f.state = {round << 22, sticky}; f.changeGetter = f.changeLog = true;
        const auto before = f.state; D::Recorder recorder; D::LocalState local;
        D::Input input; input.lr = 0x821FBB58;
        require(recorder.capture(input, local, f.backend()) && same(f.state, before) && f.error == 41,
                "Getter/logging FP/errno changes escaped the diagnostic guard");
        require(same(f.rows[0].fpBefore, before) && !same(f.rows[0].fpAfterGetters, before) &&
                recorder.summary().fpChanges == 1 && recorder.summary().fpRestoreFailures == 0,
                "Observed getter FP change or restoration status was falsely discarded");
    }
    Fake f; f.tid = 0; f.idResult = 5; f.qosResult = 7; f.qosClass = 0; f.relative = 0;
    D::Recorder recorder; D::LocalState local; D::Input input; input.lr = 0x821FBB6C;
    require(recorder.capture(input, local, f.backend()) && f.rows[0].tid == 0 && f.rows[0].threadIdResult == 5 &&
            f.rows[0].qosResult == 7 && f.rows[0].requestedClass == 0 && f.error == 41,
            "Getter failure was hidden, filtered, or replaced by a borrowed identity/class");
    Fake failed; failed.changeLog = failed.logFailure = failed.refuseRestore = true;
    D::Recorder failure; D::LocalState failedLocal;
    require(!failure.capture(input, failedLocal, failed.backend()), "Failed row write reported successful emission");
    const auto s = failure.summary();
    require(s.claimed == 1 && s.emitted == 0 && s.logFailures == 1 && s.fpChanges == 1 &&
            s.fpRestoreFailures == 1 && failed.error == 41,
            "Failed logging/restoration lost its explicit bounded accounting");
    require(!failure.capture(input, failedLocal, failed.backend()) && failed.logs == 1,
            "A failed row retried or duplicated the once-per-site attempt");
}

void processCapAndConcurrentClaims() {
    D::Recorder recorder;
    auto fakes = std::make_unique<std::array<Fake, 16>>();
    std::vector<std::jthread> threads;
    for (size_t t = 0; t < fakes->size(); ++t) threads.emplace_back([&, t] {
        auto &f = (*fakes)[t]; f.tid += t;
        // Independent TLS-equivalent states stress only the cap/claim protocol;
        // the actual native bridge's TLS is exercised separately below.
        for (unsigned n = 0; n < 16; ++n) {
            D::LocalState local;
            for (uint64_t lr : {uint64_t(0x821FBB58), uint64_t(0x821FBB6C), uint64_t(0x821FBB80)}) {
                D::Input input; input.lr = lr; recorder.capture(input, local, f.backend());
                recorder.capture(input, local, f.backend()); // No second cap claim/getters/log.
            }
        }
    });
    threads.clear();
    const auto s = recorder.summary();
    require(s.claimed == G::capacity && s.emitted == G::capacity && s.overflow == 16 * 16 * 3 - G::capacity &&
            !s.logFailures && !s.fpChanges && !s.fpRestoreFailures,
            "Concurrent cap oversubscribed/lost rows or counted duplicate sites as overflow");
    std::array<bool, G::capacity + 1> seen{}; unsigned total = 0;
    for (const auto &f : *fakes) {
        require(f.ids == f.logs && f.getters == f.logs && f.error == 41, "Cap/duplicate rejection ran host callbacks");
        for (unsigned i = 0; i < f.logs; ++i) {
            const auto sequence = f.rows[i].sequence;
            require(sequence && sequence <= G::capacity && !seen[sequence], "Concurrent row sequence duplicated or escaped the cap");
            seen[sequence] = true; ++total;
        }
    }
    require(total == G::capacity, "Concurrent emitted row inventory is incomplete");
}

#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
D::FpState fp() {
    D::FpState s; asm volatile("mrs %0, fpcr\n\tmrs %1, fpsr" : "=r"(s.control), "=r"(s.status) :: "memory"); return s;
}
void setFp(D::FpState s) {
    asm volatile("msr fpcr, %0\n\tmsr fpsr, %1\n\tisb" :: "r"(s.control), "r"(s.status) : "memory");
}
void nativeFirstTlsPreservesState() {
    require(G::configure(true), "Native diagnostic configuration failed");
    std::array<bool, 8> passed{};
    std::vector<std::jthread> threads;
    for (unsigned i = 0; i < passed.size(); ++i) threads.emplace_back([&, i] {
        PPCContext ctx{}; ctx.lr = 0x821FBB58; ctx.r31.u64 = 0xffff0000ccd35930ULL; ctx.r3.u64 = 0x123456789abcdef0ULL;
        std::array<unsigned char, sizeof(PPCContext)> beforeContext{};
        std::memcpy(beforeContext.data(), &ctx, sizeof(ctx));
        const auto original = fp(); const int oldError = errno;
        const D::FpState requested{(original.control & ~(uint64_t(3) << 22)) | (uint64_t(i / 2) << 22), i % 2 ? 0x9fu : 0u};
        setFp(requested); errno = 100 + int(i);
        DarkMacTraceGuestThreadDispatch(&ctx, 0x820DE068);
        const auto after = fp(); const int afterError = errno;
        passed[i] = same(after, requested) && afterError == 100 + int(i) &&
            !std::memcmp(beforeContext.data(), &ctx, sizeof(ctx));
        errno = oldError; setFp(original);
    });
    threads.clear();
    for (bool value : passed) require(value, "First native TLV/getter/logging changed host FP/errno or guest context");
    FILE *file = std::tmpfile(); require(file, "Cannot test summary stream");
    const auto before = fp(); const int oldError = errno; errno = 67;
    G::printSummary(file);
    const auto after = fp(); const int afterError = errno;
    errno = oldError;
    require(same(before, after) && afterError == 67, "Main summary logging changed host FP/errno");
    std::rewind(file); char prefix[32]{};
    require(std::fread(prefix, 1, 29, file) == 29 && !std::strncmp(prefix, "[GuestThreadDispatchSummary] {", 29),
            "Main summary omitted its bounded schema marker");
    std::fclose(file);
}
#endif
}

int main() {
    try {
        PPCContext off{}; off.lr = 0x821FBB58; off.r31.u64 = 0xffffffffffffffffULL;
        std::array<unsigned char, sizeof(PPCContext)> before{}; std::memcpy(before.data(), &off, sizeof(off));
        DarkMacTraceGuestThreadDispatch(nullptr, 0); DarkMacTraceGuestThreadDispatch(&off, 1);
        require(!DarkMacGuestThreadDispatchTraceEnabled && !std::memcmp(before.data(), &off, sizeof(off)),
                "Ordinary OFF diagnostic accessed/mutated the guest context");
        actualRegisterExtractionAndNoMutation(); guardAndGetterFailures(); processCapAndConcurrentClaims();
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
        nativeFirstTlsPreservesState();
#else
        require(G::configure(false), "Portable OFF configuration failed");
#endif
        std::puts("Guest thread dispatch trace contracts passed"); return 0;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "Guest thread dispatch trace failure: %s\n", e.what()); return 1;
    }
}
