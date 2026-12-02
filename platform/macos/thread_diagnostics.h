#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <limits>

namespace DarkRecomp::MacThreadDiagnostics {

enum class Completion { ordinary, apc, failed, unwound };

// Requested intervals only. These counters do not measure elapsed sleep,
// wakeups, CPU utilization, effective QoS, or scheduler/core placement.
struct DelayCounters {
    uint64_t calls=0, zero=0, relative=0, absolute=0, alertable=0, nonalertable=0;
    uint64_t ordinary=0, apc=0, failed=0, unwound=0, inFlight=0;
    uint64_t cachedTimer=0, nestedTimer=0, armed=0, armFallback=0;
    uint64_t minimumRelativeTicks=0, maximumRelativeTicks=0;
    std::array<uint64_t,64> relativeLog2Ticks{};
    bool overflow=false, accountingError=false;

    void increment(uint64_t& value) noexcept {
        if(value==std::numeric_limits<uint64_t>::max()) overflow=true;
        else ++value;
    }
    void request(int64_t ticks, bool canAlert) noexcept {
        increment(calls); increment(inFlight); increment(canAlert?alertable:nonalertable);
        if(!ticks) {increment(zero);return;}
        if(ticks>0) {increment(absolute);return;}
        increment(relative);
        // Also defined for INT64_MIN; do not negate it as signed arithmetic.
        const auto magnitude=uint64_t(-(ticks+1))+1;
        increment(relativeLog2Ticks[63u-std::countl_zero(magnitude)]);
        if(!minimumRelativeTicks || magnitude<minimumRelativeTicks)minimumRelativeTicks=magnitude;
        if(magnitude>maximumRelativeTicks)maximumRelativeTicks=magnitude;
    }
    void timerPath(bool cached, bool armSucceeded) noexcept {
        increment(cached?cachedTimer:nestedTimer);
        increment(armSucceeded?armed:armFallback);
    }
    void finish(Completion result) noexcept {
        if(!inFlight) {accountingError=true;return;}
        --inFlight;
        switch(result) {
        case Completion::ordinary:increment(ordinary);break;
        case Completion::apc:increment(apc);break;
        case Completion::failed:increment(failed);break;
        case Completion::unwound:increment(unwound);break;
        default:accountingError=true;break;
        }
    }
};

struct ReportingWindow {
    static constexpr uint64_t durationNs=120'000'000'000ull;
    static constexpr uint64_t reportIntervalNs=5'000'000'000ull;
    uint64_t startNs=0, lastReportNs=0;
    bool closed=false;
    struct Decision {bool collect=false, report=false;};
    explicit ReportingWindow(uint64_t now) noexcept:startNs(now),lastReportNs(now) {}
    Decision inspect(uint64_t now) noexcept {
        if(closed)return {};
        // Difference comparisons avoid an overflowing absolute deadline.
        if(now>=startNs && now-startNs>=durationNs) {closed=true;return {false,true};}
        if(now>=lastReportNs && now-lastReportNs>=reportIntervalNs) {
            lastReportNs=now;return {true,true};
        }
        return {true,false};
    }
};

struct CaptureQosCadence {
    ReportingWindow window;
    uint64_t captureScopes=1;
    explicit CaptureQosCadence(uint64_t now=0) noexcept:window(now) {}
    bool needsClockSample() noexcept {
        if(window.closed)return false;
        if(captureScopes==std::numeric_limits<uint64_t>::max()) {window.closed=true;return false;}
        return (++captureScopes%1024)==0;
    }
};

struct RequestedQos {
    int getterResult=0;
    uint32_t requestedClass=0;
    int relativePriority=0;
};
struct ProducerQosObservation {
    RequestedQos before,after;
    bool setAttempted=false;
    int setResult=0;
};
struct ProducerQosPolicy {
    bool attempted=false;
    template<class Operations>
    ProducerQosObservation observe(bool request,Operations& operations) noexcept {
        ProducerQosObservation result;
        result.before=operations.get();
        if(request && !attempted) {
            attempted=true;result.setAttempted=true;
            result.setResult=operations.setInteractive();
            // Query the actual requested state even when the setter failed.
            result.after=operations.get();
        } else result.after=result.before;
        return result;
    }
};
} // namespace DarkRecomp::MacThreadDiagnostics

#if defined(__APPLE__)
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <pthread/qos.h>

namespace DarkRecomp::MacThreadDiagnostics {
inline bool enabled() noexcept {
    static const bool value=[] {
        const char* p=std::getenv("DARK_MAC_PROFILE_THREAD_RUNTIME");
        return p && std::strcmp(p,"1")==0;
    }();
    return value;
}
inline bool producerQosRequested() noexcept {
    static const bool value=[] {
        const char* p=std::getenv("DARK_MAC_FRAME_PRODUCER_QOS");
        return p && std::strcmp(p,"1")==0;
    }();
    return value;
}
namespace Detail {
inline uint64_t nowNs() noexcept {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
struct ThreadState {
    uint64_t threadId=0;
    int threadIdResult=0;
    DelayCounters counts;
    ReportingWindow window{nowNs()};
    bool producerObserved=false;
    CaptureQosCadence captureCadence;
    ProducerQosPolicy producerPolicy;
    ProducerQosObservation lastProducerQos;
    ThreadState() noexcept {threadIdResult=pthread_threadid_np(nullptr,&threadId);}
    // Deliberately no TLS-destructor logging or cross-thread reader.
};
inline ThreadState*& existingState() noexcept {static thread_local ThreadState* p=nullptr;return p;}
inline ThreadState& state() noexcept {
    static thread_local ThreadState value;
    existingState()=&value;
    return value;
}
inline unsigned long long u(uint64_t n) noexcept {return static_cast<unsigned long long>(n);}
inline void emit(const ThreadState& s,const char* reason,uint64_t now) noexcept {
    char bins[2048]{};size_t used=0;
    for(size_t i=0;i<s.counts.relativeLog2Ticks.size();++i) {
        if(!s.counts.relativeLog2Ticks[i])continue;
        const int n=std::snprintf(bins+used,sizeof(bins)-used,"%s%zu:%llu",
            used?",":"",i,u(s.counts.relativeLog2Ticks[i]));
        if(n<0 || size_t(n)>=sizeof(bins)-used)break;
        used+=size_t(n);
    }
    const auto& c=s.counts;
    std::fprintf(stderr,"[MacThreadDelay] schema=1 tid=%llu threadIdResult=%d role=%s reason=%s monotonicNs=%llu "
        "elapsedMs=%.3f windowSeconds=120 calls=%llu zero=%llu relative=%llu absolute=%llu "
        "alertable=%llu nonalertable=%llu ordinary=%llu apc=%llu failed=%llu unwound=%llu "
        "inFlight=%llu cachedTimer=%llu nestedTimer=%llu armed=%llu armFallback=%llu "
        "minRelativeTicks=%llu maxRelativeTicks=%llu relativeLog2Ticks=\"%s\" overflow=%d accountingError=%d\n",
        u(s.threadId),s.threadIdResult,s.producerObserved?"preview_capture_producer":"guest_thread",reason,u(now),
        double(now>=s.window.startNs?now-s.window.startNs:0)/1e6,
        u(c.calls),u(c.zero),u(c.relative),u(c.absolute),u(c.alertable),u(c.nonalertable),
        u(c.ordinary),u(c.apc),u(c.failed),u(c.unwound),u(c.inFlight),u(c.cachedTimer),
        u(c.nestedTimer),u(c.armed),u(c.armFallback),u(c.minimumRelativeTicks),
        u(c.maximumRelativeTicks),bins,int(c.overflow),int(c.accountingError));
}
inline const char* qosName(qos_class_t q) noexcept {
    switch(q) {
    case QOS_CLASS_USER_INTERACTIVE:return "user_interactive";
    case QOS_CLASS_USER_INITIATED:return "user_initiated";
    case QOS_CLASS_DEFAULT:return "default";
    case QOS_CLASS_UTILITY:return "utility";
    case QOS_CLASS_BACKGROUND:return "background";
    case QOS_CLASS_UNSPECIFIED:return "unspecified";
    default:return "unknown";
    }
}
struct SelfQosOperations {
    RequestedQos get() const noexcept {
        qos_class_t qos=QOS_CLASS_UNSPECIFIED;int relative=0;
        const int result=pthread_get_qos_class_np(pthread_self(),&qos,&relative);
        return {result,uint32_t(qos),relative};
    }
    int setInteractive() const noexcept {
        return pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE,0);
    }
};
inline void emitProducerQos(ThreadState& s,const char* event,uint64_t now,bool policy) noexcept {
    SelfQosOperations operations;
    s.lastProducerQos=s.producerPolicy.observe(policy,operations);
    const auto& r=s.lastProducerQos;
    std::fprintf(stderr,"[MacThreadQoS] schema=2 tid=%llu threadIdResult=%d role=preview_capture_producer "
        "event=%s monotonicNs=%llu captureScopes=%llu policyRequested=%u "
        "beforeGetterResult=%d beforeClass=%u beforeName=%s beforeRelativePriority=%d "
        "setAttempted=%u setResult=%d getterResult=%d requestedClass=%u requestedName=%s relativePriority=%d\n",
        u(s.threadId),s.threadIdResult,event,u(now),u(s.captureCadence.captureScopes),
        unsigned(producerQosRequested()),r.before.getterResult,r.before.requestedClass,
        qosName(qos_class_t(r.before.requestedClass)),r.before.relativePriority,
        unsigned(r.setAttempted),r.setResult,r.after.getterResult,r.after.requestedClass,
        qosName(qos_class_t(r.after.requestedClass)),r.after.relativePriority);
}
} // namespace Detail

class DelayScope {
    Detail::ThreadState* state_=nullptr;
public:
    DelayScope(int64_t ticks,bool alertable) noexcept {
        if(!enabled())return;
        auto& s=Detail::state();
        if(s.window.closed)return;
        const auto now=Detail::nowNs();
        const auto decision=s.window.inspect(now);
        // Called before private timer setup, without shim/queue/map locks.
        if(decision.report)Detail::emit(s,decision.collect?"periodic":"window_end",now);
        if(decision.collect) {state_=&s;s.counts.request(ticks,alertable);}
    }
    ~DelayScope() noexcept {
        if(state_)state_->counts.finish(Completion::unwound);
    }
    DelayScope(const DelayScope&)=delete;
    DelayScope& operator=(const DelayScope&)=delete;
    void timerPath(bool cached,bool armed) noexcept {
        if(state_)state_->counts.timerPath(cached,armed);
    }
    void finish(Completion result) noexcept {
        if(!state_)return;
        state_->counts.finish(result);state_=nullptr;
    }
};

inline void observeWorldCaptureProducer() noexcept {
    const bool diagnostics=enabled(),policy=producerQosRequested();
    if(!diagnostics && !policy)return; // No TLS or clock when both flags are off.
    auto& s=Detail::state();
    if(!s.producerObserved) {
        s.producerObserved=true;
        const auto now=Detail::nowNs();
        s.captureCadence=CaptureQosCadence(now);
        // The shared scope also covers GUI/clear/query work. This identifies
        // an actual preview producer, not necessarily its first world draw.
        Detail::emitProducerQos(s,"first_capture",now,policy);
        return;
    }
    if(!diagnostics || !s.captureCadence.needsClockSample())return;
    const auto now=Detail::nowNs();
    const auto decision=s.captureCadence.window.inspect(now);
    if(decision.report)
        Detail::emitProducerQos(s,decision.collect?"periodic_capture":"capture_window_end",now,false);
}
inline void flushCurrentThread(const char* reason) noexcept {
    if(!enabled())return;
    if(const auto* s=Detail::existingState())Detail::emit(*s,reason,Detail::nowNs());
}
} // namespace DarkRecomp::MacThreadDiagnostics
#endif
