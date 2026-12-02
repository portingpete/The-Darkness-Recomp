#include "platform/macos/thread_diagnostics.h"
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace D=DarkRecomp::MacThreadDiagnostics;

static void intervals() {
    D::DelayCounters c;
    const std::array<int64_t,7> requests{0,-1,-2,-3,-10000,INT64_MIN,42};
    for(size_t i=0;i<requests.size();++i) {
        c.request(requests[i],bool(i&1));
        if(requests[i])c.timerPath(i!=2,true);
        c.finish(i&1?D::Completion::apc:D::Completion::ordinary);
    }
    assert(c.calls==7 && c.zero==1 && c.relative==5 && c.absolute==1);
    assert(c.alertable==3 && c.nonalertable==4 && c.ordinary==4 && c.apc==3 && !c.inFlight);
    assert(c.relativeLog2Ticks[0]==1 && c.relativeLog2Ticks[1]==2);
    assert(c.relativeLog2Ticks[13]==1 && c.relativeLog2Ticks[63]==1);
    uint64_t binned=0;for(auto n:c.relativeLog2Ticks)binned+=n;
    assert(binned==c.relative); // Positive FileTime must not masquerade as an interval.
    assert(c.minimumRelativeTicks==1 && c.maximumRelativeTicks==(uint64_t(1)<<63));
    assert(c.cachedTimer==5 && c.nestedTimer==1 && c.armed==6 && !c.armFallback);
    assert(!c.overflow && !c.accountingError);

    D::DelayCounters nested;
    nested.request(-10000,false);nested.timerPath(true,true);
    nested.request(-1,true);nested.timerPath(false,false);
    assert(nested.inFlight==2);
    nested.finish(D::Completion::apc);nested.finish(D::Completion::unwound);
    assert(!nested.inFlight && nested.apc==1 && nested.unwound==1 && nested.armFallback==1);
    nested.finish(D::Completion::ordinary);assert(nested.accountingError);
    D::DelayCounters saturated;saturated.calls=UINT64_MAX;
    saturated.request(-1,false);saturated.finish(D::Completion::failed);
    assert(saturated.calls==UINT64_MAX && saturated.overflow && saturated.failed==1);
}

static void boundedReporting() {
    constexpr uint64_t start=123456;
    D::ReportingWindow w(start);
    auto decision=w.inspect(start);assert(decision.collect && !decision.report);
    decision=w.inspect(start+D::ReportingWindow::reportIntervalNs-1);
    assert(decision.collect && !decision.report);
    decision=w.inspect(start+D::ReportingWindow::reportIntervalNs);
    assert(decision.collect && decision.report);
    decision=w.inspect(start+D::ReportingWindow::reportIntervalNs+1);
    assert(decision.collect && !decision.report);
    decision=w.inspect(start+D::ReportingWindow::durationNs);
    assert(!decision.collect && decision.report && w.closed);
    decision=w.inspect(start+D::ReportingWindow::durationNs+1);
    assert(!decision.collect && !decision.report);
    D::ReportingWindow nearWrap(UINT64_MAX-3);
    decision=nearWrap.inspect(UINT64_MAX);assert(decision.collect && !decision.report);
    D::CaptureQosCadence cadence(start);
    for(unsigned i=2;i<1024;++i)assert(!cadence.needsClockSample());
    assert(cadence.needsClockSample() && cadence.captureScopes==1024);
    decision=cadence.window.inspect(start+1);assert(decision.collect && !decision.report);
    cadence.captureScopes=2047;assert(cadence.needsClockSample());
    decision=cadence.window.inspect(start+D::ReportingWindow::reportIntervalNs);
    assert(decision.collect && decision.report);
    cadence.captureScopes=3071;assert(cadence.needsClockSample());
    decision=cadence.window.inspect(start+D::ReportingWindow::durationNs);
    assert(!decision.collect && decision.report && !cadence.needsClockSample());
}

static void policyContract() {
    struct Operations {
        D::RequestedQos current{0,21,-2};
        unsigned gets=0,sets=0;
        int setResult=0;
        D::RequestedQos get() noexcept {++gets;return current;}
        int setInteractive() noexcept {
            ++sets;
            if(!setResult)current={0,uint32_t(QOS_CLASS_USER_INTERACTIVE),0};
            return setResult;
        }
    } operations;
    D::ProducerQosPolicy policy;
    auto result=policy.observe(false,operations);
    assert(!policy.attempted && !result.setAttempted && operations.sets==0 && operations.gets==1);
    result=policy.observe(true,operations);
    assert(policy.attempted && result.setAttempted && result.setResult==0);
    assert(result.before.requestedClass==21 && result.after.requestedClass==QOS_CLASS_USER_INTERACTIVE);
    assert(operations.gets==3 && operations.sets==1);
    operations.current={0,17,-3}; // An unrelated later scheduling request is observed, never overridden again.
    result=policy.observe(true,operations);
    assert(!result.setAttempted && result.after.requestedClass==17 && result.after.relativePriority==-3);
    assert(operations.sets==1);
    D::ProducerQosPolicy failure;
    Operations denied;denied.setResult=1;
    result=failure.observe(true,denied);
    assert(result.setAttempted && result.setResult==1 && result.after.requestedClass==21);
    (void)failure.observe(true,denied);assert(denied.sets==1); // OS failure remains a graceful, once-only attempt.
    D::ProducerQosPolicy unknown;
    denied.current={22,0,0};
    result=unknown.observe(false,denied);
    assert(result.before.getterResult==22 && result.after.getterResult==22 && !unknown.attempted);
}

static void disabled() {
    assert(!D::enabled() && D::Detail::existingState()==nullptr);
    {D::DelayScope scope(-10000,true);scope.timerPath(true,true);scope.finish(D::Completion::ordinary);}
    D::observeWorldCaptureProducer();D::flushCurrentThread("disabled_test");
    assert(D::Detail::existingState()==nullptr); // No TLS/clock/QoS initialization.
    // Policy is captured once; an environment edit cannot activate it midway.
    assert(setenv("DARK_MAC_PROFILE_THREAD_RUNTIME","1",1)==0);
    assert(!D::enabled());
    assert(setenv("DARK_MAC_FRAME_PRODUCER_QOS","1",1)==0);
    assert(!D::producerQosRequested());
}

static void enabled() {
    assert(D::enabled() && D::Detail::existingState()==nullptr);
    {D::DelayScope scope(-1,true);scope.timerPath(true,true);scope.finish(D::Completion::ordinary);}
    {D::DelayScope scope(0,false);} // A real scope unwind is accounted without logging in its destructor.
    assert(D::Detail::state().counts.calls==2 && D::Detail::state().counts.unwound==1);
    std::array<D::DelayCounters,2> result;
    std::array<uint64_t,2> ids{};
    std::thread a([&] {
        {
            D::DelayScope outer(-10000,false);outer.timerPath(true,true);
            D::DelayScope inner(-2,true);inner.timerPath(false,false);inner.finish(D::Completion::apc);
        }
        D::observeWorldCaptureProducer();D::observeWorldCaptureProducer();
        result[0]=D::Detail::state().counts;ids[0]=D::Detail::state().threadId;
        uint64_t direct=0;assert(pthread_threadid_np(nullptr,&direct)==0 && direct==ids[0]);
        assert(D::Detail::state().producerObserved);
        D::flushCurrentThread("test_thread_exit");
    });
    std::thread b([&] {
        {D::DelayScope scope(123456789,true);scope.finish(D::Completion::failed);}
        result[1]=D::Detail::state().counts;ids[1]=D::Detail::state().threadId;
    });
    a.join();b.join(); // Read copied observations only after synchronization.
    assert(ids[0] && ids[1]);
    assert(result[0].calls==2 && result[0].apc==1 && result[0].unwound==1 && !result[0].inFlight);
    assert(result[0].cachedTimer==1 && result[0].nestedTimer==1 && result[0].armFallback==1);
    assert(result[1].calls==1 && result[1].absolute==1 && result[1].failed==1 && !result[1].relative);
    assert(D::Detail::state().counts.calls==2 && D::Detail::state().counts.ordinary==1);
    assert(setenv("DARK_MAC_PROFILE_THREAD_RUNTIME","0",1)==0);
    assert(D::enabled()); // Same process-fixed policy in the enabled direction.
}

static void policyThreads(bool diagnostics) {
    assert(D::enabled()==diagnostics && D::producerQosRequested());
    assert(D::Detail::existingState()==nullptr);
    D::Detail::SelfQosOperations operations;
    const auto parentBefore=operations.get();
    std::array<D::ProducerQosObservation,2> reports;
    std::array<uint64_t,2> ids{};
    const auto work=[&](unsigned i) {
        D::observeWorldCaptureProducer();
        auto& s=D::Detail::state();
        assert(s.producerObserved && s.producerPolicy.attempted && s.lastProducerQos.setAttempted);
        reports[i]=s.lastProducerQos;ids[i]=s.threadId;
        const auto after=operations.get();
        assert(after.getterResult==reports[i].after.getterResult);
        if(!after.getterResult) {
            assert(after.requestedClass==reports[i].after.requestedClass);
            assert(after.relativePriority==reports[i].after.relativePriority);
            if(!reports[i].setResult)
                assert(after.requestedClass==QOS_CLASS_USER_INTERACTIVE && after.relativePriority==0);
        }
        for(unsigned n=0;n<20;++n)D::observeWorldCaptureProducer();
        assert(s.lastProducerQos.setAttempted && s.producerPolicy.attempted);
        assert(s.captureCadence.captureScopes==(diagnostics?21u:1u));
    };
    std::thread a(work,0),b(work,1);a.join();b.join();
    assert(ids[0] && ids[1]);
    const auto parentAfter=operations.get();
    if(!parentBefore.getterResult && !parentAfter.getterResult) {
        assert(parentBefore.requestedClass==parentAfter.requestedClass);
        assert(parentBefore.relativePriority==parentAfter.relativePriority);
    }
    assert(D::Detail::existingState()==nullptr); // Only the actual child producers were changed/initialized.
    assert(setenv("DARK_MAC_FRAME_PRODUCER_QOS","0",1)==0);
    assert(D::producerQosRequested());
}

int main(int argc,char** argv) {
    const bool policy=argc==2 && (std::strcmp(argv[1],"--policy")==0 || std::strcmp(argv[1],"--combined")==0);
    const bool active=argc==2 && (std::strcmp(argv[1],"--enabled")==0 || std::strcmp(argv[1],"--combined")==0);
    assert(setenv("DARK_MAC_PROFILE_THREAD_RUNTIME",active?"1":"0",1)==0);
    assert(setenv("DARK_MAC_FRAME_PRODUCER_QOS",policy?"1":"0",1)==0);
    intervals();boundedReporting();policyContract();
    if(policy)policyThreads(active);else if(active)enabled();else disabled();
}
