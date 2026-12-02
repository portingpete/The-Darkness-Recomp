#pragma once
// API-shaped adapter allowing the shared audio lifecycle to use AudioQueue.
#include "windows.h"
#include <memory>
#include <vector>
constexpr UINT32 XAUDIO2_DEFAULT_PROCESSOR = 0xffffffffu;
struct WAVEFORMATEX {
    WORD wFormatTag, nChannels;
    DWORD nSamplesPerSec, nAvgBytesPerSec;
    WORD nBlockAlign, wBitsPerSample, cbSize;
};
struct WAVEFORMATEXTENSIBLE {
    WAVEFORMATEX Format;
    union {
        WORD wValidBitsPerSample;
    } Samples;
    DWORD dwChannelMask;
    uint64_t SubFormat;
};
constexpr WORD WAVE_FORMAT_EXTENSIBLE = 0xfffe;
constexpr uint64_t KSDATAFORMAT_SUBTYPE_IEEE_FLOAT = 3;
constexpr DWORD SPEAKER_FRONT_LEFT = 1, SPEAKER_FRONT_RIGHT = 2, SPEAKER_FRONT_CENTER = 4,
                SPEAKER_LOW_FREQUENCY = 8, SPEAKER_BACK_LEFT = 16, SPEAKER_BACK_RIGHT = 32;
struct XAUDIO2_BUFFER {
    UINT32 Flags = 0, AudioBytes = 0;
    const BYTE *pAudioData = nullptr;
    UINT32 PlayBegin = 0, PlayLength = 0, LoopBegin = 0, LoopLength = 0, LoopCount = 0;
    void *pContext = nullptr;
};
struct XAUDIO2_VOICE_STATE {
    void *pCurrentBufferContext;
    UINT32 BuffersQueued;
    UINT64 SamplesPlayed;
};
struct XAUDIO2_VOICE_DETAILS {
    UINT32 CreationFlags, ActiveFlags, InputChannels, InputSampleRate;
};
struct XAUDIO2_PERFORMANCE_DATA {
    UINT32 GlitchesSinceEngineStarted;
};
struct IXAudio2VoiceCallback {
    virtual ~IXAudio2VoiceCallback() = default;
    virtual void OnVoiceProcessingPassStart(UINT32) = 0;
    virtual void OnVoiceProcessingPassEnd() = 0;
    virtual void OnStreamEnd() = 0;
    virtual void OnBufferStart(void *) = 0;
    virtual void OnBufferEnd(void *) = 0;
    virtual void OnLoopEnd(void *) = 0;
    virtual void OnVoiceError(void *, HRESULT) = 0;
};
class IXAudio2MasteringVoice;
class IXAudio2SourceVoice {
  public:
    struct Impl;
    std::unique_ptr<Impl> impl;
    IXAudio2SourceVoice(const WAVEFORMATEX &, IXAudio2VoiceCallback *, IXAudio2MasteringVoice *);
    ~IXAudio2SourceVoice();
    HRESULT Start(UINT32);
    HRESULT Stop(UINT32);
    HRESULT FlushSourceBuffers();
    void DestroyVoice();
    HRESULT SubmitSourceBuffer(const XAUDIO2_BUFFER *);
    HRESULT SetVolume(float);
    void GetVolume(float *);
    void GetState(XAUDIO2_VOICE_STATE *);
    void GetVoiceDetails(XAUDIO2_VOICE_DETAILS *);
    void GetOutputMatrix(IXAudio2MasteringVoice *, UINT32, UINT32, float *);
    void GetChannelVolumes(UINT32, float *);
    void GetFrequencyRatio(float *);
};
class IXAudio2MasteringVoice {
  public:
    float volume = 1;
    std::vector<IXAudio2SourceVoice *> voices;
    HRESULT SetVolume(float);
    void GetVolume(float *);
    void GetVoiceDetails(XAUDIO2_VOICE_DETAILS *);
    HRESULT GetChannelMask(DWORD *);
    void DestroyVoice();
};
class IXAudio2 {
  public:
    IXAudio2MasteringVoice *master = nullptr;
    HRESULT CreateMasteringVoice(IXAudio2MasteringVoice **);
    HRESULT CreateSourceVoice(IXAudio2SourceVoice **, const WAVEFORMATEX *, UINT32, float,
                              IXAudio2VoiceCallback *);
    void GetPerformanceData(XAUDIO2_PERFORMANCE_DATA *);
    void Release();
};
HRESULT XAudio2Create(IXAudio2 **, UINT32, UINT32);
