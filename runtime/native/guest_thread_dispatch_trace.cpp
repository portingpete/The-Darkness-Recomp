#include "guest_thread_dispatch_trace.h"
#include "ppc_context.h"
#include <cerrno>
#include <cinttypes>
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
#include <pthread.h>
#include <pthread/qos.h>
#endif

extern "C" { bool DarkMacGuestThreadDispatchTraceEnabled = false; }
namespace DarkRecomp::Native::GuestThreadDispatchTrace {
namespace {
bool attempted = false;
Detail::Recorder recorder; // No dynamic allocation or destruction dependency on guest workers.
bool same(Detail::FpState a, Detail::FpState b) noexcept { return a.control == b.control && a.status == b.status; }
}
namespace Detail {
bool Recorder::capture(const Input &input, LocalState &local, const Backend &backend) noexcept {
    const auto site = siteIndex(input.lr);
    if (site == 255 || (local.seen & (1u << site))) return false;
    if (!backend.fp || !backend.restoreFp || !backend.getError || !backend.setError ||
        !backend.threadId || !backend.qos || !backend.emit) return false;
    local.seen |= uint8_t(1u << site);
    auto slot = claimed_.load(std::memory_order_relaxed);
    while (slot < capacity && !claimed_.compare_exchange_weak(slot, slot + 1, std::memory_order_relaxed)) {}
    if (slot == capacity) { overflow_.fetch_add(1, std::memory_order_relaxed); return false; }
    Record record;
    record.input = input; record.sequence = slot + 1;
    record.siteOffset = site == 0 ? 0 : site == 1 ? 48 : 52;
    record.tableKnown = site != 0; record.resultKnown = site == 2;
    // Guard ONLY diagnostic operations; no original guest code runs inside it.
    record.fpBefore = backend.fp(backend.context);
    const int savedError = backend.getError(backend.context);
    record.tid = backend.threadId(backend.context, record.threadIdResult);
    record.qosResult = backend.qos(backend.context, record.requestedClass, record.relativePriority);
    record.fpAfterGetters = backend.fp(backend.context);
    const bool emitted = backend.emit(backend.context, record);
    const auto afterLogging = backend.fp(backend.context);
    if (!same(record.fpBefore, record.fpAfterGetters) || !same(record.fpBefore, afterLogging))
        fpChanges_.fetch_add(1, std::memory_order_relaxed);
    backend.setError(backend.context, savedError);
    backend.restoreFp(backend.context, record.fpBefore);
    if (!same(record.fpBefore, backend.fp(backend.context)))
        fpRestoreFailures_.fetch_add(1, std::memory_order_relaxed);
    (emitted ? emitted_ : logFailures_).fetch_add(1, std::memory_order_relaxed);
    return emitted;
}
Summary Recorder::summary() const noexcept {
    return {claimed_.load(std::memory_order_relaxed), emitted_.load(std::memory_order_relaxed),
        logFailures_.load(std::memory_order_relaxed), overflow_.load(std::memory_order_relaxed),
        fpChanges_.load(std::memory_order_relaxed), fpRestoreFailures_.load(std::memory_order_relaxed)};
}
bool observeContext(Recorder &r, LocalState &local, const PPCContext &ctx, uint32_t target,
                    const Backend &backend) noexcept {
    const uint64_t lr = ctx.lr;
    const auto site = siteIndex(lr);
    if (site == 255) return false;
    Input input;
    input.lr = lr; input.target = target; input.object = ctx.r31.u64; input.argument = ctx.r3.u64;
    if (site != 0) input.table = ctx.r30.u64;
    if (site == 2) input.result = ctx.r4.u64;
    return r.capture(input, local, backend);
}
} // namespace Detail

namespace {
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
Detail::FpState nativeFp(void *) noexcept {
    Detail::FpState s;
    asm volatile("mrs %0, fpcr\n\tmrs %1, fpsr" : "=r"(s.control), "=r"(s.status) :: "memory");
    return s;
}
void nativeRestore(void *, Detail::FpState s) noexcept {
    asm volatile("msr fpcr, %0\n\tmsr fpsr, %1\n\tisb" :: "r"(s.control), "r"(s.status) : "memory");
}
struct NativeStateGuard {
    Detail::FpState before = nativeFp(nullptr);
    int savedError = errno;
    ~NativeStateGuard() { errno = savedError; nativeRestore(nullptr, before); }
};
int nativeError(void *) noexcept { return errno; }
void nativeSetError(void *, int value) noexcept { errno = value; }
uint64_t nativeTid(void *, int &result) noexcept {
    uint64_t tid = 0; result = pthread_threadid_np(nullptr, &tid); return tid;
}
int nativeQos(void *, uint32_t &value, int &relative) noexcept {
    qos_class_t qos = QOS_CLASS_UNSPECIFIED;
    const int result = pthread_get_qos_class_np(pthread_self(), &qos, &relative);
    value = uint32_t(qos); return result;
}
bool nativeEmit(void *, const Detail::Record &r) noexcept {
    char table[24] = "null", result[24] = "null", row[1536];
    if (r.tableKnown) std::snprintf(table, sizeof table, "%" PRIu64, r.input.table);
    if (r.resultKnown) std::snprintf(result, sizeof result, "%" PRIu64, r.input.result);
    const int size = std::snprintf(row, sizeof row,
        "[GuestThreadDispatch] {\"schema\":1,\"sequence\":%" PRIu32 ",\"lr\":%" PRIu64
        ",\"target\":%" PRIu32 ",\"site_offset\":%" PRIu32 ",\"object_r31\":%" PRIu64
        ",\"argument_r3\":%" PRIu64 ",\"table_r30\":%s,\"result_r4\":%s,\"tid\":%" PRIu64
        ",\"thread_id_result\":%d,\"requested_qos\":{\"getter_result\":%d,\"class\":%" PRIu32
        ",\"relative\":%d},\"fp_before\":[%" PRIu64 ",%" PRIu64 "],\"fp_after_getters\":[%" PRIu64 ",%" PRIu64 "]}\n",
        r.sequence, r.input.lr, r.input.target, r.siteOffset, r.input.object, r.input.argument,
        table, result, r.tid, r.threadIdResult, r.qosResult, r.requestedClass, r.relativePriority,
        r.fpBefore.control, r.fpBefore.status, r.fpAfterGetters.control, r.fpAfterGetters.status);
    return size > 0 && size_t(size) < sizeof row && std::fwrite(row, 1, size_t(size), stderr) == size_t(size);
}
const Detail::Backend native{nullptr, nativeFp, nativeRestore, nativeError, nativeSetError, nativeTid, nativeQos, nativeEmit};
#endif
}
bool configure(bool requested) noexcept {
    if (attempted) return false;
    attempted = true;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    DarkMacGuestThreadDispatchTraceEnabled = requested; return true;
#else
    return !requested;
#endif
}
void printSummary(FILE *file) noexcept {
    if (!DarkMacGuestThreadDispatchTraceEnabled || !file) return;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    NativeStateGuard preserve;
    const auto s = recorder.summary();
    std::fprintf(file, "[GuestThreadDispatchSummary] {\"schema\":1,\"capacity\":%" PRIu32
        ",\"claimed\":%" PRIu32 ",\"emitted\":%" PRIu64 ",\"log_failures\":%" PRIu64
        ",\"overflow\":%" PRIu64 ",\"fp_changes\":%" PRIu64 ",\"fp_restore_failures\":%" PRIu64
        ",\"snapshot\":\"independent_atomics_not_quiescence\",\"qos_scope\":\"startup_callsite_requested_only\"}\n",
        capacity, s.claimed, s.emitted, s.logFailures, s.overflow, s.fpChanges, s.fpRestoreFailures);
#endif
}
void observeNative(const PPCContext *ctx, uint32_t target) noexcept {
    if (!DarkMacGuestThreadDispatchTraceEnabled || !ctx || Detail::siteIndex(ctx->lr) == 255) return;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    NativeStateGuard preserve; // Includes first Apple TLV bootstrap and every fast seen/cap return.
    static thread_local Detail::LocalState local;
    Detail::observeContext(recorder, local, *ctx, target, native);
#endif
}
} // namespace DarkRecomp::Native::GuestThreadDispatchTrace
extern "C" void DarkMacTraceGuestThreadDispatch(const PPCContext *ctx, uint32_t target) noexcept {
    DarkRecomp::Native::GuestThreadDispatchTrace::observeNative(ctx, target);
}
