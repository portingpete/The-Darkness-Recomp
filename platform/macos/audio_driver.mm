#include "xaudio2.h"
#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/AudioHardware.h>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

static HRESULT audioStatus(OSStatus status) {
    return status ? HRESULT(0x80040000u | (uint32_t(status) & 0xffffu)) : S_OK;
}

namespace {
struct AudioCFRelease {
    void operator()(CFStringRef value) const noexcept {
        if (value) CFRelease(value);
    }
};
using AudioDeviceUID = std::unique_ptr<const __CFString, AudioCFRelease>;

void audioRequireStatus(OSStatus status, const char *operation) {
    if (status)
        throw std::runtime_error(std::string(operation) + " failed: " + std::to_string(status));
}

uint64_t audioDeviceOutputChannels(AudioDeviceID device) {
    const AudioObjectPropertyAddress property{kAudioDevicePropertyStreamConfiguration,
                                               kAudioObjectPropertyScopeOutput,
                                               kAudioObjectPropertyElementMain};
    UInt32 bytes = 0;
    audioRequireStatus(AudioObjectGetPropertyDataSize(device, &property, 0, nullptr, &bytes),
                       "Audio device output configuration size");
    constexpr size_t header = offsetof(AudioBufferList, mBuffers);
    if (bytes < header)
        throw std::runtime_error("Audio device output configuration is truncated");
    // The variable-sized AudioBufferList needs pointer-aligned storage.
    const UInt32 capacity = bytes;
    std::vector<std::max_align_t> storage((size_t(bytes) + sizeof(std::max_align_t) - 1) /
                                          sizeof(std::max_align_t));
    audioRequireStatus(AudioObjectGetPropertyData(device, &property, 0, nullptr, &bytes, storage.data()),
                       "Audio device output configuration");
    const auto *buffers = reinterpret_cast<const AudioBufferList *>(storage.data());
    if (bytes < header || bytes > capacity || buffers->mNumberBuffers > (bytes - header) / sizeof(AudioBuffer))
        throw std::runtime_error("Audio device output configuration is malformed");
    uint64_t channels = 0;
    for (UInt32 i = 0; i < buffers->mNumberBuffers; ++i)
        channels += buffers->mBuffers[i].mNumberChannels;
    return channels;
}

void audioLogSelectedDevice(CFStringRef uid, AudioDeviceID device, uint64_t channels) {
    char text[512]{};
    CFIndex bytes = 0;
    const CFIndex characters = CFStringGetBytes(uid, CFRangeMake(0, CFStringGetLength(uid)),
        kCFStringEncodingUTF8, '?', false, reinterpret_cast<UInt8 *>(text), sizeof(text) - 1, &bytes);
    for (CFIndex i = 0; i < bytes; ++i)
        if (static_cast<unsigned char>(text[i]) < 32 || text[i] == 127) text[i] = '?';
    std::fprintf(stderr, "[AudioDevice] selectedQueueUID=%s%s device=%u outputChannels=%llu explicit=1\n",
        text, characters < CFStringGetLength(uid) ? " [truncated]" : "", unsigned(device),
        static_cast<unsigned long long>(channels));
}
} // namespace

struct IXAudio2SourceVoice::Impl {
    struct Slot {
        AudioQueueBufferRef buffer = nullptr;
        void *context = nullptr;
        uint32_t frames = 0;
        bool busy = false;
    };
    AudioQueueRef queue = nullptr;
    // Keep the exact per-queue property value alive until synchronous disposal.
    AudioDeviceUID requestedDeviceUID;
    IXAudio2VoiceCallback *callback = nullptr;
    IXAudio2MasteringVoice *master = nullptr;
    std::array<Slot, 16> slots{};
    std::mutex mutex;
    uint32_t channels = 6, rate = 48000;
    float volume = 1;
    std::atomic<uint32_t> queued{0};
    std::atomic<uint64_t> played{0};
    std::atomic<bool> destroyed{false};
    void dispose() noexcept {
        if (!queue) return;
        destroyed = true;
        const OSStatus status = AudioQueueDispose(queue, true);
        queue = nullptr;
        if (status) std::fprintf(stderr, "[Audio] AudioQueueDispose failed: %d\n", int(status));
    }
    ~Impl() { dispose(); }
    static void completed(void *raw, AudioQueueRef, AudioQueueBufferRef buffer) {
        auto &p = *static_cast<Impl *>(raw);
        void *context = nullptr;
        uint32_t frames = 0;
        {
            std::lock_guard lock(p.mutex);
            for (auto &slot : p.slots)
                if (slot.buffer == buffer) {
                    if (!slot.busy)
                        return;
                    slot.busy = false;
                    context = slot.context;
                    frames = slot.frames;
                    break;
                }
        }
        p.played.fetch_add(frames);
        p.queued.fetch_sub(1);
        if (!p.destroyed && p.callback) {
            p.callback->OnBufferEnd(context);
            p.callback->OnVoiceProcessingPassStart(0);
            p.callback->OnVoiceProcessingPassEnd();
        }
    }
};
IXAudio2SourceVoice::IXAudio2SourceVoice(const WAVEFORMATEX &format, IXAudio2VoiceCallback *callback,
                                         IXAudio2MasteringVoice *master)
    : impl(std::make_unique<Impl>()) {
    impl->callback = callback;
    impl->master = master;
    impl->channels = format.nChannels;
    impl->rate = format.nSamplesPerSec;
    AudioDeviceID requestedDevice = kAudioObjectUnknown;
    uint64_t outputChannels = 0;
    if (const char *configured = std::getenv("DARK_MAC_AUDIO_DEVICE_UID")) {
        if (!*configured)
            throw std::runtime_error("DARK_MAC_AUDIO_DEVICE_UID must not be empty");
        impl->requestedDeviceUID.reset(CFStringCreateWithCString(nullptr, configured, kCFStringEncodingUTF8));
        if (!impl->requestedDeviceUID)
            throw std::runtime_error("DARK_MAC_AUDIO_DEVICE_UID is not a valid UTF-8 device UID");
        CFStringRef uid = impl->requestedDeviceUID.get();
        const AudioObjectPropertyAddress property{kAudioHardwarePropertyTranslateUIDToDevice,
                                                   kAudioObjectPropertyScopeGlobal,
                                                   kAudioObjectPropertyElementMain};
        UInt32 bytes = sizeof(requestedDevice);
        audioRequireStatus(AudioObjectGetPropertyData(kAudioObjectSystemObject, &property, sizeof(uid), &uid,
                                                      &bytes, &requestedDevice),
                           "Audio device UID translation");
        if (bytes != sizeof(requestedDevice) || requestedDevice == kAudioObjectUnknown)
            throw std::runtime_error("DARK_MAC_AUDIO_DEVICE_UID does not identify an audio device");
        outputChannels = audioDeviceOutputChannels(requestedDevice);
        if (!outputChannels)
            throw std::runtime_error("DARK_MAC_AUDIO_DEVICE_UID does not identify an output device");
    }
    AudioStreamBasicDescription output{};
    output.mSampleRate = impl->rate;
    output.mFormatID = kAudioFormatLinearPCM;
    output.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    output.mBytesPerPacket = output.mBytesPerFrame = 8;
    output.mFramesPerPacket = 1;
    output.mChannelsPerFrame = 2;
    output.mBitsPerChannel = 32;
    OSStatus status =
        AudioQueueNewOutput(&output, &Impl::completed, impl.get(), nullptr, nullptr, 0, &impl->queue);
    if (status)
        throw std::runtime_error("AudioQueueNewOutput failed: " + std::to_string(status));
    if (impl->requestedDeviceUID) {
        CFStringRef uid = impl->requestedDeviceUID.get();
        audioRequireStatus(AudioQueueSetProperty(impl->queue, kAudioQueueProperty_CurrentDevice, &uid, sizeof(uid)),
                           "AudioQueueSetProperty(CurrentDevice)");
        CFStringRef actual = nullptr;
        UInt32 bytes = sizeof(actual);
        const OSStatus readStatus = AudioQueueGetProperty(impl->queue, kAudioQueueProperty_CurrentDevice,
                                                         &actual, &bytes);
        // AudioQueueGetProperty duplicates CF objects despite its Get name.
        AudioDeviceUID actualUID(actual);
        audioRequireStatus(readStatus, "AudioQueueGetProperty(CurrentDevice)");
        if (bytes != sizeof(actual) || !actualUID || CFGetTypeID(actualUID.get()) != CFStringGetTypeID() ||
            !CFEqual(uid, actualUID.get()))
            throw std::runtime_error("Audio queue did not select DARK_MAC_AUDIO_DEVICE_UID");
        audioLogSelectedDevice(actualUID.get(), requestedDevice, outputChannels);
    }
    for (auto &slot : impl->slots)
        if (AudioQueueAllocateBuffer(impl->queue, 256 * 8, &slot.buffer)) {
            throw std::runtime_error("AudioQueueAllocateBuffer failed");
        }
    AudioQueueSetParameter(impl->queue, kAudioQueueParam_Volume, master->volume);
    master->voices.push_back(this);
}
IXAudio2SourceVoice::~IXAudio2SourceVoice() {
    impl->dispose();
    if (impl->master)
        std::erase(impl->master->voices, this);
}
HRESULT IXAudio2SourceVoice::Start(UINT32) {
    OSStatus s = AudioQueueStart(impl->queue, nullptr);
    return audioStatus(s);
}
HRESULT IXAudio2SourceVoice::Stop(UINT32) {
    OSStatus s = AudioQueuePause(impl->queue);
    return audioStatus(s);
}
HRESULT IXAudio2SourceVoice::FlushSourceBuffers() {
    OSStatus s = AudioQueueStop(impl->queue, true);
    {
        std::lock_guard lock(impl->mutex);
        for (auto &slot : impl->slots)
            slot.busy = false;
        impl->queued = 0;
    }
    return audioStatus(s);
}
void IXAudio2SourceVoice::DestroyVoice() { delete this; }
HRESULT IXAudio2SourceVoice::SubmitSourceBuffer(const XAUDIO2_BUFFER *input) {
    if (!input || !input->pAudioData || !impl->channels || input->AudioBytes % (impl->channels * 4))
        return E_INVALIDARG;
    const uint32_t frames = input->AudioBytes / (impl->channels * 4);
    if (frames > 256)
        return E_INVALIDARG;
    std::lock_guard lock(impl->mutex);
    auto found = std::find_if(impl->slots.begin(), impl->slots.end(), [](auto &s) { return !s.busy; });
    if (found == impl->slots.end())
        return HRESULT_FROM_WIN32(ERROR_BUSY);
    auto *src = reinterpret_cast<const float *>(input->pAudioData);
    auto *dst = static_cast<float *>(found->buffer->mAudioData);
    for (uint32_t f = 0; f < frames; ++f) {
        float left = src[f * impl->channels], right = impl->channels > 1 ? src[f * impl->channels + 1] : left;
        if (impl->channels == 6) {
            left += .70710678f * src[f * 6 + 2] + .70710678f * src[f * 6 + 4];
            right += .70710678f * src[f * 6 + 2] + .70710678f * src[f * 6 + 5];
        }
        dst[f * 2] = left * impl->volume;
        dst[f * 2 + 1] = right * impl->volume;
    }
    found->frames = frames;
    found->context = input->pContext;
    found->busy = true;
    found->buffer->mAudioDataByteSize = frames * 8;
    impl->queued.fetch_add(1);
    OSStatus s = AudioQueueEnqueueBuffer(impl->queue, found->buffer, 0, nullptr);
    if (s) {
        found->busy = false;
        impl->queued.fetch_sub(1);
        return audioStatus(s);
    }
    return S_OK;
}
HRESULT IXAudio2SourceVoice::SetVolume(float v) {
    impl->volume = v;
    return S_OK;
}
void IXAudio2SourceVoice::GetVolume(float *v) { *v = impl->volume; }
void IXAudio2SourceVoice::GetState(XAUDIO2_VOICE_STATE *v) {
    *v = {nullptr, impl->queued.load(), impl->played.load()};
}
void IXAudio2SourceVoice::GetVoiceDetails(XAUDIO2_VOICE_DETAILS *v) {
    *v = {0, 0, impl->channels, impl->rate};
}
void IXAudio2SourceVoice::GetOutputMatrix(IXAudio2MasteringVoice *, UINT32 source, UINT32 destination,
                                          float *matrix) {
    std::fill(matrix, matrix + source * destination, 0.f);
    if (destination != 2)
        return;
    for (UINT32 c = 0; c < source; ++c) {
        matrix[c] = c == 0 ? 1 : c == 2 ? .70710678f : c == 4 ? .70710678f : 0;
        matrix[source + c] = c == 1 ? 1 : c == 2 ? .70710678f : c == 5 ? .70710678f : 0;
    }
}
void IXAudio2SourceVoice::GetChannelVolumes(UINT32 n, float *volumes) {
    std::fill(volumes, volumes + n, 1.f);
}
void IXAudio2SourceVoice::GetFrequencyRatio(float *r) { *r = 1; }
HRESULT IXAudio2MasteringVoice::SetVolume(float v) {
    volume = v;
    for (auto *voice : voices) {
        auto s = AudioQueueSetParameter(voice->impl->queue, kAudioQueueParam_Volume, v);
        if (s)
            return audioStatus(s);
    }
    return S_OK;
}
void IXAudio2MasteringVoice::GetVolume(float *v) { *v = volume; }
void IXAudio2MasteringVoice::GetVoiceDetails(XAUDIO2_VOICE_DETAILS *v) { *v = {0, 0, 2, 48000}; }
HRESULT IXAudio2MasteringVoice::GetChannelMask(DWORD *mask) {
    *mask = 3;
    return S_OK;
}
void IXAudio2MasteringVoice::DestroyVoice() { delete this; }
HRESULT IXAudio2::CreateMasteringVoice(IXAudio2MasteringVoice **out) {
    master = new IXAudio2MasteringVoice;
    *out = master;
    return S_OK;
}
HRESULT IXAudio2::CreateSourceVoice(IXAudio2SourceVoice **out, const WAVEFORMATEX *f, UINT32, float,
                                    IXAudio2VoiceCallback *cb) {
    try {
        *out = new IXAudio2SourceVoice(*f, cb, master);
        return S_OK;
    } catch (const std::exception &error) {
        fprintf(stderr, "[Audio] %s\n", error.what());
        return E_FAIL;
    }
}
void IXAudio2::GetPerformanceData(XAUDIO2_PERFORMANCE_DATA *out) { *out = {}; }
void IXAudio2::Release() { delete this; }
HRESULT XAudio2Create(IXAudio2 **out, UINT32, UINT32) {
    *out = new IXAudio2;
    return S_OK;
}

// Reuse the runtime's proven guest callback, prefill, cancellation and queue
// ownership logic; only its host audio API is supplied by AudioQueue above.
#include "../../runtime/native/audio_driver.cpp"
