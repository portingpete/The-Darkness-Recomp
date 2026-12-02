#pragma once
#if defined(__APPLE__)
#include "thread_diagnostics.h"

namespace DarkRecomp::MacMainThreadPolicy {
// Called exactly once by the app, after AppKit activation on its main thread.
// Observe requested QoS in both launch paths. This does not report effective
// scheduling priority, CPU placement, Game Mode state or a performance gain.
inline void applyRequested() noexcept {
    using namespace MacThreadDiagnostics;
    const char *value = std::getenv("DARK_MAC_RENDER_THREAD_QOS");
    const bool requested = value && std::strcmp(value, "1") == 0;
    const int mainThread = pthread_main_np();
    uint64_t threadId = 0;
    const int threadIdResult = pthread_threadid_np(nullptr, &threadId);
    Detail::SelfQosOperations operations;
    ProducerQosPolicy policy;
    auto observation = policy.observe(requested && mainThread == 1, operations);
    // With no setter, ProducerQosPolicy reuses its before observation. Take a
    // distinct after sample here so every logged getter describes a real read.
    if (!observation.setAttempted) observation.after = operations.get();
    const auto &before = observation.before;
    const auto &after = observation.after;
    std::fprintf(stderr,
        "[MacRenderThreadQoS] tid=%llu threadIdResult=%d pthreadMain=%d requested=%u "
        "beforeGetterResult=%d beforeClass=%u beforeName=%s beforeRelativePriority=%d "
        "setAttempted=%u setResult=%d afterGetterResult=%d afterClass=%u afterName=%s afterRelativePriority=%d\n",
        static_cast<unsigned long long>(threadId), threadIdResult, mainThread, unsigned(requested),
        before.getterResult, before.requestedClass, Detail::qosName(qos_class_t(before.requestedClass)),
        before.relativePriority, unsigned(observation.setAttempted), observation.setResult,
        after.getterResult, after.requestedClass, Detail::qosName(qos_class_t(after.requestedClass)),
        after.relativePriority);
    // A failed getter/setter is an observable optimization miss, never fatal.
}
} // namespace DarkRecomp::MacMainThreadPolicy
#endif
