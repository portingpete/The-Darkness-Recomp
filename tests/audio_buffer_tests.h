#pragma once
#include <atomic>
#include <future>
#if !defined(DARK_AUDIO_SHUTDOWN_CONTRACT_ONLY)
#include "audio_pcm_tap_tests.h"
#include "audio_pcm_storage_tests.h"

// A gated real-sink probe distinguishes prefill and actual source starvation
// from the weaker condition that submitted/completed counters keep increasing.
static HANDLE gAudioContinuityEntered = nullptr;
static HANDLE gAudioContinuityRelease = nullptr;
static std::atomic<uint32_t> gAudioContinuityGateCall{0xffffffffu};
static std::atomic<uint32_t> gAudioContinuityCalls{0};
static std::atomic<uint32_t> gAudioContinuityStatus{0};
static std::atomic<uint64_t> gAudioContinuityFirstSubmitMs{0};
static uint32_t gAudioContinuityOut = 0;
static uint32_t gAudioContinuityPCM = 0;

static PPC_FUNC(audioContinuityProbe) {
    if (gAudioContinuityCalls.load() == gAudioContinuityGateCall.load()) {
        SetEvent(gAudioContinuityEntered);
        WaitForSingleObject(gAudioContinuityRelease, 5000);
    }
    if (gAudioContinuityCalls.load() == 0) gAudioContinuityFirstSubmitMs.store(GetTickCount64());
    const uint32_t status = AudioRenderDriver::instance().submitFrame(
        memory->read32(gAudioContinuityOut), gAudioContinuityPCM);
    if (status) gAudioContinuityStatus.store(status);
    gAudioContinuityCalls.fetch_add(1);
    ctx.r3.u64 = 0;
}

static void testAudioContinuity() {
    verifyAudioPcmConversion(check, audioConvertPlanarBEFloat);
    verifyAudioPcmQueue(check);
    puts("PCM bit-preserving unaligned conversion and bounded ring ownership/rejection/reuse passed.");
    auto& driver = AudioRenderDriver::instance();
    auto* base = memory->base();
    auto* original = PPC_LOOKUP_FUNC(base, PPC_CODE_BASE);
    uint32_t token = 0;
    gAudioContinuityOut = memory->allocate(4);
    gAudioContinuityPCM = memory->allocate(kAudioSubmitBytes);
    gAudioContinuityEntered = CreateEvent(nullptr, TRUE, FALSE, nullptr);
    gAudioContinuityRelease = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    auto cleanup = [&] {
        if (gAudioContinuityRelease) SetEvent(gAudioContinuityRelease);
        if (token) driver.unregisterClient(token);
        PPC_LOOKUP_FUNC(base, PPC_CODE_BASE) = original;
        if (gAudioContinuityEntered) CloseHandle(gAudioContinuityEntered);
        if (gAudioContinuityRelease) CloseHandle(gAudioContinuityRelease);
        gAudioContinuityEntered = gAudioContinuityRelease = nullptr;
        if (gAudioContinuityOut) memory->release(gAudioContinuityOut);
        if (gAudioContinuityPCM) memory->release(gAudioContinuityPCM);
        gAudioContinuityOut = gAudioContinuityPCM = 0;
    };
    auto waitFor = [&](auto predicate) {
        const uint64_t deadline = GetTickCount64() + 5000;
        while (!predicate(driver.counters())) {
            if (GetTickCount64() >= deadline) return false;
            Sleep(2);
        }
        return true;
    };
    try {
        check(gAudioContinuityOut && gAudioContinuityPCM && gAudioContinuityEntered && gAudioContinuityRelease,
              "Audio continuity fixture allocation failed");
        memset(base + gAudioContinuityPCM, 0, kAudioSubmitBytes);
        gAudioContinuityCalls.store(0);
        gAudioContinuityStatus.store(0);
        gAudioContinuityFirstSubmitMs.store(0);
        gAudioContinuityGateCall.store(kAudioPrefillBuffers - 1);
        PPC_LOOKUP_FUNC(base, PPC_CODE_BASE) = audioContinuityProbe;
        const auto before = driver.counters();
        const uint32_t status = driver.registerClient(PPC_CODE_BASE, 0, gAudioContinuityOut);
        if (status) {
            printf("Audio continuity real-sink probe skipped: device unavailable 0x%08X.\n", status);
            cleanup();
            return;
        }
        token = memory->read32(gAudioContinuityOut);
        check(WaitForSingleObject(gAudioContinuityEntered, 5000) == WAIT_OBJECT_0,
              "Audio prefill callback did not reach gate");
        const auto priming = driver.counters();
        // A very slow test host may already have expired the independent timer.
        // Before its deadline the partial prefill must remain untouched.
        if (GetTickCount64() - gAudioContinuityFirstSubmitMs.load() < kAudioPrefillDeadlineMs) {
            check(!priming.playbackStarted && priming.queuedBuffers == kAudioPrefillBuffers - 1 &&
                  priming.queuedFrames == uint64_t(kAudioPrefillBuffers - 1) * kAudioFramesPerSubmit &&
                  priming.buffersCompleted == before.buffersCompleted,
                  "Audio consumed partial prefill before the startup deadline");
            check(priming.starvationPasses == before.starvationPasses,
                  "Stopped prefill was incorrectly counted as source starvation");
        }
        // Do not release the producer. Sparse queued audio must start/drain on
        // the deadline even though the next guest callback is still blocked.
        check(waitFor([&](const AudioDriverCounters& c) {
                  return c.playbackStarted && c.queuedBuffers == 0 &&
                         c.buffersCompleted == before.buffersCompleted + kAudioPrefillBuffers - 1;
              }), "Sparse prefill deadlocked behind a blocked guest callback");
        SetEvent(gAudioContinuityRelease);
        check(waitFor([&](const AudioDriverCounters& c) {
                  return c.playbackStarted && c.buffersCompleted >= before.buffersCompleted + 16;
              }), "Prefilled audio never started/completed");

        // Hold the producer while the device runs. All queued PCM must complete
        // without any producer-side lock or a new submission to release it.
        ResetEvent(gAudioContinuityEntered);
        gAudioContinuityGateCall.store(gAudioContinuityCalls.load() + kAudioPrefillBuffers);
        check(WaitForSingleObject(gAudioContinuityEntered, 5000) == WAIT_OBJECT_0,
              "Running producer did not reach starvation gate");
        const auto held = driver.counters();
        check(waitFor([&](const AudioDriverCounters& c) {
                  return c.queuedBuffers == 0 && c.starvationPasses > held.starvationPasses &&
                         c.starvationBytes > held.starvationBytes;
              }), "Drained source was not reported as starvation");
        const auto starved = driver.counters();
        check(starved.deviceErrors == held.deviceErrors,
              "Source shortage was incorrectly reported as an HRESULT error");
        SetEvent(gAudioContinuityRelease);
        check(waitFor([&](const AudioDriverCounters& c) {
                  return c.buffersCompleted >= starved.buffersCompleted + 16 && c.queuedBuffers > 0;
              }), "Producer lost batched completion credits after starvation");
        check(gAudioContinuityStatus.load() == 0, "Continuity probe submission failed");
        puts("Audio prefill retained PCM; forced source starvation measured separately from errors; stream resumed.");
    } catch (...) {
        cleanup();
        throw;
    }
    cleanup();
}

static void testAudioBufferRegions(uint32_t token, uint32_t planar) {
    auto& driver = AudioRenderDriver::instance();
    auto* base = memory->base();
    const uint32_t storage = memory->allocate(3 * 4096);
    check(storage != 0, "Audio span fixture allocation failed");
    const uint32_t samples = storage + 2048;
    memcpy(base + samples, base + planar, kAudioSubmitBytes);
    std::vector<float> expected(kAudioChannels * kAudioFramesPerSubmit);
    audioConvertPlanarBEFloat(base + planar, expected.data());
    try {
        for (DWORD protection : {PAGE_READONLY, PAGE_EXECUTE_READ, PAGE_EXECUTE_READWRITE}) {
            DWORD previous;
            check(VirtualProtect(base + storage + 4096, 4096, protection, &previous) != 0,
                  "Readable audio region setup failed");
            check(driver.submitFrame(token, samples) == 0,
                  "Audio rejected a fully readable PCM buffer spanning memory regions");
            std::vector<float> actual;
            check(audioDriverPeekLastSubmitted(actual) && actual == expected,
                  "Audio region boundary changed submitted PCM samples");
        }
        const auto before = driver.counters();
        for (DWORD protection : {DWORD(PAGE_NOACCESS), DWORD(PAGE_READWRITE | PAGE_GUARD)}) {
            DWORD previous;
            check(VirtualProtect(base + storage + 4096, 4096, protection, &previous) != 0,
                  "Inaccessible audio region setup failed");
            check(driver.submitFrame(token, samples) == 0xC000000Du,
                  "Audio accepted PCM spanning an inaccessible region");
            MEMORY_BASIC_INFORMATION info{};
            check(VirtualQuery(base + storage + 4096, &info, sizeof(info)) &&
                      info.Protect == protection,
                  "Audio submission touched the inaccessible region");
        }
        check(driver.submitFrame(token, 0xfffff800u) == 0xC000000Du,
              "Audio accepted PCM wrapping the guest address space");
        check(driver.counters().framesSubmitted == before.framesSubmitted,
              "Rejected audio spans queued partial frames");
    } catch (...) {
        memory->release(storage);
        throw;
    }
    check(memory->release(storage), "Audio span fixture cleanup failed");
    puts("Audio accepts complete readable spans across regions and rejects guarded spans before conversion.");
}
#endif

// Model the original callback's manually released critical section: a teardown
// must not manufacture a guest status or unwind past its normal Leave path.
struct AudioShutdownAdmissionProbe {
    HANDLE entered=nullptr,release=nullptr;
    CRITICAL_SECTION originalSection{};
    uint32_t output=0,pcm=0,mask=0,gate=0;
    std::atomic<uint32_t> calls{0},normalReturns{0},submitError{0};
    std::atomic<uint32_t> badToken{UINT32_MAX},badSpan{UINT32_MAX},volume{UINT32_MAX},selfUnregister{UINT32_MAX};
};
static AudioShutdownAdmissionProbe* gAudioShutdownAdmission=nullptr;
static PPC_FUNC(audioShutdownAdmissionCallback) {
    auto& s=*gAudioShutdownAdmission;auto& driver=AudioRenderDriver::instance();
    EnterCriticalSection(&s.originalSection);
    const auto token=memory->read32(s.output);
    if(s.calls.load()==s.gate) {
        SetEvent(s.entered);
        if(WaitForSingleObject(s.release,5000)!=WAIT_OBJECT_0)s.submitError.store(0xffffffffu);
        s.badToken.store(driver.submitFrame(token^0x00100000u,s.pcm));
        s.badSpan.store(driver.submitFrame(token,0xfffff800u));
        s.volume.store(audioDriverVoiceCategoryVolumeChangeMask(token,s.mask));
        s.selfUnregister.store(driver.unregisterClient(token));
    }
    const auto status=driver.submitFrame(token,s.pcm);
    if(status)s.submitError.store(status);
    s.calls.fetch_add(1);
    LeaveCriticalSection(&s.originalSection);
    s.normalReturns.fetch_add(1);
    ctx.r3.u64=0;
}
static void testAudioShutdownAdmission() {
    auto& driver=AudioRenderDriver::instance();auto* base=memory->base();
    auto* original=PPC_LOOKUP_FUNC(base,PPC_CODE_BASE);
    const auto output=memory->allocate(4),pcm=memory->allocate(kAudioSubmitBytes),mask=memory->allocate(4);
    check(output&&pcm&&mask,"Audio shutdown fixture allocations");
    memset(PPCGuestPointer(base,pcm),0,kAudioSubmitBytes);
    try {
        // First-submit exercises timer rearming during close; running-submit
        // exercises a real prefilled voice. Both supported terminal owners run.
        for(bool ownerShutdown:{false,true})for(unsigned gate:{0u,kAudioPrefillBuffers}) {
            AudioShutdownAdmissionProbe state;state.output=output;state.pcm=pcm;state.mask=mask;state.gate=gate;
            InitializeCriticalSection(&state.originalSection);
            state.entered=CreateEvent(nullptr,TRUE,FALSE,nullptr);state.release=CreateEvent(nullptr,TRUE,FALSE,nullptr);
            if(!state.entered||!state.release) {
                if(state.entered)CloseHandle(state.entered);if(state.release)CloseHandle(state.release);
                DeleteCriticalSection(&state.originalSection);
                check(false,"Audio shutdown gate handles");
            }
            gAudioShutdownAdmission=&state;PPC_LOOKUP_FUNC(base,PPC_CODE_BASE)=audioShutdownAdmissionCallback;
            uint32_t token=0;bool sectionFree=false;
            try {
                memory->write32(mask,0xdeadbeefu);
                check(driver.registerClient(PPC_CODE_BASE,0,output)==0,"Real shutdown audio client registration");
                token=memory->read32(output);
                // Declare future owners BEFORE release guard so every unwind
                // releases the callback before any future destructor can join.
                std::future<uint32_t> closing,alsoClosing;
                struct Release {HANDLE event;~Release(){SetEvent(event);}} release{state.release};
                check(WaitForSingleObject(state.entered,5000)==WAIT_OBJECT_0,"Owning callback reached pre-submit gate");
                const auto before=driver.counters();
                closing=std::async(std::launch::async,[&,token] {
                    if(ownerShutdown){driver.shutdownForMemory(memory);return 0u;}
                    return driver.unregisterClient(token);
                });
                const auto deadline=GetTickCount64()+5000;
                while(driver.counters().workerRunning&&GetTickCount64()<deadline)Sleep(1);
                check(!driver.counters().workerRunning&&closing.wait_for(std::chrono::milliseconds(0))==std::future_status::timeout,
                    "Quiescing must wait for the admitted callback, not retire its resources");
                check(driver.submitFrame(token,pcm)==0xc000000du&&audioDriverVoiceCategoryVolumeChangeMask(token,mask)==0xc000000du&&memory->read32(mask)==0xdeadbeefu,
                    "Foreign/public calls remain rejected during closing without touching PCM/output");
                check(driver.registerClient(PPC_CODE_BASE,0,output)==0x800700aau,"Registration remains serialized while closing");
                alsoClosing=std::async(std::launch::async,[&]{driver.shutdownForMemory(memory);return 0u;});
                check(alsoClosing.wait_for(std::chrono::milliseconds(20))==std::future_status::timeout,"Concurrent closer must retain the same callback/memory owner");
                SetEvent(state.release);
                check(closing.get()==0&&alsoClosing.get()==0,"Both serialized teardown owners complete");
                const auto after=driver.counters();
                sectionFree=TryEnterCriticalSection(&state.originalSection)!=0;
                if(sectionFree)LeaveCriticalSection(&state.originalSection);
                check(state.calls.load()==gate+1&&state.normalReturns.load()==gate+1&&!state.submitError.load()&&
                    state.badToken.load()==0xc000000du&&state.badSpan.load()==0xc000000du&&state.volume.load()==0&&state.selfUnregister.load()==0x800700aau&&memory->read32(mask)==0,
                    "Admitted closing callback must finish real submit/query and normal guest critical-section leave");
                check(after.framesSubmitted==before.framesSubmitted+1&&after.samplesQueued==before.samplesQueued+kAudioFramesPerSubmit&&after.deviceErrors==before.deviceErrors&&
                    !after.workerRunning&&!after.deviceReady,"Final PCM was really queued before exactly-once worker/voice teardown");
                check(sectionFree,"Teardown must not unwind past the original callback lock release");
                check(driver.submitFrame(token,pcm)==0xc000000du&&audioDriverVoiceCategoryVolumeChangeMask(token,mask)==0xc000000du,"Closed/stale token never becomes public success");
                token=0;
            } catch(...) {
                SetEvent(state.release);driver.shutdownForMemory(memory);
                if(state.entered)CloseHandle(state.entered);if(state.release)CloseHandle(state.release);
                if(!sectionFree){sectionFree=TryEnterCriticalSection(&state.originalSection)!=0;if(sectionFree)LeaveCriticalSection(&state.originalSection);}
                if(sectionFree)DeleteCriticalSection(&state.originalSection);
                throw;
            }
            CloseHandle(state.entered);CloseHandle(state.release);DeleteCriticalSection(&state.originalSection);
            gAudioShutdownAdmission=nullptr;
        }
    } catch(...) {
        driver.shutdownForMemory(memory);gAudioShutdownAdmission=nullptr;PPC_LOOKUP_FUNC(base,PPC_CODE_BASE)=original;
        memory->release(output);memory->release(pcm);memory->release(mask);throw;
    }
    PPC_LOOKUP_FUNC(base,PPC_CODE_BASE)=original;memory->release(output);memory->release(pcm);memory->release(mask);
    puts("Audio quiesce preserves admitted real submits/normal callback returns, foreign rejection, timer lifetime and serialized teardown.");
}
