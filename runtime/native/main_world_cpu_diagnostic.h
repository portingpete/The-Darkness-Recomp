#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>

namespace DarkRecomp::MetalWorldCpu {
inline constexpr uint64_t outerCallLimit = uint64_t{1} << 21;
inline constexpr uint32_t sampleStride = 128, sampleCapacity = 16384, controlCapacity = 512;
inline constexpr size_t maximumRecorderBytes = 8 * 1024 * 1024;
inline constexpr unsigned helperCount = 7, activityClassCount = 3;
inline constexpr uint32_t sourceIdentityMask = 0xf, helperMask = 0x7f;
inline constexpr unsigned knownShift = 4, activeShift = 11, attemptedShift = 18, completedShift = 25;
enum Helper : unsigned {
    vertexClip = 0, fragmentScales = 1, fragmentAlpha = 2, fragmentColorLookup = 3,
    fragmentBloom = 4, fragmentShadow = 5, fragmentLodBias = 6
};
inline constexpr std::array<uint32_t, helperCount> helperBytes{112, 256, 16, 16, 16, 16, 64};
enum class ActivityClass : uint8_t { active = 0, inactive = 1, unknown = 2 };
constexpr uint8_t fieldMask(uint32_t flags, unsigned shift) noexcept {
    return uint8_t((flags >> shift) & helperMask);
}
enum ClockFlags : uint32_t { known = 1, fpChanged = 2, fpRestored = 4, fpRestoreFailed = 8 };
enum WindowFlags : uint64_t {
    clockInvalid = 1, cpuBackwards = 2, wallBackwards = 4, floatingStateChanged = 8,
    floatingRestoreFailed = 16, ownerMismatch = 32, counterOverflow = 64,
    samplingMismatch = 128, unexpectedNesting = 256, boundaryOrder = 512, contextInvalid = 1024,
    unmarkedOutcome = 2048, helperProtocol = 4096, helperCounterInvalid = 8192
};
enum SampleFlags : uint32_t {
    emptyControl = 1, invalidCpuDelta = 2, invalidWallDelta = 4, unmarkedReturn = 8,
    duplicateBoundary = 16, ownerCheckFailed = 32
};
enum ContextFlags : uint32_t {
    sourceKnown = 1, partFirst = 2, partLast = 4, meshIndexOverflow = 8
};
enum class Outcome : uint8_t { unmarked = 0, returnedFalse = 1, returnedTrue = 2, unwinding = 3 };
struct FpState { uint64_t control = 0, status = 0; };
struct ClockRead {
    int64_t seconds = 0, nanoseconds = 0;
    int32_t result = -1, error = 0;
    uint32_t flags = 0;
    uint64_t ns = 0; // Only meaningful with known; successful zero is valid.
};
struct Boundary {
    uint64_t wallBefore = 0, wallAfter = 0;
    ClockRead cpu;
    FpState fpBefore, fpAfter, fpAfterRestore;
};
struct Context {
    uint64_t localFrameId = 0, sourceFrameId = 0, sourceEpoch = 0;
    uint32_t partIndex = 0, partCount = 0, meshIndex = 0, flags = 0;
};
struct HelperCounts {
    uint64_t attempts = 0, completed = 0, uploads = 0, skips = 0, otherDelta = 0;
};
enum class HelperIssueKind : uint32_t {
    none = 0, sourceContextFlags = 1, sourceContextRepeated = 2, activityRepeated = 3,
    activityAfterAttempt = 4, invalidActivityMask = 5, activeNotKnown = 6,
    invalidHelper = 7, helperAlreadyPending = 8, helperRepeated = 9,
    helperNotPending = 10, helperMismatch = 11, counterDecrease = 12,
    unexpectedCounterDelta = 13, incompleteNormalReturn = 14, packedInvariant = 15
};
struct HelperIssue {
    HelperIssueKind kind = HelperIssueKind::none;
    uint32_t helper = helperCount, pendingHelper = helperCount;
    uint64_t callOrdinal = 0;
    uint64_t beforeUploads = 0, beforeSkips = 0, afterUploads = 0, afterSkips = 0;
    bool counterBeforeKnown = false, counterAfterKnown = false;
    uint32_t observedKnown = 0, observedActive = 0;
    Context sourceContext; // Raw rejected input for source-context issues only.
};
struct Sample {
    std::array<Boundary, 4> boundaries{};
    uint64_t callOrdinal = 0;
    Context context;
    uint32_t blockOrdinal = 0;
    uint16_t chosenOffset = 0;
    uint8_t boundaryMask = 0;
    Outcome outcome = Outcome::unmarked;
    uint32_t nestedCalls = 0, flags = 0;
};
static_assert(sizeof(Sample) <= 480);
struct AuxiliaryIssue {
    FpState before, after, restored;
    int32_t operation = 0; // 1=owner getter, 2=entry uncaught, 3=exit uncaught.
    bool present = false;
};
struct Header {
    uint64_t seed = 0, expectedMainTid = 0, flags = 0;
    uint64_t firstCallOrdinal = 0, followingCallOrdinal = 0;
    uint64_t populationCalls = 0, completedCalls = 0, nestedCalls = 0;
    uint64_t sampledOwnerChecks = 0, lastObservedTid = 0;
    int32_t lastThreadIdResult = -1;
    uint32_t samples = 0, controls = 0, ownerCheckFailures = 0;
    ClockRead resolution;
    uint32_t clockId = 16, wallNumer = 1, wallDenom = 1;
    Boundary populationEntry, followingEntry;
    AuxiliaryIssue auxiliaryIssue;
    std::array<std::array<HelperCounts, activityClassCount>, helperCount> helperLedger{};
    uint64_t helperIssueCount = 0;
    HelperIssue firstHelperIssue;
    bool populationEntryPresent = false, followingEntryPresent = false, complete = false;
};
// Process-lived immutable payload. All recorder hooks and publication readers
// follow the existing single-main-owner renderer contract; no TLS is used.
struct Publication { Header header; std::span<const Sample> samples, controls; };
bool configure(bool requested, uint64_t nonzeroSeed) noexcept; // Once, main, before guest workers.
bool isConfigured() noexcept; // Main-only pointer query; no APIs/TLS/clocks/allocation.
bool canObserveUniformActivity() noexcept; // Configured, not sealed/fatally stopped; main only.
void arm() noexcept;
const Publication *takePublication() noexcept; // Main only, one-shot after seal.
bool writePublication(FILE *, const Publication &) noexcept; // Dedicated file, after seal only.

namespace Detail {
struct Backend {
    void *context = nullptr;
    uint64_t (*wall)(void *) noexcept = nullptr;
    ClockRead (*cpu)(void *) noexcept = nullptr;
    FpState (*fp)(void *) noexcept = nullptr;
    void (*restoreFp)(void *, FpState) noexcept = nullptr;
    int (*getError)(void *) noexcept = nullptr;
    void (*setError)(void *, int) noexcept = nullptr;
    uint64_t (*threadId)(void *, int &) noexcept = nullptr;
    int (*uncaught)(void *) noexcept = nullptr;
    ClockRead resolution;
    uint32_t wallNumer = 1, wallDenom = 1;
};
class Recorder;
struct Token {
    Recorder *recorder = nullptr;
    Sample *sample = nullptr;
    uint64_t nestedAtEntry = 0;
    int uncaughtAtEntry = 0;
    bool outer = false, population = false;
    bool contextCaptured = false, activityCaptured = false;
    uint8_t pendingHelper = helperCount;
    ActivityClass pendingActivity = ActivityClass::unknown;
    uint64_t beforeUploads = 0, beforeSkips = 0;
};
static_assert(sizeof(Token) <= 128);
class Recorder {
public:
    Recorder(Backend, uint64_t expectedMainTid, uint64_t nonzeroSeed) noexcept;
    void arm() noexcept { armed_ = true; }
    bool canObserveUniformActivity() const noexcept {
        return !sealed_.load(std::memory_order_relaxed) && !closeRequested_;
    }
    void enter(Token &) noexcept;
    void context(Token &, const Context &) noexcept;
    void uniformActivity(Token &, uint8_t knownMask, uint8_t activeMask) noexcept;
    void helperBegin(Token &, unsigned helper, uint64_t uploads, uint64_t skips) noexcept;
    void helperEnd(Token &, unsigned helper, uint64_t uploads, uint64_t skips) noexcept;
    void mark(Token &, unsigned boundaryIndex) noexcept; // Only1 or2, exactlyonce/in order.
    bool returning(Token &, bool value) noexcept;
    void leave(Token &) noexcept;
    const Publication *take() noexcept;
private:
    Backend backend_;
    Header header_;
    std::array<Sample, sampleCapacity> samples_{};
    std::array<Sample, controlCapacity> controls_{};
    Publication publication_;
    std::atomic<bool> sealed_{false};
    uint64_t outerOrdinal_ = 0, random_ = 0, nested_ = 0, nestedStart_ = 0;
    uint32_t depth_ = 0;
    uint16_t offset_ = 0;
    bool armed_ = false, started_ = false, closeRequested_ = false, taken_ = false;
    Boundary boundary() noexcept;
    bool checkOwner() noexcept;
    int uncaught(int operation) noexcept;
    void restoreAuxiliary(FpState, int error, int operation) noexcept;
    void validate(Sample &) noexcept;
    void issue(Token &, HelperIssue) noexcept;
    void seal() noexcept;
};
static_assert(sizeof(Recorder) <= maximumRecorderBytes);
void enterConfigured(Token &) noexcept;
void leaveConfigured(Token &) noexcept;
} // namespace Detail

class Scope {
public:
    Scope() noexcept { Detail::enterConfigured(token_); }
    ~Scope() noexcept { Detail::leaveConfigured(token_); }
    Scope(const Scope &) = delete;
    Scope &operator=(const Scope &) = delete;
    bool selected() const noexcept { return token_.sample != nullptr; }
    void context(const Context &value) noexcept { if (token_.sample) token_.recorder->context(token_, value); }
    void uniformActivity(uint8_t knownMask, uint8_t activeMask) noexcept {
        if (token_.sample) token_.recorder->uniformActivity(token_, knownMask, activeMask);
    }
    void helperBegin(unsigned helper, uint64_t uploads, uint64_t skips) noexcept {
        if (token_.sample) token_.recorder->helperBegin(token_, helper, uploads, skips);
    }
    void helperEnd(unsigned helper, uint64_t uploads, uint64_t skips) noexcept {
        if (token_.sample) token_.recorder->helperEnd(token_, helper, uploads, skips);
    }
    void beforeGeometry() noexcept { if (token_.sample) token_.recorder->mark(token_, 1); }
    void beforeEncoder() noexcept { if (token_.sample) token_.recorder->mark(token_, 2); }
    bool returning(bool value) noexcept {
        return token_.sample ? token_.recorder->returning(token_, value) : value;
    }
private:
    Detail::Token token_;
};
} // namespace DarkRecomp::MetalWorldCpu
