#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>

namespace DarkRecomp::Native::ObserverCpu {
inline constexpr uint64_t outerCallLimit = uint64_t{1} << 21;
inline constexpr uint32_t sampleStride = 128, sampleCapacity = 16384, controlCapacity = 512;
inline constexpr size_t maximumRecorderBytes = 4 * 1024 * 1024;
enum ClockFlags : uint32_t { known = 1, fpChanged = 2, fpRestored = 4, fpRestoreFailed = 8 };
enum WindowFlags : uint64_t {
    clockInvalid = 1, cpuBackwards = 2, wallBackwards = 4, floatingStateChanged = 8,
    floatingRestoreFailed = 16, foreignCaller = 32, registrationFailed = 64,
    counterOverflow = 128, samplingMismatch = 256
};
enum SampleFlags : uint16_t { unwinding = 1, invalidCpuDelta = 2, invalidWallDelta = 4, emptyControl = 8 };
struct FpState { uint64_t control = 0, status = 0; };
struct ClockRead {
    int64_t seconds = 0, nanoseconds = 0;
    int32_t result = -1, error = 0;
    uint32_t flags = 0;
    uint64_t ns = 0; // Meaningful only when flags&known. A successful zero is valid.
};
struct Boundary {
    uint64_t wallBefore = 0, wallAfter = 0;
    ClockRead cpu;
    FpState fpBefore, fpAfter, fpAfterRestore;
};
struct Sample {
    uint64_t callOrdinal = 0;
    uint32_t blockOrdinal = 0;
    uint16_t chosenOffset = 0, flags = 0;
    Boundary entry, exit;
    uint64_t nestedCalls = 0;
};
static_assert(sizeof(Sample) <= 240);
struct Header {
    uint64_t seed = 0, ownerTid = 0, flags = 0;
    uint64_t firstCallOrdinal = 0, followingCallOrdinal = 0;
    uint64_t populationCalls = 0, completedCalls = 0, nestedCalls = 0;
    uint32_t samples = 0, controls = 0;
    uint32_t foreignTidCount = 0, foreignTidOverflow = 0;
    std::array<uint64_t, 4> foreignTids{};
    ClockRead resolution;
    uint32_t clockId = 16, wallNumer = 1, wallDenom = 1;
    Boundary populationEntry, followingEntry;
    bool complete = false;
};
// Payload is immutable after sealing and has process lifetime in production.
// Main must not inspect any mutable recorder data while waiting for this value.
struct Publication { Header header; std::span<const Sample> samples, controls; };
bool configure(bool requested, uint64_t nonzeroSeed) noexcept; // Before guest threads only.
void arm() noexcept; // One main-thread request; observed only at outer-call block boundaries.
const Publication *takePublication() noexcept; // One-shot; nullptr until immutable publication.
bool writePublication(FILE *, const Publication &) noexcept; // Main only, after takePublication.

namespace Detail {
// All callbacks are integer-only and noexcept. Injection is for portable CPU
// contract tests; application configuration always uses the native adapter.
struct Backend {
    void *context = nullptr;
    uint64_t (*wall)(void *) noexcept = nullptr;
    ClockRead (*cpu)(void *) noexcept = nullptr;
    FpState (*fp)(void *) noexcept = nullptr;
    void (*restoreFp)(void *, FpState) noexcept = nullptr;
    int (*getError)(void *) noexcept = nullptr;
    void (*setError)(void *, int) noexcept = nullptr;
    uint64_t (*threadId)(void *, int &) noexcept = nullptr;
    ClockRead resolution;
    uint32_t wallNumer = 1, wallDenom = 1;
};
class Recorder;
struct LocalState {
    Recorder *recorder = nullptr;
    uint64_t outerOrdinal = 0, nested = 0;
    uint32_t depth = 0;
    bool owner = false;
    bool finished = false;
};
struct Token {
    Recorder *recorder = nullptr;
    LocalState *local = nullptr;
    Sample *sample = nullptr;
    uint64_t nestedAtEntry = 0;
    int uncaught = 0;
    bool outer = false, population = false;
};
class Recorder {
public:
    Recorder(Backend, uint64_t seed) noexcept;
    void arm() noexcept { armed_.store(true, std::memory_order_release); }
    void enter(LocalState &, Token &) noexcept;
    void leave(Token &) noexcept;
    const Publication *take() noexcept;
private:
    Backend backend_;
    Header header_;
    std::array<Sample, sampleCapacity> samples_{};
    std::array<Sample, controlCapacity> controls_{};
    Publication publication_;
    std::atomic_flag registrationLock_ = ATOMIC_FLAG_INIT;
    std::atomic<bool> armed_{false}, sealed_{false}, taken_{false};
    uint64_t ownerTid_ = 0, registrationFlags_ = 0, random_ = 0;
    uint64_t nestedStart_ = 0;
    std::array<uint64_t, 4> foreignTids_{};
    uint32_t foreignCount_ = 0, foreignOverflow_ = 0;
    uint16_t offset_ = 0;
    bool started_ = false, closeRequested_ = false;
    void registerCaller(LocalState &) noexcept;
    Boundary boundary() noexcept;
    bool validPair(Sample &) noexcept;
    void seal(LocalState &) noexcept;
};
static_assert(sizeof(Recorder) <= maximumRecorderBytes);
void enterConfigured(Token &) noexcept;
void leaveConfigured(Token &) noexcept;
} // namespace Detail
class Scope {
public:
    Scope() noexcept { Detail::enterConfigured(token_); }
    ~Scope() { Detail::leaveConfigured(token_); }
    Scope(const Scope &) = delete;
    Scope &operator=(const Scope &) = delete;
private:
    Detail::Token token_;
};
} // namespace DarkRecomp::Native::ObserverCpu
