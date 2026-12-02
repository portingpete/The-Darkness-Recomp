#include "renderer/engine/simple_mesh.h"
#include "renderer/engine/scene_work.h"
#include "renderer/engine/display_gamma.h"
#include <array>
#include <chrono>
#include <cstdio>
#include <exception>
#include <future>
#include <stdexcept>
#include <thread>
#include <vector>
using namespace DarkRecomp;
using namespace DarkRecomp::Native;
namespace {
void require(bool value,const char* message) {
    if(!value)throw std::runtime_error(message);
}
PreviewFramePart finishFrame(std::vector<SimpleMesh>* output=nullptr) {
    previewEndFrame();
    std::vector<SimpleMesh> meshes;
    PreviewFramePart part;
    require(takePreviewFrame(meshes,0,&part) && part.first && part.last,"actual complete producer packet");
    if(output)*output=std::move(meshes);
    return part;
}
void outcomes() {
    {PreviewCaptureScope missing;}
    auto part=finishFrame();
    require(!part.integrity.proof.complete() && part.integrity.proof.counts.unknown==1,
        "unreported pre-capture intent cannot become complete");
    {PreviewCaptureScope rejected;rejected.rejected(FrameIntegrityReason::capture);rejected.accepted();}
    part=finishFrame();
    require(!part.integrity.proof.complete() && part.integrity.proof.counts.rejected==1,
        "accepted marker cannot erase an explicitly lost source command");
    {PreviewCaptureScope unknown;unknown.unknown(FrameIntegrityReason::unsupported);unknown.empty();}
    part=finishFrame();
    require(!part.integrity.proof.complete() && part.integrity.proof.counts.unknown==1,
        "safe-empty marker cannot erase explicit unknown source work");
    std::array<uint8_t,1600> bytes{};
    previewObserveDisplayGamma(reinterpret_cast<uint8_t*>(1),16,false);
    part=finishFrame();
    require(!part.integrity.proof.complete() && part.integrity.proof.counts.rejected==1,
        "real snapshot failure before command allocation is counted");
    previewObserveDisplayGamma(bytes.data(),16,false);
    previewObserveDisplayGamma(bytes.data(),16,false);
    part=finishFrame();
    require(part.integrity.proof.complete() && part.integrity.proof.counts.accepted==1 &&
        part.integrity.proof.counts.safeEmpty==1,"unchanged retained gamma is a proved equivalent empty update");
    SceneWorkPool workers(2);
    std::array<unsigned,8> recovered{};
    const std::array<unsigned,8> expected{3,4,7,12,19,28,39,52};
    {
        PreviewCaptureScope capture;
        const bool first=workers.run(8,1,[&](size_t first,size_t end) {
            for(size_t i=first;i<end;++i)recovered[i]=999;
            return false;
        });
        require(!first,"worker failure negative control");
        // The complete serial retry overwrites every possibly partial result.
        for(unsigned i=0;i<recovered.size();++i)recovered[i]=i*i+3;
        if(recovered==expected)capture.accepted(true);
    }
    part=finishFrame();
    require(recovered==expected && part.integrity.proof.complete() && part.integrity.proof.counts.attempted==1 &&
        part.integrity.proof.counts.accepted==1 && part.integrity.proof.counts.fallback==1,
        "recovered source work has one equivalent fallback outcome");
}
void streamingParts() {
    std::exception_ptr failure;
    std::thread producer([&] {
        try {
            std::array<uint8_t,1600> bytes{};
            for(unsigned i=1;i<=520;++i) {
                bytes[16]=uint8_t((i*64)>>8);bytes[17]=uint8_t(i*64);
                previewObserveDisplayGamma(bytes.data(),16,false);
            }
            previewEndFrame();
        }catch(...){failure=std::current_exception();}
    });
    FrameIntegrityReceipt receipt;
    FrameLifecycleReceipt lifecycleReceipt;
    std::vector<SimpleMesh> meshes;
    unsigned parts=0;bool last=false,partialOutstanding=false;
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
    while(!last && std::chrono::steady_clock::now()<deadline) {
        PreviewFramePart part;
        if(!takePreviewFrame(meshes,2,&part))continue;
        receipt.accept(part.integrity,part.first,part.last);
        lifecycleReceipt.accept(part.lifecycle,part.first,part.last);
        if(!part.last)partialOutstanding|=part.integrity.proof.counts.outstanding>0;
        last=part.last;++parts;
    }
    if(!last)setPreviewFrameBackpressure(false);
    producer.join();
    if(failure)std::rethrow_exception(failure);
    require(last && parts==2 && partialOutstanding,"actual512-command boundary retains pending capture ticket");
    const auto proof=receipt.snapshot();
    require(proof.complete() && proof.counts.attempted==520 && proof.counts.accepted==520 &&
        !proof.counts.outstanding,"final producer packet completes all streamed source outcomes");
    if(frameLifecycleSource().enabled()) {
        const auto scope=lifecycleReceipt.snapshot();
        require(scope.observationScopeVersion==1 && scope.preWaitCandidatesUsed==2 &&
            !scope.postWaitFallbacks && !scope.postWaitFallbackReasons,
            "Streamed cumulative observation provenance is not summed again or invalidated by consumer recycling");
    }
}
GuestLifecycleSnapshot readyLifecycle() {
    GuestLifecycleSnapshot guest;
    guest.application=0x90000000;guest.client=0x90100000;guest.localPlayerId=7;
    guest.applicationKnown=guest.clientKnown=guest.playerReady=true;
    return guest;
}
void waitForPublishers(size_t count) {
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    while(previewLifecycleQueueDiagnostic().waitingPublishers<count && std::chrono::steady_clock::now()<deadline)
        std::this_thread::yield();
    require(previewLifecycleQueueDiagnostic().waitingPublishers>=count,"Real queue publisher did not reach frozen-candidate wait");
}
struct ReleasePublishers {
    std::vector<std::thread>& threads;
    ~ReleasePublishers() {
        if(std::any_of(threads.begin(),threads.end(),[](auto& t){return t.joinable();}))
            setPreviewFrameBackpressure(false);
        for(auto& thread:threads)if(thread.joinable())thread.join();
    }
};
void guardedLifecycleQueue() {
    FrameLifecycleDetail::NonwrappingGeneration saturation{UINT64_MAX-1};
    saturation.mutate();require(saturation.value==UINT64_MAX&&!saturation.exhausted,"Generation reaches its final unique value");
    saturation.mutate();saturation.mutate();
    require(saturation.value==UINT64_MAX&&saturation.exhausted,"Generation exhaustion is sticky and cannot wrap to an ABA match");
    auto& source=frameLifecycleSource();source.enable(true);
    unsigned gammaSerial=700;
    auto appendGamma=[&] {
        std::array<uint8_t,1600> bytes{};const auto value=++gammaSerial*64;
        bytes[16]=uint8_t(value>>8);bytes[17]=uint8_t(value);
        previewObserveDisplayGamma(bytes.data(),16,false);
    };
    enum class Mutation {none,append,safeEmpty,rejected,videoOnly,configuration,epoch,enableAba};
    for(auto mutation:{Mutation::none,Mutation::append,Mutation::safeEmpty,Mutation::rejected,
                       Mutation::videoOnly,Mutation::configuration,Mutation::epoch,Mutation::enableAba}) {
        source.publish(readyLifecycle());previewEndFrame(); // Occupy the real ready slot.
        source.publish(readyLifecycle());appendGamma();
        const auto frozen=source.read();
        std::exception_ptr failure;
        std::vector<std::thread> threads;
        ReleasePublishers release{threads};
        threads.emplace_back([&]{try{previewEndFrame();}catch(...){failure=std::current_exception();}});
        waitForPublishers(1);
        auto future=readyLifecycle();future.updating=future.preloading=true;
        if(mutation==Mutation::enableAba){source.enable(false);source.enable(true);}
        source.publish(future);
        switch(mutation) {
        case Mutation::none:case Mutation::enableAba:break;
        case Mutation::append:appendGamma();break;
        case Mutation::safeEmpty:{PreviewCaptureScope scope;scope.empty();break;}
        case Mutation::rejected:{PreviewCaptureScope scope;scope.rejected(FrameIntegrityReason::missingInput);break;}
        case Mutation::videoOnly:previewObserveVideo(nullptr,0,2);break;
        case Mutation::configuration:setPreviewFrameBackpressure(true,false);break;
        case Mutation::epoch:setFrameIntegrityCollectionEnabled(false);break;
        }
        std::vector<SimpleMesh> commands;PreviewFramePart previous,part;
        require(takePreviewFrame(commands,0,&previous),"Previous owned ready packet wakes waiting producer");
        threads.front().join();if(failure)std::rethrow_exception(failure);
        require(takePreviewFrame(commands,0,&part)&&part.first&&part.last,"Actual guarded packet remains complete and ordered");
        require(commands.size()==(mutation==Mutation::append?2u:1u)&&commands[0].displayGamma,
            "Lifecycle scope selection cannot omit or replace actual queued payloads");
        const auto life=part.lifecycle;
        require(life.observationScopeVersion==1,"Packet records explicit observation scope provenance");
        if(mutation==Mutation::none) {
            require(life.preWaitCandidatesUsed==1&&!life.postWaitFallbacks&&!life.postWaitFallbackReasons&&
                life.lastSequence==frozen.guest.sequence&&life.completedSequence==frozen.completedSequence&&life.ready(),
                "Unchanged packet must not borrow the future update/loading state observed during backpressure");
        } else {
            require(!life.preWaitCandidatesUsed&&life.postWaitFallbacks==1&&life.postWaitFallbackReasons&&
                life.lastSequence==source.read().guest.sequence&&!life.ready(),
                "Mutated packet retains exact conservative post-wait lifecycle rather than stale readiness");
            const auto expected=mutation==Mutation::epoch?PreviewLifecycleScopeFallback::epochChanged:
                mutation==Mutation::enableAba?PreviewLifecycleScopeFallback::configurationChanged:
                PreviewLifecycleScopeFallback::contentChanged;
            require(life.postWaitFallbackReasons&uint64_t(expected),"Actual source mutation carries its guard reason");
        }
        require(part.integrity.proof.counts.attempted==(mutation==Mutation::append||mutation==Mutation::safeEmpty||mutation==Mutation::rejected?2u:1u),
            "Observation changes preserve every actual source intent");
        require(part.integrity.proof.complete()==(mutation!=Mutation::rejected),"Scope fallback cannot repair or damage original source outcomes");
        if(mutation==Mutation::videoOnly)require(!life.videoProvenanceKnown,"Video-only evidence cannot disappear without a command append");
        if(mutation==Mutation::safeEmpty)require(part.integrity.proof.counts.safeEmpty==1,"No-vector safe-empty mutation retains its outcome");
        if(mutation==Mutation::rejected)require(part.integrity.proof.counts.rejected==1&&part.integrity.proof.reasons,"Rejected source remains rejected");
        if(mutation==Mutation::epoch)setFrameIntegrityCollectionEnabled(true);
        setPreviewFrameBackpressure(true,true);
    }
    // Two real publishers can wait on the same mutable pending frame. The
    // second must not apply its candidate after the first publishes/resets it.
    source.publish(readyLifecycle());previewEndFrame();source.publish(readyLifecycle());appendGamma();
    std::array<std::exception_ptr,2> failures{};
    std::vector<std::thread> threads;ReleasePublishers release{threads};
    for(unsigned i=0;i<2;++i)threads.emplace_back([&,i]{try{previewEndFrame();}catch(...){failures[i]=std::current_exception();}});
    waitForPublishers(2);
    std::vector<SimpleMesh> commands;PreviewFramePart seed;
    require(takePreviewFrame(commands,0,&seed),"Release previous ready slot for two actual publishers");
    std::array<PreviewFramePart,2> parts;
    require(takePreviewFrame(commands,5000,&parts[0])&&commands.size()==1,"First publisher owns queued command");
    require(takePreviewFrame(commands,5000,&parts[1])&&commands.empty(),"Second publisher cannot replay already-published command");
    for(auto& thread:threads)thread.join();for(auto& error:failures)if(error)std::rethrow_exception(error);
    require(parts[0].lifecycle.preWaitCandidatesUsed==1&&
        (parts[1].lifecycle.postWaitFallbackReasons&uint64_t(PreviewLifecycleScopeFallback::identityChanged))&&
        !parts[1].lifecycle.ready(),"Intervening publication/reset must reject stale candidate identity");
    FrameIntegrityReceipt receipt;for(const auto& part:parts)receipt.accept(part.integrity,part.first,part.last);
    require(!receipt.snapshot().complete(),"Guard never repairs the original invalid concurrent-seal protocol");
    source.publish(readyLifecycle());streamingParts();
    source.enable(false);
}
void lateAndCancellation() {
    PreviewCaptureScope late;
    auto part=finishFrame();
    require(!part.integrity.proof.complete() && part.integrity.proof.counts.outstanding==1,
        "sealing with outstanding capture fails closed");
    for(unsigned i=0;i<3;++i) {
        part=finishFrame();
        require(!part.integrity.proof.complete() && !part.integrity.proof.known,
            "old unresolved capture remains unsafe across subsequent frames");
    }
    late.accepted();late.finish();
    part=finishFrame();
    require(!part.integrity.proof.complete(),"late successful capture cannot repair sealed/current proof");
    {PreviewCaptureScope fresh;fresh.accepted();}
    part=finishFrame();
    require(part.integrity.proof.complete(),"fresh frame recovers only after old capture resolves");
    {PreviewCaptureScope accepted;accepted.accepted();}
    setFrameIntegrityCollectionEnabled(false);
    setPreviewFrameBackpressure(false);
    part=finishFrame();
    require(!part.integrity.proof.complete() && part.integrity.proof.cancelled,
        "shutdown/cancellation cannot qualify the unfinished producer frame");
}
void disabledCollection() {
    std::array<uint8_t,1600> bytes{};
    bytes[16]=0x37;bytes[17]=0xc0;
    std::vector<SimpleMesh> disabled,enabled;
    setFrameIntegrityCollectionEnabled(false);
    previewObserveDisplayGamma(bytes.data(),16,false);
    const auto off=finishFrame(&disabled);
    require(!off.integrity.proof.epoch && !off.integrity.proof.known &&
        !off.integrity.proof.cancelled && !off.integrity.proof.counts.attempted && disabled.size()==1 &&
        disabled[0].displayGamma,"ordinary epoch0 still queues real payload without cancellation");
    bytes[16]^=0x40;previewObserveDisplayGamma(bytes.data(),16,false);finishFrame();
    bytes[16]^=0x40;
    setFrameIntegrityCollectionEnabled(true);
    previewObserveDisplayGamma(bytes.data(),16,false);
    const auto on=finishFrame(&enabled);
    require(on.integrity.proof.complete() && enabled.size()==1 && enabled[0].displayGamma &&
        *enabled[0].displayGamma==*disabled[0].displayGamma,
        "enabling completeness changes evidence only, not actual captured command/payload");
}
}
int main() {
    try {
        setFrameIntegrityCollectionEnabled(true);
        enableEnginePreview();setPreviewFrameBackpressure(true,true);
        outcomes();streamingParts();guardedLifecycleQueue();disabledCollection();lateAndCancellation();
        setFrameIntegrityCollectionEnabled(false);setPreviewFrameBackpressure(false);
        std::puts("Source completeness producer contracts passed");return 0;
    }catch(const std::exception& error) {
        setFrameIntegrityCollectionEnabled(false);setPreviewFrameBackpressure(false);
        std::fprintf(stderr,"Source completeness producer: %s\n",error.what());return 1;
    }
}
