#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>

namespace DarkRecomp::Native {
namespace FrameLifecycleDetail {
struct NonwrappingGeneration {
    uint64_t value = 0;
    bool exhausted = false;
    void mutate() noexcept {
        if (value == UINT64_MAX) exhausted = true;
        else ++value;
    }
};
}
// Measurement evidence only. No guest addresses are dereferenced by consumers.
struct GuestLifecycleSnapshot {
    uint64_t sequence = 0;
    uint32_t application = 0, client = 0, localPlayerId = 0;
    bool applicationKnown = false, clientKnown = false;
    bool updating = false, preloading = false, pendingCallback = false;
    bool clientInactive = false, clientGui = false, clientGuiOwner = false, playerReady = false;
    bool known() const noexcept { return sequence && application && client && applicationKnown && clientKnown; }
    bool semanticallyReady() const noexcept {
        return known() && !preloading && !pendingCallback &&
               !clientInactive && !clientGui && !clientGuiOwner && localPlayerId &&
               localPlayerId <= 0x7fffffffu && playerReady;
    }
    bool ready() const noexcept { return semanticallyReady() && !updating; }
};

struct LifecycleObservation {
    GuestLifecycleSnapshot guest;
    uint64_t blockedSequence = 0;
    uint64_t completedSequence = 0;
    uint64_t configurationGeneration = 0;
    bool configurationExhausted = false;
    uint64_t identityChangeGeneration = 0;
    bool identityChangeExhausted = false;
};

class FrameLifecycleSource {
    std::atomic<bool> enabled_{false};
    mutable std::mutex mutex_;
    LifecycleObservation observation_;
    FrameLifecycleDetail::NonwrappingGeneration configuration_;
    FrameLifecycleDetail::NonwrappingGeneration identity_;
public:
    bool enabled() const noexcept { return enabled_.load(std::memory_order_relaxed); }
    // Called before guest entry; disabled runs do not perform lifecycle reads.
    void enable(bool enabled) {
        std::lock_guard lock(mutex_);
        configuration_.mutate();
        identity_.mutate();
        observation_ = {};
        observation_.configurationGeneration = configuration_.value;
        observation_.configurationExhausted = configuration_.exhausted;
        observation_.identityChangeGeneration = identity_.value;
        observation_.identityChangeExhausted = identity_.exhausted;
        enabled_.store(enabled, std::memory_order_relaxed);
    }
    void publish(GuestLifecycleSnapshot snapshot) {
        if (!enabled()) return;
        std::lock_guard lock(mutex_);
        if(snapshot.application!=observation_.guest.application||snapshot.client!=observation_.guest.client||
           snapshot.localPlayerId!=observation_.guest.localPlayerId)identity_.mutate();
        observation_.identityChangeGeneration=identity_.value;
        observation_.identityChangeExhausted=identity_.exhausted;
        snapshot.sequence = observation_.guest.sequence + 1;
        observation_.guest = snapshot;
        // Ordinary update overlap is not a semantic loading/GUI transition.
        // Still retain any observed unsafe state, even inside an update.
        if (!snapshot.semanticallyReady()) ++observation_.blockedSequence;
        if (!snapshot.updating) observation_.completedSequence = snapshot.sequence;
    }
    LifecycleObservation read() const {
        if (!enabled()) return {};
        std::lock_guard lock(mutex_);
        return observation_;
    }
    FrameLifecycleDetail::NonwrappingGeneration configuration() const {
        std::lock_guard lock(mutex_);
        return configuration_;
    }
};
inline FrameLifecycleSource& frameLifecycleSource() {
    static FrameLifecycleSource source;
    return source;
}

struct FrameLifecycle {
    uint64_t frameId = 0, firstSequence = 0, lastSequence = 0;
    uint64_t firstCompletedSequence = 0, completedSequence = 0;
    uint32_t application = 0, client = 0, localPlayerId = 0;
    bool known = false, identityConsistent = true, updateFresh = false;
    bool overlappedUpdate = false;
    bool updating = false, preloading = false, pendingCallback = false;
    bool clientInactive = false, clientGui = false, clientGuiOwner = false, playerReady = false;
    bool videoProvenanceKnown = true, containsVideo = false;
    // Includes a disqualifying update between parts even if its flag cleared.
    bool crossedBlockedUpdate = false;
    // Additive observation provenance, not an update/job ownership token.
    uint32_t observationScopeVersion = 0;
    uint64_t preWaitCandidatesUsed = 0, postWaitFallbacks = 0, postWaitFallbackReasons = 0;
    bool ready() const noexcept {
        return frameId && firstSequence && lastSequence >= firstSequence && completedSequence == lastSequence &&
               known && identityConsistent && updateFresh &&
               localPlayerId && localPlayerId <= 0x7fffffffu && !updating && !preloading &&
               !pendingCallback && !clientInactive && !clientGui && !clientGuiOwner && playerReady &&
               videoProvenanceKnown && !containsVideo && !crossedBlockedUpdate;
    }
};

// Lives with the producer's logical frame, rather than its recycled command
// vector. Early-part video/loading evidence survives every intermediate flush.
// Freshness is finalized against the previous logical frame's last completed
// update, including excluded frames. Decoupled rendering without one remains
// conservatively unqualified; no elapsed-time heuristic supplies readiness.
class FrameLifecycleAccumulator {
    FrameLifecycle value_;
    uint64_t initialBlockedSequence_ = 0;
    uint64_t previousFrameCompletedSequence_ = 0;
public:
    bool started() const noexcept { return value_.frameId != 0; }
    void reset() noexcept { value_ = {}; initialBlockedSequence_ = previousFrameCompletedSequence_ = 0; }
    void begin(uint64_t frameId, const LifecycleObservation& observation, uint64_t previousFrameSequence = 0) noexcept {
        reset();
        value_.frameId = frameId;
        const auto& guest = observation.guest;
        value_.firstSequence = guest.sequence;
        value_.firstCompletedSequence = observation.completedSequence;
        value_.application = guest.application;
        value_.client = guest.client;
        value_.localPlayerId = guest.localPlayerId;
        value_.known = guest.known();
        previousFrameCompletedSequence_ = previousFrameSequence;
        value_.playerReady = guest.playerReady;
        initialBlockedSequence_ = observation.blockedSequence;
        observe(observation);
    }
    void observe(const LifecycleObservation& observation) noexcept {
        const auto& guest = observation.guest;
        value_.lastSequence = guest.sequence;
        value_.completedSequence = observation.completedSequence;
        value_.updateFresh = observation.completedSequence > previousFrameCompletedSequence_;
        value_.known &= guest.known();
        value_.identityConsistent &= value_.application == guest.application &&
            value_.client == guest.client && value_.localPlayerId == guest.localPlayerId;
        value_.overlappedUpdate |= guest.updating || guest.sequence != value_.firstSequence;
        value_.updating = guest.updating; // Only a completed final update can qualify.
        value_.preloading |= guest.preloading;
        value_.pendingCallback |= guest.pendingCallback;
        value_.clientInactive |= guest.clientInactive;
        value_.clientGui |= guest.clientGui;
        value_.clientGuiOwner |= guest.clientGuiOwner;
        value_.playerReady &= guest.playerReady;
        value_.crossedBlockedUpdate |= observation.blockedSequence != initialBlockedSequence_;
    }
    void noteVideo(bool provenanceKnown = true) noexcept {
        value_.containsVideo |= provenanceKnown;
        value_.videoProvenanceKnown &= provenanceKnown;
    }
    void noteObservationScope(bool preWait, uint64_t reasons = 0) noexcept {
        value_.observationScopeVersion = 1;
        auto& count = preWait ? value_.preWaitCandidatesUsed : value_.postWaitFallbacks;
        if (count != UINT64_MAX) ++count;
        if (!preWait) value_.postWaitFallbackReasons |= reasons;
    }
    void noteIdentityChange() noexcept { value_.identityConsistent=false; }
    FrameLifecycle snapshot() const noexcept { return value_; }
};

// The consumer must receive a complete, ordered logical frame. A stale part or
// a final packet without its first packet can never borrow current app state.
class FrameLifecycleReceipt {
    FrameLifecycle value_;
    bool open_ = false, valid_ = false;
public:
    void accept(const FrameLifecycle& part, bool first, bool last) noexcept {
        if (first) {
            value_ = part;
            valid_ = !open_ && part.frameId != 0;
            open_ = true;
        } else {
            valid_ &= open_ && part.frameId == value_.frameId &&
                      part.firstSequence == value_.firstSequence &&
                      part.lastSequence >= value_.lastSequence &&
                      part.completedSequence >= value_.completedSequence;
            // Producer snapshots are cumulative. Keep earlier unsafe evidence
            // even if a malformed later packet claims a ready state.
            const auto previous = value_;
            value_ = part;
            value_.known &= previous.known;
            value_.identityConsistent &= previous.identityConsistent;
            value_.preloading |= previous.preloading;
            value_.pendingCallback |= previous.pendingCallback;
            value_.clientInactive |= previous.clientInactive;
            value_.clientGui |= previous.clientGui;
            value_.clientGuiOwner |= previous.clientGuiOwner;
            value_.playerReady &= previous.playerReady;
            value_.videoProvenanceKnown &= previous.videoProvenanceKnown;
            value_.containsVideo |= previous.containsVideo;
            value_.crossedBlockedUpdate |= previous.crossedBlockedUpdate;
            value_.overlappedUpdate |= previous.overlappedUpdate;
            // Producer counters are cumulative, not per-part increments.
            // Preserve provenance without changing lifecycle qualification.
            if (value_.preWaitCandidatesUsed < previous.preWaitCandidatesUsed)
                value_.preWaitCandidatesUsed = previous.preWaitCandidatesUsed;
            if (value_.postWaitFallbacks < previous.postWaitFallbacks)
                value_.postWaitFallbacks = previous.postWaitFallbacks;
            value_.postWaitFallbackReasons |= previous.postWaitFallbackReasons;
        }
        if (!valid_) value_.known = false;
        if (last) open_ = false;
    }
    FrameLifecycle snapshot() const noexcept { return value_; }
};
}
