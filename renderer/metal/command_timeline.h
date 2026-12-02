#pragma once
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>

namespace DarkRecomp::Metal {
// Single-owner diagnostic storage. The caller opts in, allocates this object,
// reads every clock/API value, and decides how to serialize the const records.
// Times remain in their supplied units; no GPU-busy or status interpretation is
// performed here. In particular GPU work may begin before commit() returns.
class CommandTimeline {
  public:
    static constexpr std::size_t maximumRecords = 512;
    struct Creation {
        std::uint64_t serial = 0;
        double created = 0;
        bool valid() const noexcept { return owner_ && serial != 0; }
        explicit operator bool() const noexcept { return valid(); }
      private:
        const CommandTimeline *owner_ = nullptr;
        friend class CommandTimeline;
    };
    struct Token {
        std::size_t slot = maximumRecords;
        std::uint64_t serial = 0;
        bool valid() const noexcept { return owner_ && slot < maximumRecords && serial != 0; }
        explicit operator bool() const noexcept { return valid(); }
      private:
        const CommandTimeline *owner_ = nullptr;
        friend class CommandTimeline;
    };
    struct Record {
        std::uint64_t serial = 0, frameId = 0;
        std::size_t pendingCount = 0;
        double created = 0, commitBefore = 0, commitAfter = 0;
        std::uint64_t actualStatus = 0;
        double kernelStart = 0, kernelEnd = 0, gpuStart = 0, gpuEnd = 0, observedHost = 0;
        std::uint64_t integrityEpoch = 0;
        bool afterCommitRecorded = false, completed = false, failed = false;
        bool createdKnown = false, commitBeforeKnown = false, commitAfterKnown = false;
        bool kernelTimesKnown = false, gpuTimesKnown = false, observedHostKnown = false;
    };

    explicit CommandTimeline(std::uint64_t startFrame = 7000,
                             std::size_t capacity = maximumRecords)
        : startFrame_(startFrame), capacity_(capacity) {
        if (!capacity || capacity > maximumRecords)
            throw std::invalid_argument("Command timeline capacity must be between 1 and 512");
    }
    CommandTimeline(const CommandTimeline &) = delete;
    CommandTimeline &operator=(const CommandTimeline &) = delete;
    CommandTimeline(CommandTimeline &&) = delete;
    CommandTimeline &operator=(CommandTimeline &&) = delete;

    Creation beginCommand(double hostSeconds) noexcept {
        Creation creation;
        if (!capturing() || nextSerial_ == std::numeric_limits<std::uint64_t>::max())
            return creation;
        creation.serial = ++nextSerial_;
        creation.created = hostSeconds;
        creation.owner_ = this;
        return creation;
    }
    Token selectSubmission(Creation creation, std::uint64_t frameId,
                           std::size_t pendingCount, double commitBefore) noexcept {
        if (!creation || creation.owner_ != this || creation.serial > nextSerial_ || full())
            return {};
        // Selection follows actual submission order, not creation order. A
        // copied Creation cannot allocate a second slot for the same command.
        for (std::size_t i = 0; i < selected_; ++i)
            if (records_[i].serial == creation.serial)
                return {};
        if (!started_ && frameId < startFrame_)
            return {};
        started_ = true;
        Token token;
        token.slot = selected_++;
        token.serial = creation.serial;
        token.owner_ = this;
        auto &record = records_[token.slot];
        record.serial = creation.serial;
        record.frameId = frameId;
        record.pendingCount = pendingCount;
        record.created = creation.created;
        record.commitBefore = commitBefore;
        record.createdKnown = pointKnown(record.created);
        record.commitBeforeKnown = pointKnown(commitBefore);
        return token;
    }
    bool afterCommit(Token token, double hostSeconds) noexcept {
        auto *record = find(token);
        if (!record || record->afterCommitRecorded || record->completed)
            return false;
        record->commitAfter = hostSeconds;
        record->commitAfterKnown = pointKnown(hostSeconds);
        record->afterCommitRecorded = true;
        return true;
    }
    // failed is an explicit platform observation, not derived from actualStatus.
    // Completion freezes this slot, including invalid/error values. A failed
    // command still counts as observed for flushing the diagnostic, not as
    // successful gameplay or a valid GPU timing interval.
    bool complete(Token token, std::uint64_t actualStatus, double kernelStart,
                  double kernelEnd, double gpuStart, double gpuEnd,
                  double observedHost, std::uint64_t integrityEpoch,
                  bool failed = false) noexcept {
        auto *record = find(token);
        if (!record || record->completed)
            return false;
        record->actualStatus = actualStatus;
        record->kernelStart = kernelStart;
        record->kernelEnd = kernelEnd;
        record->gpuStart = gpuStart;
        record->gpuEnd = gpuEnd;
        record->observedHost = observedHost;
        record->integrityEpoch = integrityEpoch;
        record->kernelTimesKnown = intervalKnown(kernelStart, kernelEnd);
        record->gpuTimesKnown = intervalKnown(gpuStart, gpuEnd);
        record->observedHostKnown = pointKnown(observedHost);
        record->failed = failed;
        record->completed = true;
        ++completed_;
        failed_ += failed;
        return true;
    }

    std::span<const Record> records() const noexcept { return {records_.data(), selected_}; }
    std::uint64_t startFrame() const noexcept { return startFrame_; }
    std::size_t capacity() const noexcept { return capacity_; }
    std::size_t selectedCount() const noexcept { return selected_; }
    std::size_t completedCount() const noexcept { return completed_; }
    std::size_t outstandingCount() const noexcept { return selected_ - completed_; }
    std::size_t failedCount() const noexcept { return failed_; }
    bool failed() const noexcept { return failed_ != 0; }
    bool captureStarted() const noexcept { return started_; }
    // True before the first selected frame too: its creation time is needed.
    bool capturing() const noexcept { return !full(); }
    bool full() const noexcept { return selected_ == capacity_; }
    bool allCompleted() const noexcept { return selected_ != 0 && selected_ == completed_; }
    bool readyToFlush() const noexcept { return full() && allCompleted(); }

  private:
    static bool pointKnown(double value) noexcept { return std::isfinite(value) && value > 0; }
    static bool intervalKnown(double first, double last) noexcept {
        return pointKnown(first) && pointKnown(last) && last >= first;
    }
    Record *find(Token token) noexcept {
        if (!token || token.owner_ != this || token.slot >= selected_ ||
            records_[token.slot].serial != token.serial)
            return nullptr;
        return &records_[token.slot];
    }
    const std::uint64_t startFrame_;
    const std::size_t capacity_;
    std::array<Record, maximumRecords> records_{};
    std::uint64_t nextSerial_ = 0;
    std::size_t selected_ = 0, completed_ = 0, failed_ = 0;
    bool started_ = false;
};
} // namespace DarkRecomp::Metal
