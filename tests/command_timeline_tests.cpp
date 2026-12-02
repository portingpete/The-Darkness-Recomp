#include "renderer/metal/command_timeline.h"
#include <bit>
#include <cstdio>
#include <limits>
#include <memory>
#include <stdexcept>
#include <type_traits>

using DarkRecomp::Metal::CommandTimeline;
namespace {
void require(bool value, const char *message) {
    if (!value)
        throw std::runtime_error(message);
}
bool sameBits(double a, double b) {
    return std::bit_cast<std::uint64_t>(a) == std::bit_cast<std::uint64_t>(b);
}
void selectionAndAssociation() {
    auto timeline = std::make_unique<CommandTimeline>(7000, 3);
    require(timeline->capturing() && !timeline->captureStarted() &&
                timeline->records().empty() && !timeline->allCompleted() &&
                !timeline->readyToFlush(), "Empty timeline claimed a completed capture");
    const auto uploadBefore = timeline->beginCommand(1.0);
    require(!timeline->selectSubmission(uploadBefore, 0, 0, 1.1),
            "Pre-boundary upload started capture");
    const auto below = timeline->beginCommand(2.0);
    require(!timeline->selectSubmission(below, 6999, 1, 2.1) &&
                timeline->selectedCount() == 0, "Start frame lower boundary changed");
    // Creation and submission order need not be identical. Every actual
    // submission after activation must retain its original creation serial.
    const auto earlierCreation = timeline->beginCommand(3.0);
    const auto firstCreation = timeline->beginCommand(4.0);
    const auto first = timeline->selectSubmission(firstCreation, 7000, 2, 4.1);
    require(bool(first) && timeline->captureStarted() &&
                !timeline->selectSubmission(firstCreation, 7000, 2, 4.2),
            "Boundary command missing or copied creation selected twice");
    const auto upload = timeline->selectSubmission(earlierCreation, 0, 3, 4.3);
    const auto final = timeline->selectSubmission(timeline->beginCommand(5.0), 7001, 1, 5.1);
    require(bool(upload) && bool(final) && timeline->full() && !timeline->capturing() &&
                timeline->selectedCount() == 3 && timeline->outstandingCount() == 3,
            "Upload/frame0 gap or cap admission changed");
    require(!timeline->beginCommand(6.0) &&
                !timeline->selectSubmission(uploadBefore, 7002, 0, 6.1),
            "Full timeline admitted another command");
    require(timeline->afterCommit(first, 4.5) && timeline->afterCommit(upload, 4.6) &&
                timeline->afterCommit(final, 5.2), "Commit token association failed");
    require(timeline->complete(final, 4, 5.05, 5.10, 5.15, 5.18, 6.0, 13) &&
                timeline->complete(first, 4, 4.05, 4.10, 4.15, 4.25, 6.1, 11),
            "Out-of-order completion rejected an owned token");
    require(!timeline->readyToFlush() && timeline->completedCount() == 2 &&
                timeline->outstandingCount() == 1,
            "Full capture flushed before all commands completed");
    require(timeline->complete(upload, 4, 4.3, 4.35, 4.4, 4.55, 6.2, 0) &&
                timeline->readyToFlush() && timeline->outstandingCount() == 0 &&
                !timeline->failed(), "Final completion did not close capture");
    const auto rows = timeline->records();
    require(rows[0].serial == firstCreation.serial && rows[0].frameId == 7000 &&
                rows[0].created == 4 && rows[0].pendingCount == 2 &&
                rows[0].integrityEpoch == 11 && rows[0].observedHost == 6.1 &&
                rows[1].serial == earlierCreation.serial && rows[1].frameId == 0 &&
                rows[1].created == 3 && rows[1].integrityEpoch == 0 &&
                rows[2].frameId == 7001 && rows[2].integrityEpoch == 13,
            "Completion reordered slots, borrowed an epoch, or lost original identity");
    require(rows[0].gpuTimesKnown && rows[0].gpuEnd < rows[0].commitAfter &&
                rows[2].kernelTimesKnown && rows[2].gpuTimesKnown,
            "GPU-before-commit-return incorrectly invalidated independent timestamps");
    require(!timeline->afterCommit(first, 100) &&
                !timeline->complete(first, 5, 100, 101, 102, 103, 104, 99, true) &&
                rows[0].actualStatus == 4 && rows[0].integrityEpoch == 11 &&
                rows[0].commitAfter == 4.5 && timeline->completedCount() == 3,
            "Completed slot or counters were overwritten by a duplicate observation");
}
void rawInvalidTimesAndStatus() {
    auto timeline = std::make_unique<CommandTimeline>(1, 3);
    const double nan = std::bit_cast<double>(std::uint64_t{0x7ff8000000000123});
    const double inf = std::numeric_limits<double>::infinity();
    const auto a = timeline->selectSubmission(timeline->beginCommand(-0.0), 1, 0, nan);
    require(timeline->afterCommit(a, inf) &&
                timeline->complete(a, 5, 0, -1, nan, inf, -0.0, 0, true),
            "Invalid raw timestamps were discarded instead of recorded");
    const auto b = timeline->selectSubmission(timeline->beginCommand(2), 0, 1, 2.1);
    require(timeline->complete(b, 999, 9, 8, 7, 6, nan, 22),
            "Unknown platform status or reversed raw interval was discarded");
    const auto c = timeline->selectSubmission(timeline->beginCommand(3), 2, 2, 3.1);
    require(timeline->afterCommit(c, 3.2) &&
                timeline->complete(c, 4, 4, 4, 5, 5, 6, 23),
            "Finite zero-duration interval was discarded");
    const auto rows = timeline->records();
    require(sameBits(rows[0].created, -0.0) && sameBits(rows[0].commitBefore, nan) &&
                rows[0].commitAfter == inf && sameBits(rows[0].gpuStart, nan) &&
                rows[0].gpuEnd == inf && sameBits(rows[0].observedHost, -0.0) &&
                rows[0].kernelStart == 0 && rows[0].kernelEnd == -1 &&
                rows[0].actualStatus == 5 && rows[0].failed &&
                !rows[0].createdKnown && !rows[0].commitBeforeKnown &&
                !rows[0].commitAfterKnown && !rows[0].kernelTimesKnown &&
                !rows[0].gpuTimesKnown && !rows[0].observedHostKnown,
            "Invalid/NaN payload/raw sign bits were normalized or claimed known");
    require(rows[1].actualStatus == 999 && !rows[1].failed &&
                !rows[1].afterCommitRecorded && !rows[1].commitAfterKnown &&
                rows[1].kernelStart == 9 && rows[1].kernelEnd == 8 &&
                rows[1].gpuStart == 7 && rows[1].gpuEnd == 6 &&
                !rows[1].kernelTimesKnown && !rows[1].gpuTimesKnown &&
                !rows[1].observedHostKnown && sameBits(rows[1].observedHost, nan),
            "Portable recorder interpreted status, reordered time, or invented a commit return");
    require(rows[2].kernelTimesKnown && rows[2].gpuTimesKnown &&
                timeline->failed() && timeline->failedCount() == 1 &&
                timeline->readyToFlush(),
            "Failure accounting confused observed completion with successful GPU work");
}
void tokenOwnershipAndPartial() {
    auto a = std::make_unique<CommandTimeline>(10, 4);
    auto b = std::make_unique<CommandTimeline>(10, 4);
    const auto creation = a->beginCommand(1);
    require(!b->selectSubmission(creation, 10, 0, 1.1),
            "Another recorder consumed an unowned creation");
    const auto tokenA = a->selectSubmission(creation, 10, 0, 1.1);
    const auto tokenB = b->selectSubmission(b->beginCommand(1), 10, 0, 1.1);
    require(tokenA.serial == tokenB.serial && tokenA.slot == tokenB.slot &&
                !b->afterCommit(tokenA, 1.2) &&
                !b->complete(tokenA, 4, 1, 2, 3, 4, 5, 8),
            "Coincident serial/slot accepted a foreign token");
    require(!a->afterCommit({}, 1) && !a->complete({}, 4, 1, 2, 3, 4, 5, 8),
            "Invalid default token modified storage");
    require(a->complete(tokenA, 4, 1, 2, 3, 4, 5, 8) && a->allCompleted() &&
                !a->full() && !a->readyToFlush() && a->capturing() &&
                a->records().size() == 1 && a->outstandingCount() == 0,
            "Partial shutdown storage claimed a full completed capture");
    require(b->records().size() == 1 && !b->records()[0].completed &&
                b->outstandingCount() == 1,
            "Foreign-token rejection damaged the actual pending command");
}
void fixedBounds() {
    for (std::size_t invalid : {std::size_t{0}, CommandTimeline::maximumRecords + 1}) {
        bool threw = false;
        try { auto ignored = std::make_unique<CommandTimeline>(7000, invalid); }
        catch (const std::invalid_argument &) { threw = true; }
        require(threw, "Invalid capacity accepted");
    }
    auto timeline = std::make_unique<CommandTimeline>();
    require(timeline->startFrame() == 7000 && timeline->capacity() == 512,
            "Default capture boundary/cap changed");
    CommandTimeline::Token last;
    for (std::size_t i = 0; i < 512; ++i) {
        last = timeline->selectSubmission(timeline->beginCommand(double(i + 1)),
                                         i ? 0 : 7000, i, double(i + 2));
        require(bool(last) && last.slot == i && timeline->afterCommit(last, double(i + 3)),
                "Fixed-capacity slot admission failed");
        if (i != 511)
            require(timeline->complete(last, 4, 1, 2, 3, 4, 5, 0),
                    "Fixed-capacity completion association failed");
    }
    require(timeline->full() && timeline->records().size() == 512 &&
                timeline->outstandingCount() == 1 && !timeline->readyToFlush() &&
                !timeline->beginCommand(1000), "512th slot boundary overran or flushed early");
    require(timeline->complete(last, 4, 1, 2, 3, 4, 5, 0) && timeline->readyToFlush(),
            "512 completed commands did not make a full flush eligible");
}
static_assert(std::is_same_v<decltype(std::declval<const CommandTimeline &>().records()),
                             std::span<const CommandTimeline::Record>>);
} // namespace
int main() {
    try {
        selectionAndAssociation();
        rawInvalidTimesAndStatus();
        tokenOwnershipAndPartial();
        fixedBounds();
        std::puts("Command timeline contracts passed.");
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "Command timeline contract failed: %s\n", error.what());
        return 1;
    }
}
