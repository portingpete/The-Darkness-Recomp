#include "stall_profiler_lock.h"
#include "audio_driver.h"
#include "stall_profiler.h"
#include "audio_pcm_tap.h"
#include "audio_resampler_trace.h"
#include "audio_output_headroom.h"
#include "audio_pcm_convert.h"
#include "audio_pcm_storage.h"
#include "runtime.h"
#include "renderer/engine/engine_performance.h"
#include "ppc_recomp_shared.h"
#include <xaudio2.h>
#include <ks.h>
#include <ksmedia.h>
#include <avrt.h>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <vector>

namespace DarkRecomp::Native {
namespace {
constexpr uint32_t kWorkerStackSize = 0x10000u;
constexpr uint32_t kMaxQueued = kAudioMaxQueuedBuffers;
constexpr int kInitialCredits = int(kAudioPrefillBuffers);
// Retry an empty guest callback at most once per PCM quantum (rounded up).
constexpr DWORD kNoSubmitRetryMs = (1000 * kAudioFramesPerSubmit + kAudioRateHz - 1) / kAudioRateHz;
constexpr uint32_t kTokenBase = 0x44400000u;
constexpr uint32_t kTokenGenMask = 0xFFFFFu;
constexpr uint32_t kBusyHresult = 0x800700AAu;
constexpr uint32_t kBadHandle = 0xC000000Du;
constexpr uint32_t kNoMemory = 0xC0000017u;

struct AudioComScope {
    HRESULT hr = S_OK;
    bool mine = false;
    AudioComScope() {
        hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        mine = SUCCEEDED(hr);
    }
    ~AudioComScope() {
        if (mine) CoUninitialize();
    }
};

// The worker owns its MMCSS enrollment and teardown. Dynamic loading avoids a
// new shared build dependency and permits a thread-priority fallback.
struct AudioSchedulingScope {
    HMODULE module = LoadLibraryExW(L"avrt.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    using Register = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);
    using Revert = BOOL(WINAPI*)(HANDLE);
    Revert revert = nullptr;
    HANDLE task = nullptr;
    AudioSchedulingScope() {
        if (module) {
            auto enroll = reinterpret_cast<Register>(GetProcAddress(module, "AvSetMmThreadCharacteristicsW"));
            revert = reinterpret_cast<Revert>(GetProcAddress(module, "AvRevertMmThreadCharacteristics"));
            DWORD taskIndex = 0;
            if (enroll && revert) task = enroll(L"Audio", &taskIndex);
        }
        if (!task) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    }
    ~AudioSchedulingScope() {
        if (task) revert(task);
        if (module) FreeLibrary(module);
    }
};

bool audioGuestSpan(Memory* owner, uint32_t address, uint32_t bytes, bool writable = false) {
    if (!owner || !bytes || uint64_t(address) + bytes > PPC_MEMORY_SIZE) return false;
    uint8_t* base = owner->base();
    if (!base) return false;
    uint64_t cursor = address, end = cursor + bytes;
    // A PCM frame may span regions with different, still readable protections.
    // Validate the complete span before conversion or any guest output write.
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION info{};
        if (!engineProfileVirtualQuery(EnginePhase::queryAudio, PPCGuestPointer(base, uint32_t(cursor)), &info, sizeof(info)) || info.State != MEM_COMMIT ||
            (info.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
        const DWORD protection = info.Protect & 0xFFu;
        const bool canWrite = protection == PAGE_READWRITE || protection == PAGE_WRITECOPY ||
                              protection == PAGE_EXECUTE_READWRITE || protection == PAGE_EXECUTE_WRITECOPY;
        if (writable ? !canWrite : !(canWrite || protection == PAGE_READONLY || protection == PAGE_EXECUTE_READ))
            return false;
        const uint64_t next = cursor + (static_cast<const uint8_t*>(info.BaseAddress) + info.RegionSize - PPCGuestPointer(base, uint32_t(cursor)));
        if (next <= cursor) return false;
        cursor = next < end ? next : end;
    }
    return true;
}
bool audioGuestWritable(Memory* owner, uint32_t address, uint32_t bytes) {
    return audioGuestSpan(owner, address, bytes, true);
}
}  // namespace

void audioConvertPlanarBEFloat(const uint8_t* planarBE, float* interleavedOut) {
    audioConvertPlanarBEFloatSamples(planarBE, interleavedOut);
}

struct AudioRenderDriver::Impl {
    struct Client;
    struct ClientVoiceCallback : public IXAudio2VoiceCallback {
        Client* client = nullptr;
        void STDMETHODCALLTYPE OnBufferEnd(void* /*context*/) noexcept override;
        void STDMETHODCALLTYPE OnVoiceProcessingPassStart(UINT32 bytesRequired) noexcept override;
        void STDMETHODCALLTYPE OnVoiceProcessingPassEnd() noexcept override {}
        void STDMETHODCALLTYPE OnStreamEnd() noexcept override {}
        void STDMETHODCALLTYPE OnBufferStart(void*) noexcept override {}
        void STDMETHODCALLTYPE OnLoopEnd(void*) noexcept override {}
        void STDMETHODCALLTYPE OnVoiceError(void*, HRESULT) noexcept override;
    };
    struct Client {
        uint32_t token = 0;
        Memory* owner = nullptr;
        uint32_t guestCallback = 0;
        uint32_t argCell = 0;
        uint32_t workerAlloc = 0;
        DWORD workerThreadId = 0;
        HANDLE thread = nullptr;
        HANDLE nullSinkThread = nullptr;
        HANDLE stopEvent = nullptr;
        HANDLE creditEvent = nullptr;
        HANDLE readyEvent = nullptr;
        HANDLE startEvent = nullptr;
        HANDLE nullSinkStartEvent = nullptr;
        PTP_TIMER startupTimer = nullptr;
        HRESULT readyStatus = E_FAIL;
        DispatcherCancellation cancellation;
        IXAudio2SourceVoice* voice = nullptr;
        bool usingNullSink = false;
        ClientVoiceCallback voiceCb;
        PPCContext workerCtx{};
        std::atomic<bool> active{false};
        // Driver-mutex protected capability for exactly one admitted original
        // callback. Quiescing revokes new/public calls, not this callback's
        // token/voice/memory before its normal return and original lock leave.
        bool callbackAdmitted = false;
        std::atomic<HRESULT> voiceError{S_OK};
        std::atomic<uint32_t> volumeChangeMask{0};
        // PCM ownership uses the driver mutex; device callbacks never touch it.
        AudioPcmQueue queued;
        std::atomic<uint64_t> completedSeq{0};
        uint64_t reclaimed = 0;
        std::atomic<uint64_t> submittedSeq{0};
        uint64_t workerSubmissions = 0; // Only the owning callback thread writes/reads this.
        int credits = kInitialCredits;
        uint64_t creditedCompletions = 0; // Worker-owned, like credits.
        uint32_t startupCallbacks = 0;
        std::atomic<bool> startupCallbacksSpent{false};
        std::atomic<bool> playbackStarted{false};
        std::atomic<bool> workerMmcss{false};
        AudioPcmFrame lastSubmitted;
        bool hasLastSubmitted = false;
        AudioPcmTap pcmTap;
    };

    std::mutex mutex;
    std::condition_variable closingDone;
    IXAudio2* engine = nullptr;
    IXAudio2MasteringVoice* master = nullptr;
    bool nullSink = false;
    bool muted = false;
    CO_MTA_USAGE_COOKIE mtaCookie = nullptr;
    std::shared_ptr<Client> active;
    std::shared_ptr<Client> closing;
    uint32_t nextGen = 1;

    std::atomic<uint64_t> callbacks{0};
    std::atomic<uint64_t> framesSubmitted{0};
    std::atomic<uint64_t> samplesQueued{0};
    std::atomic<uint64_t> completed{0};
    std::atomic<uint64_t> deviceErrors{0};
    std::atomic<uint64_t> starvationPasses{0};
    std::atomic<uint64_t> starvationBytes{0};
    std::atomic<uint64_t> maxCallbackMicros{0};
    std::atomic<uint64_t> callbacksWithoutSubmit{0};
    std::atomic<int32_t> lastHresult{0};
};

namespace {
AudioRenderDriver::Impl gDriver;
std::atomic<HRESULT> nextStartupError{S_OK};

// Caller holds gDriver.mutex. Foreign/stale calls keep the original rejection
// during close; only the already-admitted owning callback can finish real work.
AudioRenderDriver::Impl::Client* audioClientForCall(uint32_t token) {
    auto* client = gDriver.active.get();
    if (client && client->active.load(std::memory_order_acquire) && token == client->token)
        return client;
    client = gDriver.closing.get();
    if (client && token == client->token && client->callbackAdmitted &&
        currentContext == &client->workerCtx && GetCurrentThreadId() == client->workerThreadId)
        return client;
    return nullptr;
}

class AudioCallbackAdmission {
    AudioRenderDriver::Impl::Client* admitted_ = nullptr;
public:
    explicit AudioCallbackAdmission(AudioRenderDriver::Impl::Client* client) {
        auto lock = StallProfiler::lock(gDriver.mutex, "audio-driver-mutex");
        if (gDriver.active.get() == client && client->active.load(std::memory_order_acquire) &&
            !client->callbackAdmitted) {
            client->callbackAdmitted = true;
            admitted_ = client;
        }
    }
    explicit operator bool() const noexcept { return admitted_ != nullptr; }
    AudioCallbackAdmission(const AudioCallbackAdmission&) = delete;
    AudioCallbackAdmission& operator=(const AudioCallbackAdmission&) = delete;
    ~AudioCallbackAdmission() {
        if (!admitted_) return;
        auto lock = StallProfiler::lock(gDriver.mutex, "audio-driver-mutex");
        admitted_->callbackAdmitted = false;
    }
};

void audioNoteError(HRESULT hr) {
    gDriver.deviceErrors++;
    gDriver.lastHresult = int32_t(hr);
}

void audioReclaimCompleted(AudioRenderDriver::Impl::Client* client) {
    // Caller holds gDriver.mutex. The device publishes completion after it is
    // finished with the PCM; no callback accesses this container.
    uint64_t done = client->completedSeq.load(std::memory_order_acquire);
    while (!client->queued.empty() && client->reclaimed < done) {
        client->queued.pop_front();
        client->reclaimed++;
    }
}

// Caller holds gDriver.mutex. Sparse/deferred clients must still drain even if
// they submit fewer frames than their initial callback budget.
HRESULT audioStartIfReady(AudioRenderDriver::Impl::Client* client, bool deadlineExpired = false) {
    if (client->playbackStarted.load(std::memory_order_acquire) || client->queued.empty()) return S_OK;
    if (!deadlineExpired && client->queued.size() < kAudioPrefillBuffers &&
        !client->startupCallbacksSpent.load(std::memory_order_acquire)) return S_OK;
    client->playbackStarted.store(true, std::memory_order_release);
    if (client->usingNullSink) {
        if (client->nullSinkStartEvent) SetEvent(client->nullSinkStartEvent);
        return S_OK;
    }
    const HRESULT hr = client->voice->Start(0);
    if (FAILED(hr)) {
        client->playbackStarted.store(false, std::memory_order_release);
        client->voiceError.store(hr, std::memory_order_release);
        audioNoteError(hr);
    }
    return hr;
}

// Independent of the guest producer: a callback may wait for work that needs
// the first submitted PCM to play. Never leave that sparse prefill stopped.
void CALLBACK audioStartupDeadline(PTP_CALLBACK_INSTANCE, void* context, PTP_TIMER) {
    auto* client = static_cast<AudioRenderDriver::Impl::Client*>(context);
    auto lock = StallProfiler::lock(gDriver.mutex, "audio-driver-mutex");
    if (gDriver.active.get() != client || !client->active.load(std::memory_order_acquire) ||
        client->voiceError.load(std::memory_order_acquire) != S_OK ||
        client->playbackStarted.load(std::memory_order_acquire)) return;
    const HRESULT hr = audioStartIfReady(client, true);
    fprintf(stderr, "[Audio] startup prefill deadline=%ums queued=%zu started=%u hr=0x%08X\n",
            kAudioPrefillDeadlineMs, client->queued.size(), unsigned(client->playbackStarted.load()), unsigned(hr));
    if (FAILED(hr)) SetEvent(client->creditEvent);
}

// Producer-side diagnostics only, never called on the XAudio2 processing thread.
void audioLogContinuity(AudioRenderDriver::Impl::Client* client) {
    const uint64_t submitted = client->submittedSeq.load(std::memory_order_acquire);
    const uint64_t completed = client->completedSeq.load(std::memory_order_acquire);
    UINT32 buffersQueued = 0;
    uint64_t samplesPlayed = 0;
    UINT32 glitches = 0;
    if (client->voice && gDriver.engine) {
        XAUDIO2_VOICE_STATE state{};
        client->voice->GetState(&state);
        XAUDIO2_PERFORMANCE_DATA perf{};
        gDriver.engine->GetPerformanceData(&perf);
        buffersQueued = state.BuffersQueued;
        samplesPlayed = state.SamplesPlayed;
        glitches = perf.GlitchesSinceEngineStarted;
    } else {
        buffersQueued = submitted > completed ? UINT32(submitted - completed) : 0;
        samplesPlayed = completed * kAudioFramesPerSubmit;
    }
    const uint64_t submittedFrames = submitted * kAudioFramesPerSubmit;
    const uint64_t queuedFrames = submittedFrames > samplesPlayed ? submittedFrames - samplesPlayed : 0;
    fprintf(stderr, "[AudioContinuity] submitted=%llu completed=%llu queuedBuffers=%u queuedMs=%.3f "
                    "starvationPasses=%llu starvationBytes=%llu engineGlitches=%u maxCallbackUs=%llu noSubmit=%llu "
                    "started=%u mmcss=%u prefillBuffers=%u\n",
            submitted, completed, buffersQueued,
            double(queuedFrames) * 1000.0 / kAudioRateHz,
            gDriver.starvationPasses.load(), gDriver.starvationBytes.load(), glitches,
            gDriver.maxCallbackMicros.load(), gDriver.callbacksWithoutSubmit.load(), unsigned(client->playbackStarted.load()),
            unsigned(client->workerMmcss.load()), kAudioPrefillBuffers);
}

void audioLogOutputLevels(const char* label, uint32_t index, const float* levels, uint32_t count) {
    char values[2048]{};
    size_t used = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const int written = snprintf(values + used, sizeof(values) - used, "%s%.9g", i ? "," : "", levels[i]);
        if (written < 0 || size_t(written) >= sizeof(values) - used) break;
        used += size_t(written);
    }
    fprintf(stderr, "[AudioOutput] %s[%u]=%s\n", label, index, values);
}

// Tap-only startup readback, before the guest producer runs. No graph changes.
void audioLogOutputConfiguration(AudioRenderDriver::Impl::Client* client) {
    if (!client->voice || !gDriver.master) {
        fprintf(stderr, "[AudioOutput] silent virtual sink active (no default playback endpoint)\n");
        return;
    }
    XAUDIO2_VOICE_DETAILS source{}, master{};
    client->voice->GetVoiceDetails(&source);
    gDriver.master->GetVoiceDetails(&master);
    DWORD mask = 0;
    const HRESULT maskHr = gDriver.master->GetChannelMask(&mask);
    float sourceGain = 0, masterGain = 0, frequencyRatio = 0;
    client->voice->GetVolume(&sourceGain);
    gDriver.master->GetVolume(&masterGain);
    client->voice->GetFrequencyRatio(&frequencyRatio);
    fprintf(stderr, "[AudioOutput] sourceChannels=%u sourceRate=%u sourceMask=0x%08X "
                    "masterChannels=%u masterRate=%u masterMask=0x%08X maskHr=0x%08X "
                    "sourceGain=%.9g masterGain=%.9g frequencyRatio=%.9g\n",
            source.InputChannels, source.InputSampleRate, 0x3Fu,
            master.InputChannels, master.InputSampleRate, unsigned(mask), unsigned(maskHr),
            sourceGain, masterGain, frequencyRatio);
    constexpr uint32_t kMaxDiagnosticChannels = 64;
    if (source.InputChannels != kAudioChannels || !master.InputChannels ||
        master.InputChannels > kMaxDiagnosticChannels) {
        fprintf(stderr, "[AudioOutput] matrix readback skipped: unsupported diagnostic channel count\n");
        return;
    }
    float sourceLevels[kAudioChannels]{};
    float matrix[kAudioChannels * kMaxDiagnosticChannels]{};
    client->voice->GetChannelVolumes(kAudioChannels, sourceLevels);
    client->voice->GetOutputMatrix(gDriver.master, kAudioChannels, master.InputChannels, matrix);
    audioLogOutputLevels("sourceChannelGains", 0, sourceLevels, kAudioChannels);
    // Mastering voices do not expose per-channel volume. Keep matrix readback
    // in its exact returned order; offsets below count raw coefficients, so
    // diagnostics do not rely on conflicting Get/Set layout documentation.
    const uint32_t count=kAudioChannels*master.InputChannels;
    for(uint32_t offset=0;offset<count;offset+=kMaxDiagnosticChannels)
        audioLogOutputLevels("matrixRaw",offset,matrix+offset,(std::min)(kMaxDiagnosticChannels,count-offset));
}

void audioInvokeGuest(AudioRenderDriver::Impl::Client* client) {
    __try {
        client->workerCtx.r3.u64 = client->argCell;
        PPCSafeIndirect(client->workerCtx, client->owner->base(), client->guestCallback);
        gDriver.callbacks++;
    } __except (GetExceptionCode() == 0xe06d7363 ? EXCEPTION_CONTINUE_SEARCH
                                               : exceptionFilter(GetExceptionInformation())) {
        fflush(stderr);
        ExitProcess(3);
    }
}

DWORD WINAPI audioDriverWorkerMain(void* raw) {
    auto* held = static_cast<std::shared_ptr<AudioRenderDriver::Impl::Client>*>(raw);
    std::shared_ptr<AudioRenderDriver::Impl::Client> client = *held;
    delete held;
    AudioComScope com;
    HRESULT injected = nextStartupError.exchange(S_OK);
    client->readyStatus = FAILED(com.hr) ? com.hr : injected;
    SetEvent(client->readyEvent);
    if (FAILED(client->readyStatus)) return 1;
    HANDLE startupHandles[] = {client->stopEvent, client->startEvent};
    DWORD startupResult;
    {
        StallProfiler::Scope wait(StallProfiler::Section::Wait, "audio-worker-start",
            client->guestCallback, uint32_t(client->workerCtx.lr),
            reinterpret_cast<uintptr_t>(client->startEvent), "host-audio-start-event");
        startupResult = WaitForMultipleObjects(2, startupHandles, FALSE, INFINITE);
    }
    if (startupResult != WAIT_OBJECT_0 + 1)
        return 0;
    AudioSchedulingScope scheduling;
    client->workerMmcss.store(scheduling.task != nullptr, std::memory_order_release);
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    currentContext = &client->workerCtx;
    client->workerCtx.fpscr.loadFromHost();
    setDispatcherCancellation(&client->cancellation);
    for (;;) {
        if (WaitForSingleObject(client->stopEvent, 0) == WAIT_OBJECT_0) break;
        if (client->voiceError.load(std::memory_order_acquire) != S_OK) {
            HANDLE handles[2] = {client->stopEvent, client->creditEvent};
            StallProfiler::Scope wait(StallProfiler::Section::Wait, "audio-worker-error-wait",
                client->guestCallback, uint32_t(client->workerCtx.lr),
                reinterpret_cast<uintptr_t>(client->creditEvent), "host-audio-credit-event");
            WaitForMultipleObjects(2, handles, FALSE, INFINITE);
            continue;
        }
        // Auto-reset events coalesce signals. Harvest the complete sequence so
        // a batch of completions retains every credit without device-side locks.
        const uint64_t completed = client->completedSeq.load(std::memory_order_acquire);
        const uint64_t replenished = uint64_t(client->credits) + completed - client->creditedCompletions;
        client->credits = int(replenished < kMaxQueued ? replenished : kMaxQueued);
        client->creditedCompletions = completed;
        const bool haveCredit = client->credits > 0;
        if (haveCredit) client->credits--;
        if (!haveCredit) {
            client->startupCallbacksSpent.store(true, std::memory_order_release);
            {
                auto lock = StallProfiler::lock(gDriver.mutex, "audio-driver-mutex");
                if (client->active.load(std::memory_order_acquire)) audioStartIfReady(client.get());
            }
            HANDLE handles[2] = {client->stopEvent, client->creditEvent};
            StallProfiler::Scope wait(StallProfiler::Section::Wait, "audio-worker-credit-wait",
                client->guestCallback, uint32_t(client->workerCtx.lr),
                reinterpret_cast<uintptr_t>(client->creditEvent), "host-audio-credit-event");
            WaitForMultipleObjects(2, handles, FALSE, INFINITE);
            continue;
        }
        if (!client->active.load(std::memory_order_acquire)) break;
        LARGE_INTEGER begin{}, end{};
        const uint64_t submittedBefore = client->workerSubmissions;
        QueryPerformanceCounter(&begin);
        try {
            AudioCallbackAdmission admission(client.get());
            if (!admission) break;
            StallProfiler::Scope profile(StallProfiler::Section::Audio, "audio-guest-callback",
                client->guestCallback, uint32_t(client->workerCtx.lr));
            audioInvokeGuest(client.get());
        }
        catch (const DispatcherWaitCancelled&) { break; }
        QueryPerformanceCounter(&end);
        const uint64_t micros = uint64_t(end.QuadPart - begin.QuadPart) * 1000000 / frequency.QuadPart;
        if (micros > gDriver.maxCallbackMicros.load()) gDriver.maxCallbackMicros.store(micros);
        if (client->startupCallbacks < kAudioPrefillBuffers &&
            ++client->startupCallbacks == kAudioPrefillBuffers) {
            client->startupCallbacksSpent.store(true, std::memory_order_release);
            auto lock = StallProfiler::lock(gDriver.mutex, "audio-driver-mutex");
            if (client->active.load(std::memory_order_acquire) &&
                client->voiceError.load(std::memory_order_acquire) == S_OK) audioStartIfReady(client.get());
        }
        if (client->workerSubmissions == submittedBefore) {
            // The guest may return early after its wait/stop event without PCM.
            // Consuming that credit forever progressively shrinks the queue and
            // eventually leaves no completion capable of waking the producer.
            ++client->credits;
            gDriver.callbacksWithoutSubmit.fetch_add(1, std::memory_order_relaxed);
            // Ignore completion signals for this delay: they must not turn a
            // guest that keeps returning empty into a busy loop. Stop still wakes.
            StallProfiler::Scope wait(StallProfiler::Section::Wait, "audio-worker-empty-callback-wait",
                client->guestCallback, uint32_t(client->workerCtx.lr),
                reinterpret_cast<uintptr_t>(client->stopEvent), "host-audio-stop-event");
            WaitForSingleObject(client->stopEvent, kNoSubmitRetryMs);
        }
    }
    setDispatcherCancellation(nullptr);
    currentContext = nullptr;
    return 0;
}

DWORD WINAPI audioNullSinkMain(void* raw) {
    auto* held = static_cast<std::shared_ptr<AudioRenderDriver::Impl::Client>*>(raw);
    std::shared_ptr<AudioRenderDriver::Impl::Client> client = *held;
    delete held;
    HANDLE startupHandles[] = {client->stopEvent, client->nullSinkStartEvent};
    if (WaitForMultipleObjects(2, startupHandles, FALSE, INFINITE) != WAIT_OBJECT_0 + 1)
        return 0;
    LARGE_INTEGER frequency{}, startTick{};
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&startTick);
    const double ticksPerQuantum = double(frequency.QuadPart) * double(kAudioFramesPerSubmit) / double(kAudioRateHz);
    uint64_t quanta = 0;
    for (;;) {
        if (WaitForSingleObject(client->stopEvent, 0) == WAIT_OBJECT_0) break;
        if (client->voiceError.load(std::memory_order_acquire) != S_OK) {
            WaitForSingleObject(client->stopEvent, INFINITE);
            break;
        }
        const int64_t targetTick = startTick.QuadPart + int64_t(double(quanta + 1) * ticksPerQuantum);
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        if (now.QuadPart < targetTick) {
            const double remainingMs = double(targetTick - now.QuadPart) * 1000.0 / double(frequency.QuadPart);
            const DWORD sleepMs = remainingMs >= 1.0 ? DWORD(remainingMs) : 1u;
            if (WaitForSingleObject(client->stopEvent, sleepMs) == WAIT_OBJECT_0) break;
            continue;
        }
        ++quanta;
        if (client->voiceError.load(std::memory_order_acquire) != S_OK) continue;
        const uint64_t submitted = client->submittedSeq.load(std::memory_order_acquire);
        const uint64_t completed = client->completedSeq.load(std::memory_order_acquire);
        if (completed < submitted) {
            client->voiceCb.OnBufferEnd(nullptr);
        } else if (client->active.load(std::memory_order_acquire) &&
                   client->playbackStarted.load(std::memory_order_acquire)) {
            client->voiceCb.OnVoiceProcessingPassStart(kAudioSubmitBytes);
        }
    }
    return 0;
}

void audioTeardownClient(AudioRenderDriver::Impl::Client* client) {
    if (!client) return;
    if (client->voice) {
        client->voice->Stop(0);
        client->voice->FlushSourceBuffers();
        client->voice->DestroyVoice();
        client->voice = nullptr;
    }
    client->queued.clear();
    client->hasLastSubmitted = false;
    if (client->creditEvent) {
        CloseHandle(client->creditEvent);
        client->creditEvent = nullptr;
    }
    if (client->stopEvent) {
        CloseHandle(client->stopEvent);
        client->stopEvent = nullptr;
    }
    if (client->readyEvent) {
        CloseHandle(client->readyEvent);
        client->readyEvent = nullptr;
    }
    if (client->startEvent) {
        CloseHandle(client->startEvent);
        client->startEvent = nullptr;
    }
    if (client->nullSinkStartEvent) {
        CloseHandle(client->nullSinkStartEvent);
        client->nullSinkStartEvent = nullptr;
    }
    if (client->owner) {
        if (client->argCell) client->owner->release(client->argCell);
        if (client->workerAlloc) client->owner->release(client->workerAlloc);
    }
    client->argCell = 0;
    client->workerAlloc = 0;
}

void audioJoinAndTeardown(const std::shared_ptr<AudioRenderDriver::Impl::Client>& client) {
    if (!client) return;
    if (client->stopEvent) SetEvent(client->stopEvent);
    cancelDispatcherWaits(client->cancellation);
    if (client->thread) {
        {
            StallProfiler::Scope wait(StallProfiler::Section::Wait, "audio-worker-join",
                currentContext ? currentContext->lastFunction : 0,
                currentContext ? uint32_t(currentContext->lr) : 0,
                reinterpret_cast<uintptr_t>(client->thread), "host-audio-worker-thread");
            WaitForSingleObject(client->thread, INFINITE);
        }
        CloseHandle(client->thread);
        client->thread = nullptr;
    }
    // An admitted callback may submit/rearm during quiescing. Join the worker
    // FIRST; only then can the timer and its raw client context be retired.
    // Deadline callbacks already decline an inactive/closing client.
    if (client->startupTimer) {
        SetThreadpoolTimer(client->startupTimer, nullptr, 0, 0);
        {
            StallProfiler::Scope wait(StallProfiler::Section::Wait, "WaitForThreadpoolTimerCallbacks(audio)",
                currentContext ? currentContext->lastFunction : 0,
                currentContext ? uint32_t(currentContext->lr) : 0,
                reinterpret_cast<uintptr_t>(client->startupTimer), "host-audio-startup-timer");
            WaitForThreadpoolTimerCallbacks(client->startupTimer, TRUE);
        }
        CloseThreadpoolTimer(client->startupTimer);
        client->startupTimer = nullptr;
    }
    if (client->nullSinkThread) {
        WaitForSingleObject(client->nullSinkThread, INFINITE);
        CloseHandle(client->nullSinkThread);
        client->nullSinkThread = nullptr;
    }
    // The producer is joined, so a partial capture can now be finalized safely.
    client->pcmTap.finish();
    audioResamplerTrace.finish();
    audioTeardownClient(client.get());
}

// Called with the driver mutex held, only after all source voices are gone.
void audioReleaseEngine() {
    if (gDriver.master) { gDriver.master->DestroyVoice(); gDriver.master = nullptr; }
    if (gDriver.engine) { gDriver.engine->Release(); gDriver.engine = nullptr; }
    gDriver.nullSink = false;
    if (gDriver.mtaCookie) {
        HRESULT hr = CoDecrementMTAUsage(gDriver.mtaCookie);
        gDriver.mtaCookie = nullptr;
        if (FAILED(hr)) audioNoteError(hr);
    }
}

void audioFatalSelfTeardown(const char* where) {
    fprintf(stderr, "[Audio] FATAL: %s on owning worker thread; cannot free executing stack\n",
            where);
    fflush(stderr);
    ExitProcess(3);
}
}  // namespace

void AudioRenderDriver::Impl::ClientVoiceCallback::OnBufferEnd(void* /*context*/) noexcept {
    if (!client) return;
    client->completedSeq.fetch_add(1, std::memory_order_release);
    gDriver.completed++;
    if (client->creditEvent) SetEvent(client->creditEvent);
}
void AudioRenderDriver::Impl::ClientVoiceCallback::OnVoiceProcessingPassStart(UINT32 bytesRequired) noexcept {
    // For PCM, this is data missing from the upcoming processing pass. It also
    // counts intentional drains by idle/deferred clients, not only game glitches.
    if (!client || !client->active.load(std::memory_order_acquire) ||
        !client->playbackStarted.load(std::memory_order_acquire) || !bytesRequired) return;
    gDriver.starvationPasses.fetch_add(1, std::memory_order_relaxed);
    gDriver.starvationBytes.fetch_add(bytesRequired, std::memory_order_relaxed);
}
void AudioRenderDriver::Impl::ClientVoiceCallback::OnVoiceError(void* /*context*/, HRESULT error) noexcept {
    if (!client) return;
    HRESULT expected = S_OK;
    client->voiceError.compare_exchange_strong(expected, error);
    gDriver.deviceErrors++;
    gDriver.lastHresult = int32_t(error);
    if (client->creditEvent) SetEvent(client->creditEvent);
}

AudioRenderDriver::Impl& AudioRenderDriver::impl() { return gDriver; }
AudioRenderDriver& AudioRenderDriver::instance() {
    static AudioRenderDriver driver;
    return driver;
}

bool audioDriverPeekLastSubmitted(std::vector<float>& out) {
    auto lock = StallProfiler::lock(gDriver.mutex, "audio-driver-mutex");
    if (!gDriver.active || !gDriver.active->hasLastSubmitted) return false;
    const auto& last = gDriver.active->lastSubmitted;
    out.assign(last.begin(), last.end());
    return true;
}

uint32_t audioDriverInjectVoiceError(int32_t hr) {
    auto lock = StallProfiler::lock(gDriver.mutex, "audio-driver-mutex");
    if (!gDriver.active) return kBadHandle;
    gDriver.active->voiceCb.OnVoiceError(nullptr, HRESULT(hr));
    return 0;
}

void audioDriverInjectStartupError(int32_t hr) {
    nextStartupError.store(HRESULT(hr));
}

uint32_t audioDriverVoiceCategoryVolumeChangeMask(uint32_t token, uint32_t outMask) {
    auto lock = StallProfiler::lock(gDriver.mutex, "audio-driver-mutex");
    auto* client = audioClientForCall(token);
    if (!client) return kBadHandle;
    Memory* owner = client->owner;
    if (!audioGuestWritable(owner, outMask, 4)) return kBadHandle;
    owner->write32(outMask, client->volumeChangeMask.load(std::memory_order_acquire));
    return 0;
}

bool AudioRenderDriver::setMuted(bool muted) {
    auto lock = StallProfiler::lock(gDriver.mutex, "audio-driver-mutex");
    if (gDriver.master) {
        const HRESULT hr = gDriver.master->SetVolume(muted ? 0.0f : 1.0f);
        if (FAILED(hr)) { audioNoteError(hr); return false; }
    }
    gDriver.muted = muted;
    return true;
}

uint32_t AudioRenderDriver::registerClient(uint32_t guestCallback, uint32_t rawArgument,
                                           uint32_t driverOut) {
    StallProfiler::Scope profile(StallProfiler::Section::Audio, "AudioRenderDriver::registerClient",
        currentContext ? currentContext->lastFunction : 0, currentContext ? uint32_t(currentContext->lr) : 0);
    AudioComScope com;
    if (FAILED(com.hr)) { audioNoteError(com.hr); return uint32_t(com.hr); }
    Memory* owner = memory;
    if (!guestCallback || !owner || !audioGuestWritable(owner, driverOut, 4)) return kBadHandle;
    auto lock = StallProfiler::lock(gDriver.mutex, "audio-driver-mutex");
    if (gDriver.active || gDriver.closing) return kBusyHresult;
    if (gDriver.nextGen > kTokenGenMask) return kNoMemory;
    std::shared_ptr<Impl::Client> client;
    auto fail = [&](HRESULT hr) -> uint32_t {
        audioNoteError(hr);
        // The worker cannot enter guest code until startEvent is signaled.
        audioJoinAndTeardown(client);
        audioReleaseEngine();
        return uint32_t(hr);
    };
    try {
        client = std::make_shared<Impl::Client>();
        client->owner = owner;
        client->guestCallback = guestCallback;
        if (!gDriver.engine && !gDriver.nullSink) {
            HRESULT hr = CoIncrementMTAUsage(&gDriver.mtaCookie);
            if (FAILED(hr)) return fail(hr);
            hr = XAudio2Create(&gDriver.engine, 0, XAUDIO2_DEFAULT_PROCESSOR);
            if (FAILED(hr)) return fail(hr);
            hr = gDriver.engine->CreateMasteringVoice(&gDriver.master);
            if (FAILED(hr)) {
                if (hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) {
                    gDriver.engine->Release();
                    gDriver.engine = nullptr;
                    gDriver.nullSink = true;
                    std::fprintf(stderr, "[Audio] No default playback endpoint (0x%08X); using silent paced virtual sink.\n",
                                 unsigned(hr));
                } else {
                    return fail(hr);
                }
            } else {
                hr = gDriver.master->SetVolume(gDriver.muted ? 0.0f : 1.0f);
                if (FAILED(hr)) return fail(hr);
                float outputVolume = -1.0f;
                gDriver.master->GetVolume(&outputVolume);
                std::fprintf(stderr, "[Audio] Mastering voice volume=%g (%s)\n", outputVolume,
                             gDriver.muted ? "muted" : "audible");
            }
        }
        client->argCell = owner->allocate(4);
        if (!client->argCell) return fail(E_OUTOFMEMORY);
        owner->write32(client->argCell, rawArgument);
        client->workerAlloc = owner->allocate(kWorkerStackSize + 0x2000, 0x1000, 0x71000000, 0x7F000000);
        if (!client->workerAlloc) return fail(E_OUTOFMEMORY);
        client->workerCtx.r13.u64 = client->workerAlloc;
        client->workerCtx.r1.u64 = client->workerAlloc + 0x2000 + kWorkerStackSize - 0x100;
        owner->initThreadStorage(client->workerAlloc, client->workerAlloc + 0x2000, kWorkerStackSize, 0);
        DWORD oldProtection = 0;
        if (!VirtualProtect(PPCGuestPointer(owner->base(), uint32_t(client->workerAlloc)) + 0x1000, 0x1000, PAGE_NOACCESS,
                            &oldProtection)) return fail(HRESULT_FROM_WIN32(GetLastError()));
        client->voiceCb.client = client.get();
        if (gDriver.nullSink) {
            client->usingNullSink = true;
        } else {
            WAVEFORMATEXTENSIBLE wfx{};
            wfx.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
            wfx.Format.nChannels = kAudioChannels;
            wfx.Format.nSamplesPerSec = kAudioRateHz;
            wfx.Format.wBitsPerSample = 32;
            wfx.Format.nBlockAlign = kAudioChannels * 4;
            wfx.Format.nAvgBytesPerSec = kAudioRateHz * kAudioChannels * 4;
            wfx.Format.cbSize = 22;
            wfx.Samples.wValidBitsPerSample = 32;
            wfx.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT | SPEAKER_FRONT_CENTER |
                                SPEAKER_LOW_FREQUENCY | SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT;
            wfx.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
            HRESULT hr = gDriver.engine->CreateSourceVoice(&client->voice, (WAVEFORMATEX*)&wfx, 0,
                                                           1.0f, &client->voiceCb);
            if (FAILED(hr)) return fail(hr);
            XAUDIO2_VOICE_DETAILS destination{};
            gDriver.master->GetVoiceDetails(&destination);
            std::vector<float> matrix(size_t(kAudioChannels) * destination.InputChannels);
            client->voice->GetOutputMatrix(gDriver.master, kAudioChannels, destination.InputChannels, matrix.data());
            const float headroom = audioOutputHeadroom(matrix, kAudioChannels);
            if (!(headroom > 0)) return fail(E_INVALIDARG);
            hr = client->voice->SetVolume(headroom);
            if (FAILED(hr)) return fail(hr);
            std::fprintf(stderr, "[Audio] output channels=%u downmixHeadroom=%.9g\n",
                         destination.InputChannels, headroom);
        }
        client->stopEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
        if (!client->stopEvent) return fail(HRESULT_FROM_WIN32(GetLastError()));
        client->creditEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
        if (!client->creditEvent) return fail(HRESULT_FROM_WIN32(GetLastError()));
        client->readyEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
        if (!client->readyEvent) return fail(HRESULT_FROM_WIN32(GetLastError()));
        client->startEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
        if (!client->startEvent) return fail(HRESULT_FROM_WIN32(GetLastError()));
        if (client->usingNullSink) {
            client->nullSinkStartEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
            if (!client->nullSinkStartEvent) return fail(HRESULT_FROM_WIN32(GetLastError()));
        }
        client->startupTimer = CreateThreadpoolTimer(audioStartupDeadline, client.get(), nullptr);
        if (!client->startupTimer) return fail(HRESULT_FROM_WIN32(GetLastError()));
        auto* held = new std::shared_ptr<Impl::Client>(client);
        client->thread = CreateThread(nullptr, 0, audioDriverWorkerMain, held, 0, &client->workerThreadId);
        if (!client->thread) {
            DWORD error = GetLastError();
            delete held;
            return fail(HRESULT_FROM_WIN32(error));
        }
        // Keep lifecycle ownership while waiting: teardown cannot close readyEvent.
        DWORD readyWait;
        {
            StallProfiler::Scope wait(StallProfiler::Section::Wait, "audio-worker-ready-wait",
                currentContext ? currentContext->lastFunction : 0,
                currentContext ? uint32_t(currentContext->lr) : 0,
                reinterpret_cast<uintptr_t>(client->readyEvent), "host-audio-ready-event");
            readyWait = WaitForSingleObject(client->readyEvent, 5000);
        }
        if (readyWait != WAIT_OBJECT_0)
            return fail(HRESULT_FROM_WIN32(readyWait == WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError()));
        if (FAILED(client->readyStatus)) return fail(client->readyStatus);
        if (client->usingNullSink) {
            auto* sinkHeld = new std::shared_ptr<Impl::Client>(client);
            client->nullSinkThread = CreateThread(nullptr, 0, audioNullSinkMain, sinkHeld, 0, nullptr);
            if (!client->nullSinkThread) {
                DWORD error = GetLastError();
                delete sinkHeld;
                return fail(HRESULT_FROM_WIN32(error));
            }
        }
        if (client->pcmTap.initializeFromEnvironment()) audioLogOutputConfiguration(client.get());
        audioResamplerTrace.initialize();
        owner->write32(client->workerAlloc + Memory::threadObjectOffset + 0x14c, client->workerThreadId);
        client->token = kTokenBase | gDriver.nextGen++;
        client->active.store(true, std::memory_order_release);
        gDriver.active = client;
        uint32_t previousOut = owner->read32(driverOut);
        owner->write32(driverOut, client->token);
        if (!SetEvent(client->startEvent)) {
            HRESULT error = HRESULT_FROM_WIN32(GetLastError());
            owner->write32(driverOut, previousOut);
            client->active.store(false, std::memory_order_release);
            gDriver.active.reset();
            return fail(error);
        }
        fprintf(stderr, "[Audio] render client registered callback=0x%08X token=0x%08X driver=0x%08X\n",
                guestCallback, client->token, driverOut);
        return 0;
    } catch (const std::bad_alloc&) {
        return fail(E_OUTOFMEMORY);
    }
}

uint32_t AudioRenderDriver::submitFrame(uint32_t token, uint32_t samplesGuest) {
    StallProfiler::Scope profile(StallProfiler::Section::Audio, "AudioRenderDriver::submitFrame",
        currentContext ? currentContext->lastFunction : 0, currentContext ? uint32_t(currentContext->lr) : 0);
    AudioComScope com;
    HRESULT comHr = com.hr;
    if (FAILED(comHr)) {
        audioNoteError(comHr);
        return uint32_t(comHr);
    }
    auto lock = StallProfiler::lock(gDriver.mutex, "audio-driver-mutex");
    auto* client = audioClientForCall(token);
    if (!client) return kBadHandle;
    if (HRESULT err = client->voiceError.load(std::memory_order_acquire); err != S_OK)
        return uint32_t(err);
    Memory* owner = client->owner;
    if (!audioGuestSpan(owner, samplesGuest, kAudioSubmitBytes)) return kBadHandle;
    audioReclaimCompleted(client);
    if (client->queued.size() >= kMaxQueued) return kBusyHresult;
    XAUDIO2_BUFFER buffer{};
    buffer.AudioBytes = kAudioSubmitBytes;
    auto& interleaved = client->queued.next();
    audioConvertPlanarBEFloat(PPCGuestPointer(owner->base(), uint32_t(samplesGuest)), interleaved.data());
    buffer.pAudioData = reinterpret_cast<const BYTE*>(interleaved.data());
    // Each slot stays owned until its completion is reclaimed. Establish that
    // ownership before the device can read it; steady submissions allocate nothing.
    client->queued.push();
    if (!client->usingNullSink) {
        HRESULT hr = client->voice->SubmitSourceBuffer(&buffer);
        if (FAILED(hr)) {
            client->queued.pop_back(); // Rejected buffers never get OnBufferEnd.
            audioNoteError(hr);
            fprintf(stderr, "[Audio] SubmitSourceBuffer failed hr=0x%08X\n", unsigned(hr));
            return uint32_t(hr);
        }
    }
    memcpy(client->lastSubmitted.data(), interleaved.data(), kAudioSubmitBytes);
    client->hasLastSubmitted = true;
    const uint64_t seq = client->submittedSeq.fetch_add(1, std::memory_order_release) + 1;
    // Exact accepted game PCM only. The opt-in tap copies to preallocated memory;
    // its writer performs all capture file I/O away from the producer/device.
    client->pcmTap.submit(client->lastSubmitted.data(), seq, samplesGuest);
    audioResamplerTrace.submitted(seq);
    if (GetCurrentThreadId() == client->workerThreadId) ++client->workerSubmissions;
    gDriver.framesSubmitted++;
    gDriver.samplesQueued += kAudioFramesPerSubmit;
    const HRESULT start = audioStartIfReady(client);
    if (seq == 1 && !client->playbackStarted.load(std::memory_order_acquire)) {
        ULARGE_INTEGER delay{};
        delay.QuadPart = uint64_t(-int64_t(kAudioPrefillDeadlineMs) * 10000);
        FILETIME due{delay.LowPart, delay.HighPart};
        SetThreadpoolTimer(client->startupTimer, &due, 0, 0);
    }
    if (seq == kAudioPrefillBuffers)
        audioLogContinuity(client);
    return uint32_t(start);
}

uint32_t AudioRenderDriver::unregisterClient(uint32_t token) {
    StallProfiler::Scope profile(StallProfiler::Section::Audio, "AudioRenderDriver::unregisterClient",
        currentContext ? currentContext->lastFunction : 0, currentContext ? uint32_t(currentContext->lr) : 0);
    std::shared_ptr<Impl::Client> gone;
    {
        auto lock = StallProfiler::lock(gDriver.mutex, "audio-driver-mutex");
        if (!gDriver.active || token != gDriver.active->token) {
            // The owning admitted callback cannot join itself, including while
            // a host closer already waits for its normal completion.
            return audioClientForCall(token) ? kBusyHresult : kBadHandle;
        }
        if (GetCurrentThreadId() == gDriver.active->workerThreadId) return kBusyHresult;
        gDriver.active->active.store(false, std::memory_order_release);
        SetEvent(gDriver.active->stopEvent);
        gone = std::move(gDriver.active);
        gDriver.closing = gone;
    }
    audioJoinAndTeardown(gone);
    {
        auto lock = StallProfiler::lock(gDriver.mutex, "audio-driver-mutex");
        if (gDriver.closing == gone) {
            gDriver.closing.reset();
            gDriver.closingDone.notify_all();
        }
    }
    fprintf(stderr, "[Audio] render client unregistered token=0x%08X\n", gone->token);
    return 0;
}

void AudioRenderDriver::shutdown() { shutdownForMemory(nullptr); }

void AudioRenderDriver::shutdownForMemory(Memory* owner) {
    StallProfiler::Scope profile(StallProfiler::Section::Audio, "AudioRenderDriver::shutdownForMemory",
        currentContext ? currentContext->lastFunction : 0, currentContext ? uint32_t(currentContext->lr) : 0);
    // The engine's MTA cookie survives all callers. Cleanup must also work on an
    // STA caller, where CoInitializeEx(MTA) would fail with RPC_E_CHANGED_MODE.
    std::shared_ptr<Impl::Client> gone;
    {
        auto lock = StallProfiler::lock(gDriver.mutex, "audio-driver-mutex");
        auto matches = [&](const std::shared_ptr<Impl::Client>& c) {
            return c && (!owner || c->owner == owner);
        };
        if (matches(gDriver.active)) {
            if (GetCurrentThreadId() == gDriver.active->workerThreadId)
                audioFatalSelfTeardown("owner shutdown");
            gDriver.active->active.store(false, std::memory_order_release);
            SetEvent(gDriver.active->stopEvent);
            gone = std::move(gDriver.active);
            gDriver.closing = gone;
        } else if (matches(gDriver.closing)) {
            auto closing = gDriver.closing;
            if (GetCurrentThreadId() == closing->workerThreadId)
                audioFatalSelfTeardown("owner shutdown during unregister");
            StallProfiler::Scope wait(StallProfiler::Section::Wait, "audio-driver-closing-wait",
                currentContext ? currentContext->lastFunction : 0,
                currentContext ? uint32_t(currentContext->lr) : 0,
                reinterpret_cast<uintptr_t>(closing->thread), "host-audio-worker-thread");
            gDriver.closingDone.wait(lock, [&] { return gDriver.closing != closing; });
        }
    }
    audioJoinAndTeardown(gone);
    auto lock = StallProfiler::lock(gDriver.mutex, "audio-driver-mutex");
    if (gone && gDriver.closing == gone) {
        gDriver.closing.reset();
        gDriver.closingDone.notify_all();
    }
    if (!gDriver.active && !gDriver.closing) audioReleaseEngine();
}

AudioDriverCounters AudioRenderDriver::counters() {
    AudioDriverCounters out{};
    out.callbacks = gDriver.callbacks.load();
    out.framesSubmitted = gDriver.framesSubmitted.load();
    out.samplesQueued = gDriver.samplesQueued.load();
    out.buffersCompleted = gDriver.completed.load();
    out.deviceErrors = gDriver.deviceErrors.load();
    out.lastHresult = gDriver.lastHresult.load();
    out.starvationPasses = gDriver.starvationPasses.load();
    out.starvationBytes = gDriver.starvationBytes.load();
    out.maxCallbackMicros = gDriver.maxCallbackMicros.load();
    out.callbacksWithoutSubmit = gDriver.callbacksWithoutSubmit.load();
    auto lock = StallProfiler::lock(gDriver.mutex, "audio-driver-mutex");
    out.workerRunning = gDriver.active && gDriver.active->active.load();
    out.deviceReady = gDriver.engine != nullptr || gDriver.nullSink;
    if (gDriver.engine) {
        XAUDIO2_PERFORMANCE_DATA perf{};
        gDriver.engine->GetPerformanceData(&perf);
        out.engineGlitches = perf.GlitchesSinceEngineStarted;
    }
    if (gDriver.active) {
        auto* client = gDriver.active.get();
        const uint64_t submitted = client->submittedSeq.load(std::memory_order_acquire);
        if (client->voice) {
            XAUDIO2_VOICE_STATE state{};
            client->voice->GetState(&state);
            out.queuedBuffers = state.BuffersQueued;
            const uint64_t submittedFrames = submitted * kAudioFramesPerSubmit;
            out.queuedFrames = submittedFrames > state.SamplesPlayed ? submittedFrames - state.SamplesPlayed : 0;
        } else {
            const uint64_t completed = client->completedSeq.load(std::memory_order_acquire);
            const uint64_t queued = submitted > completed ? submitted - completed : 0;
            out.queuedBuffers = uint32_t(queued);
            out.queuedFrames = queued * kAudioFramesPerSubmit;
        }
        out.playbackStarted = client->playbackStarted.load();
        out.workerMmcss = client->workerMmcss.load();
    }
    return out;
}

void audioDriverShutdownForMemory(Memory* owner) { AudioRenderDriver::instance().shutdownForMemory(owner); }
}
