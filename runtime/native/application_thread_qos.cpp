#include "application_thread_qos.h"
#include "ppc_context.h"
#include <cerrno>
#include <cinttypes>
#include <mutex>
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
#include <pthread.h>
#include <pthread/qos.h>
static_assert(uint32_t(QOS_CLASS_USER_INTERACTIVE) == 33);
#endif

namespace DarkRecomp::Native::ApplicationThreadQos {
namespace {
bool requested = false, configured = false;
Detail::Recorder recorder; // Process lifetime, including unjoined guest workers.
Detail::PriorityRecorder priorityRecorder;
std::mutex applicationPriorityMutex;
bool same(FpState a, FpState b) noexcept { return a.control == b.control && a.status == b.status; }
}
namespace Detail {
void PriorityRecorder::record(PriorityEvent result) noexcept {
    auto index=claimed_.load(std::memory_order_relaxed);
    while(index<capacity && !claimed_.compare_exchange_weak(index,index+1,std::memory_order_relaxed)) {}
    if(index==capacity){dropped_.fetch_add(1,std::memory_order_relaxed);return;}
    result.sequence=index+1;slots_[index].result=result;
    slots_[index].ready.store(true,std::memory_order_release);
}
const PriorityEvent *PriorityRecorder::takePublication() noexcept {
    for(uint32_t i=0;i<capacity;++i)if(!taken_[i] && slots_[i].ready.load(std::memory_order_acquire)){
        taken_[i]=true;return &slots_[i].result;
    }
    return nullptr;
}
bool matches(const PPCContext &ctx) noexcept {
    return ctx.lr == 0x821FBB6C && ctx.r30.u64 == 0x8205555C &&
        ctx.r31.u64 != 0 && ctx.r31.u64 == ctx.r3.u64;
}
bool Recorder::apply(const PPCContext &ctx, LocalState &local, const Backend &b) noexcept {
    if (!matches(ctx) || local.attempted) return false;
    local.attempted = true; // No later retry, even when declined/capped/backend unavailable.
    if (!b.fp || !b.restoreFp || !b.getError || !b.setError || !b.threadId || !b.getQos || !b.setInteractive)
        return false; // Cannot establish preservation: no external operation/publication.
    auto index = claimed_.load(std::memory_order_relaxed);
    while (index < capacity && !claimed_.compare_exchange_weak(index, index + 1, std::memory_order_relaxed)) {}
    if (index == capacity) return false;
    Result result;
    result.sequence = index + 1; result.lr = ctx.lr; result.tableR30 = ctx.r30.u64;
    result.objectR31 = ctx.r31.u64; result.argumentR3 = ctx.r3.u64;
    result.hostBefore = b.fp(b.context);
    const int savedError = b.getError(b.context);
    result.tid = b.threadId(b.context, result.threadIdResult);
    result.before = b.getQos(b.context);
    if (result.threadIdResult || !result.tid) result.declined = Decline::threadIdentity;
    else if (result.before.result) result.declined = Decline::beforeGetter;
    else { result.setAttempted = true; result.setResult = b.setInteractive(b.context); }
    result.after = b.getQos(b.context); // Always a distinct real getter, even after decline/error.
    result.hostAfterPolicy = b.fp(b.context);
    b.setError(b.context, savedError);
    b.restoreFp(b.context, result.hostBefore);
    result.hostAfterRestore = b.fp(b.context);
    result.hostRestored = same(result.hostBefore, result.hostAfterRestore);
    slots_[index].result = result;
    slots_[index].ready.store(true, std::memory_order_release);
    return true;
}
const Result *Recorder::takePublication() noexcept {
    for (uint32_t i = 0; i < capacity; ++i) {
        if (!taken_[i] && slots_[i].ready.load(std::memory_order_acquire)) {
            taken_[i] = true; return &slots_[i].result;
        }
    }
    return nullptr;
}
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
struct NativeStateGuard {
    FpState before = nativeFp(nullptr);
    int savedError = errno;
    ~NativeStateGuard() { errno = savedError; nativeRestore(nullptr, before); }
};
int nativeError(void *) noexcept { return errno; }
void nativeSetError(void *, int value) noexcept { errno = value; }
uint64_t nativeTid(void *, int &result) noexcept {
    uint64_t tid = 0; result = pthread_threadid_np(nullptr, &tid); return tid;
}
Qos nativeQos(void *) noexcept {
    qos_class_t value = QOS_CLASS_UNSPECIFIED; int relative = 0;
    const int result = pthread_get_qos_class_np(pthread_self(), &value, &relative);
    return {result, uint32_t(value), relative};
}
int nativeSetInteractive(void *) noexcept { return pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0); }
const Detail::Backend native{nullptr, nativeFp, nativeRestore, nativeError, nativeSetError,
    nativeTid, nativeQos, nativeSetInteractive};
#endif
}
bool configure(bool value) noexcept {
    if (configured) return false;
    configured = true;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    requested = value; return true;
#else
    return !value;
#endif
}
bool enabled() noexcept { return requested; }
PriorityLock::PriorityLock() {
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    NativeStateGuard preserve;
#endif
    applicationPriorityMutex.lock();
}
PriorityLock::~PriorityLock() noexcept {
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    NativeStateGuard preserve;
#endif
    applicationPriorityMutex.unlock();
}
bool PriorityLock::knownNonSelf(const void* target,bool (*probe)(const void*) noexcept) const noexcept {
    if(!probe)return false;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    NativeStateGuard preserve;
#endif
    return probe(target);
}
bool preserveNormalPriority(bool role, bool nonSelf, uint32_t entry, uint32_t argument,
    uint32_t guestThreadAddress, uint64_t callerLr, int previous, int priority) noexcept {
    if(!requested || !role)return false;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    NativeStateGuard preserve;
    PriorityEvent r;r.entry=entry;r.argument=argument;r.guestThreadAddress=guestThreadAddress;
    r.callerLr=callerLr;r.previous=previous;r.priority=priority;r.knownNonSelf=nonSelf;
    r.requesterTid=nativeTid(nullptr,r.threadIdResult);
    r.bypassed=Detail::bypassNormalPriority(true,role,nonSelf,entry,argument,guestThreadAddress,previous,priority) &&
        r.threadIdResult==0 && r.requesterTid!=0;
    priorityRecorder.record(r);
    return r.bypassed;
#else
    return false;
#endif
}
const PriorityEvent *takePriorityPublication() noexcept { return requested ? priorityRecorder.takePublication() : nullptr; }
uint32_t priorityPublicationsDropped() noexcept { return requested ? priorityRecorder.dropped() : 0; }
bool writePriorityPublication(FILE *file,const PriorityEvent& r) noexcept {
    if(!file)return false;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    NativeStateGuard preserve;
#endif
    char row[1024];
    const int size=std::snprintf(row,sizeof row,
        "[ApplicationPriorityPreservation] {\"schema\":1,\"sequence\":%" PRIu32
        ",\"entry\":%" PRIu32 ",\"argument\":%" PRIu32 ",\"guest_thread_address\":%" PRIu32
        ",\"caller_lr\":%" PRIu64 ",\"requester_tid\":%" PRIu64 ",\"thread_id_result\":%d,"
        "\"previous\":%d,\"priority\":%d,\"known_nonself\":%s,\"bypassed\":%s}\n",
        r.sequence,r.entry,r.argument,r.guestThreadAddress,r.callerLr,r.requesterTid,r.threadIdResult,
        r.previous,r.priority,r.knownNonSelf?"true":"false",r.bypassed?"true":"false");
    return size>0 && size_t(size)<sizeof row && std::fwrite(row,1,size_t(size),file)==size_t(size);
}
void invoke(PPCContext &ctx, uint8_t *base, Original original) {
    Detail::invoke(requested, ctx, base, original, [](const PPCContext &call) noexcept {
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
        NativeStateGuard preserve; // Also includes first TLS bootstrap, then ends before original.
        static thread_local Detail::LocalState local;
        recorder.apply(call, local, native);
#endif
    });
}
const Result *takePublication() noexcept { return requested ? recorder.takePublication() : nullptr; }
bool writePublication(FILE *file, const Result &r) noexcept {
    if (!file) return false;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    NativeStateGuard preserve;
#endif
    char row[2048];
    const int size = std::snprintf(row, sizeof row,
        "[ApplicationThreadQoS] {\"schema\":1,\"sequence\":%" PRIu32 ",\"callback\":%" PRIu32
        ",\"lr\":%" PRIu64 ",\"table_r30\":%" PRIu64 ",\"object_r31\":%" PRIu64
        ",\"argument_r3\":%" PRIu64 ",\"tid\":%" PRIu64 ",\"thread_id_result\":%d,"
        "\"target_class\":%" PRIu32 ",\"target_relative\":0,\"before\":{\"getter_result\":%d,\"class\":%" PRIu32
        ",\"relative\":%d},\"set_attempted\":%s,\"set_result\":%d,\"after\":{\"getter_result\":%d,\"class\":%" PRIu32
        ",\"relative\":%d},\"decline\":%" PRIu32 ",\"fp_before\":[%" PRIu64 ",%" PRIu64
        "],\"fp_after_policy\":[%" PRIu64 ",%" PRIu64 "],\"fp_after_restore\":[%" PRIu64 ",%" PRIu64
        "],\"host_restored\":%s,\"scope\":\"startup_self_requested_policy_only\"}\n",
        r.sequence, callbackPc, r.lr, r.tableR30, r.objectR31, r.argumentR3, r.tid, r.threadIdResult,
        targetClass, r.before.result, r.before.requestedClass, r.before.relative,
        r.setAttempted ? "true" : "false", r.setResult, r.after.result, r.after.requestedClass, r.after.relative,
        uint32_t(r.declined), r.hostBefore.control, r.hostBefore.status, r.hostAfterPolicy.control,
        r.hostAfterPolicy.status, r.hostAfterRestore.control, r.hostAfterRestore.status, r.hostRestored ? "true" : "false");
    return size > 0 && size_t(size) < sizeof row && std::fwrite(row, 1, size_t(size), file) == size_t(size);
}
} // namespace DarkRecomp::Native::ApplicationThreadQos

// The mapping names this C++ symbol. The generated original body remains a
// separate extern-C symbol and is invoked exactly once outside policy guards.
extern "C" PPC_FUNC(__imp__sub_820DE068);
PPC_FUNC(sub_820DE068) {
    DarkRecomp::Native::ApplicationThreadQos::invoke(ctx, base, __imp__sub_820DE068);
}
