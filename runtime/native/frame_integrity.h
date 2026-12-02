#pragma once
#include <atomic>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <utility>

namespace DarkRecomp::Native {
// Completeness evidence, separate from lifecycle readiness and pixel fidelity.
// An equivalent fallback performs all intended work. An approximate fallback
// (for example requested MSAA replaced by FXAA) must be unknown/incomplete.
enum class FrameIntegrityOutcome { accepted, safeEmpty, fallback, rejected, unknown };
// All reason bits are unsafe. Equivalent fallback/safe-empty success uses none.
enum class FrameIntegrityReason : uint64_t {
    none = 0, snapshot = 1ull << 0, allocation = 1ull << 1, budget = 1ull << 2,
    unsupported = 1ull << 3, missingInput = 1ull << 4, invalidState = 1ull << 5,
    exception = 1ull << 6, partOrder = 1ull << 7, identity = 1ull << 8,
    outstanding = 1ull << 9, lateOutcome = 1ull << 10, cancelled = 1ull << 11,
    gpuFailure = 1ull << 12, nonEquivalentFallback = 1ull << 13,
    capture = snapshot, queueBudget = budget, late = lateOutcome
};
constexpr uint64_t frameIntegrityReason(FrameIntegrityReason reason) noexcept { return uint64_t(reason); }

struct FrameIntegrityCounters {
    uint64_t attempted = 0, accepted = 0, safeEmpty = 0, fallback = 0;
    uint64_t rejected = 0, unknown = 0, outstanding = 0;
    bool balanced() const noexcept {
        if (fallback > accepted) return false;
        uint64_t remaining = attempted;
        for (auto count : {accepted, safeEmpty, rejected, unknown, outstanding}) {
            if (count > remaining) return false;
            remaining -= count;
        }
        return remaining == 0;
    }
    bool follows(const FrameIntegrityCounters& previous) const noexcept {
        // Outstanding captures may finish between partial packets.
        return attempted >= previous.attempted && accepted >= previous.accepted &&
               safeEmpty >= previous.safeEmpty && fallback >= previous.fallback &&
               rejected >= previous.rejected && unknown >= previous.unknown;
    }
};
struct FrameIntegrityProof {
    uint64_t epoch = 0, frameId = 0;
    bool known = false, sealed = false, cancelled = false;
    FrameIntegrityCounters counts;
    uint64_t reasons = 0;
    bool complete() const noexcept {
        return epoch && frameId && known && sealed && !cancelled && !reasons && counts.balanced() &&
               !counts.rejected && !counts.unknown && !counts.outstanding;
    }
};
struct FrameIntegrityPart {
    FrameIntegrityProof proof;
    uint32_t partIndex = 0, partCount = 0; // total exists only on the sealed last part
};
inline bool frameIntegrityCompleteForWorld(const FrameIntegrityProof& source, const FrameIntegrityProof& encoded,
                                          uint64_t actualEpoch, uint64_t actualFrameId) noexcept {
    return source.complete() && encoded.complete() && source.counts.attempted && encoded.counts.attempted &&
           source.epoch == actualEpoch && encoded.epoch == actualEpoch &&
           source.frameId == actualFrameId && encoded.frameId == actualFrameId;
}

inline std::atomic<uint64_t> frameIntegrityActiveEpoch{0}, frameIntegrityLastEpoch{0};
// Configure before renderer/guest startup. Ordinary runs collect no evidence.
inline void setFrameIntegrityCollectionEnabled(bool enabled) noexcept {
    frameIntegrityActiveEpoch.store(enabled ? frameIntegrityLastEpoch.fetch_add(1) + 1 : 0,
                                    std::memory_order_release);
}
inline uint64_t integrityCollectionEpoch() noexcept {
    return frameIntegrityActiveEpoch.load(std::memory_order_acquire);
}

class FrameIntegrityAccumulator;
class FrameIntegrityTicket {
    friend class FrameIntegrityAccumulator;
    const FrameIntegrityAccumulator* owner_ = nullptr;
    uint64_t epoch_ = 0, frame_ = 0, serial_ = 0;
public:
    FrameIntegrityTicket() = default;
    FrameIntegrityTicket(const FrameIntegrityTicket&) = delete;
    FrameIntegrityTicket& operator=(const FrameIntegrityTicket&) = delete;
    FrameIntegrityTicket(FrameIntegrityTicket&& other) noexcept { *this = std::move(other); }
    FrameIntegrityTicket& operator=(FrameIntegrityTicket&& other) noexcept {
        if (this == &other) return *this;
        // Overwriting an unfinished ticket cannot repair its owner's remaining
        // outstanding count; that frame will fail closed when sealed.
        owner_ = std::exchange(other.owner_, nullptr);
        epoch_ = other.epoch_; frame_ = other.frame_; serial_ = std::exchange(other.serial_, 0);
        return *this;
    }
    bool valid() const noexcept { return owner_ && serial_; }
    bool active() const noexcept { return valid(); }
    explicit operator bool() const noexcept { return valid(); }
    uint64_t epoch() const noexcept { return epoch_; }
    uint64_t frameId() const noexcept { return frame_; }
};

// Pure owned contract. Its caller serializes operations (normally with the
// existing producer queue lock); a ticket spans unlocked snapshot work. The
// accumulator must outlive all its tickets. No
// per-address/byte operations or guest calls belong to this contract.
class FrameIntegrityAccumulator {
    FrameIntegrityProof proof_;
    uint64_t nextTicket_ = 0, carryUnknown_ = 0, lifetimeOutstanding_ = 0;
    void late() noexcept {
        const auto reason = frameIntegrityReason(FrameIntegrityReason::lateOutcome);
        if (!proof_.epoch || proof_.sealed) carryUnknown_ |= reason;
        else { proof_.known = false; proof_.reasons |= reason; }
    }
    void outcome(FrameIntegrityOutcome result, FrameIntegrityReason reason) noexcept {
        proof_.reasons |= frameIntegrityReason(reason);
        switch (result) {
        case FrameIntegrityOutcome::accepted: ++proof_.counts.accepted; break;
        case FrameIntegrityOutcome::safeEmpty: ++proof_.counts.safeEmpty; break;
        case FrameIntegrityOutcome::fallback: ++proof_.counts.accepted; ++proof_.counts.fallback; break;
        case FrameIntegrityOutcome::rejected: ++proof_.counts.rejected; break;
        case FrameIntegrityOutcome::unknown: ++proof_.counts.unknown; break;
        }
    }
public:
    FrameIntegrityAccumulator() = default;
    FrameIntegrityAccumulator(const FrameIntegrityAccumulator&) = delete;
    FrameIntegrityAccumulator& operator=(const FrameIntegrityAccumulator&) = delete;
    FrameIntegrityAccumulator(FrameIntegrityAccumulator&&) = delete;
    FrameIntegrityAccumulator& operator=(FrameIntegrityAccumulator&&) = delete;
    void begin(uint64_t epoch, uint64_t frameId, bool known = true) noexcept {
        if (lifetimeOutstanding_) carryUnknown_ |= frameIntegrityReason(FrameIntegrityReason::outstanding);
        proof_ = {};
        proof_.epoch = epoch; proof_.frameId = frameId;
        proof_.known = known && epoch && frameId && !carryUnknown_;
        proof_.reasons = std::exchange(carryUnknown_, 0);
    }
    void reset(uint64_t epoch, uint64_t frameId, bool known = true) noexcept { begin(epoch, frameId, known); }
    void invalidate(FrameIntegrityReason reason) noexcept {
        if (proof_.sealed) { carryUnknown_ |= frameIntegrityReason(reason); return; }
        proof_.known = false; proof_.reasons |= frameIntegrityReason(reason);
    }
    FrameIntegrityTicket start() noexcept {
        FrameIntegrityTicket ticket;
        if (proof_.sealed || !proof_.epoch || !proof_.frameId ||
            proof_.counts.attempted == (std::numeric_limits<uint64_t>::max)() ||
            lifetimeOutstanding_ == (std::numeric_limits<uint64_t>::max)()) { late(); return ticket; }
        ++proof_.counts.attempted; ++proof_.counts.outstanding; ++lifetimeOutstanding_;
        ticket.owner_ = this; ticket.epoch_ = proof_.epoch; ticket.frame_ = proof_.frameId;
        ticket.serial_ = ++nextTicket_;
        if (!ticket.serial_) { invalidate(FrameIntegrityReason::invalidState); ticket.owner_ = nullptr; }
        return ticket;
    }
    bool finish(FrameIntegrityTicket& ticket, FrameIntegrityOutcome result,
                FrameIntegrityReason reason = FrameIntegrityReason::none) noexcept {
        const bool owned = ticket.valid() && ticket.owner_ == this;
        const bool matches = owned && ticket.epoch_ == proof_.epoch &&
                             ticket.frame_ == proof_.frameId && !proof_.sealed && proof_.counts.outstanding;
        if (owned && lifetimeOutstanding_) --lifetimeOutstanding_;
        ticket.owner_ = nullptr; ticket.serial_ = 0;
        if (!matches) { late(); return false; }
        --proof_.counts.outstanding;
        outcome(result, reason);
        return true;
    }
    void record(FrameIntegrityOutcome result, FrameIntegrityReason reason = FrameIntegrityReason::none) noexcept {
        auto ticket = start();
        if (ticket.valid()) finish(ticket, result, reason);
    }
    void seal() noexcept {
        if (proof_.counts.outstanding) invalidate(FrameIntegrityReason::outstanding);
        proof_.sealed = true;
    }
    void cancel() noexcept {
        proof_.cancelled = true;
        if (!proof_.sealed) invalidate(FrameIntegrityReason::cancelled);
        else carryUnknown_ |= frameIntegrityReason(FrameIntegrityReason::cancelled);
    }
    FrameIntegrityProof snapshot() const noexcept { return proof_; }
    bool complete() const noexcept { return proof_.complete(); }
    FrameIntegrityPart part(uint32_t index, bool last) noexcept {
        if (last && index == UINT32_MAX) invalidate(FrameIntegrityReason::partOrder);
        if (last) seal();
        return {proof_, index, last ? index + 1 : 0};
    }
};

class FrameIntegrityReceipt {
    FrameIntegrityProof proof_;
    uint32_t nextPart_ = 0;
    bool open_ = false, valid_ = false;
    uint64_t lastEpoch_ = 0, lastFrame_ = 0;
public:
    void accept(const FrameIntegrityPart& part, bool first, bool last) noexcept {
        const auto previous = proof_;
        if (first) {
            const bool nextFrame = !lastEpoch_ || part.proof.epoch > lastEpoch_ ||
                (part.proof.epoch == lastEpoch_ && part.proof.frameId == lastFrame_ + 1);
            valid_ = !open_ && nextFrame && part.partIndex == 0 && part.proof.epoch && part.proof.frameId;
            nextPart_ = 0;
        } else {
            valid_ &= open_ && part.proof.epoch == previous.epoch && part.proof.frameId == previous.frameId &&
                      part.proof.counts.follows(previous.counts);
        }
        valid_ &= part.partIndex == nextPart_ && part.proof.counts.balanced() &&
                  part.proof.sealed == last && (last ? part.partCount == uint64_t(part.partIndex) + 1
                                                   : part.partCount == 0);
        proof_ = part.proof;
        if (!first) {
            proof_.known &= previous.known;
            proof_.cancelled |= previous.cancelled;
            proof_.reasons |= previous.reasons;
        }
        if (!valid_) {
            proof_.known = false;
            proof_.reasons |= frameIntegrityReason(FrameIntegrityReason::partOrder);
        }
        ++nextPart_;
        open_ = !last;
        if (last && part.proof.epoch && part.proof.frameId) {
            if (part.proof.epoch > lastEpoch_) { lastEpoch_ = part.proof.epoch; lastFrame_ = part.proof.frameId; }
            else if (part.proof.epoch == lastEpoch_ && part.proof.frameId > lastFrame_) lastFrame_ = part.proof.frameId;
        }
    }
    FrameIntegrityProof snapshot() const noexcept { return proof_; }
    bool complete() const noexcept { return proof_.complete(); }
};
}
