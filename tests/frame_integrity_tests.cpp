#include "runtime/native/frame_integrity.h"
#include <cstdio>
#include <stdexcept>
using namespace DarkRecomp::Native;
static void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
int main() {
    try {
        FrameIntegrityAccumulator source;
        FrameIntegrityReceipt received;
        source.begin(1, 1);
        source.record(FrameIntegrityOutcome::accepted);
        auto pending = source.start();
        const auto first = source.part(0, false);
        require(first.proof.counts.balanced() && first.proof.counts.outstanding == 1 && !first.proof.complete(),
                "Partial capture did not retain its outstanding ticket");
        received.accept(first, true, false);
        require(source.finish(pending, FrameIntegrityOutcome::fallback), "Owned ticket completion rejected");
        source.record(FrameIntegrityOutcome::safeEmpty);
        const auto last = source.part(1, true);
        received.accept(last, false, true);
        require(last.proof.complete() && received.complete() && last.proof.counts.attempted == 3 &&
                    last.proof.counts.accepted == 2 && last.proof.counts.fallback == 1 &&
                    last.proof.counts.safeEmpty == 1 && first.proof.counts.outstanding == 1,
                "Successful fallback/known empty lost completeness or mutated queued prefix");
        received.accept(source.part(1, true), false, true);
        require(!received.complete(), "Duplicate final packet qualified");

        for (auto reason : {FrameIntegrityReason::unsupported, FrameIntegrityReason::nonEquivalentFallback}) {
            FrameIntegrityAccumulator a;
            a.begin(2, 1);
            a.record(FrameIntegrityOutcome::accepted, reason);
            a.seal();
            require(a.snapshot().counts.balanced() && !a.complete(),
                    "Accepted counters with an unsafe reason qualified");
        }
        FrameIntegrityAccumulator dropped;
        dropped.begin(3, 1);
        dropped.record(FrameIntegrityOutcome::accepted);
        dropped.record(FrameIntegrityOutcome::rejected, FrameIntegrityReason::budget);
        auto unsafePrefix = dropped.part(0, false);
        dropped.record(FrameIntegrityOutcome::accepted);
        auto unsafeTail = dropped.part(1, true);
        FrameIntegrityReceipt unsafeReceipt;
        unsafeReceipt.accept(unsafePrefix, true, false);
        unsafeReceipt.accept(unsafeTail, false, true);
        require(!unsafeReceipt.complete(), "A later accepted draw erased an earlier loss");
        FrameIntegrityAccumulator unsafeReason;
        unsafeReason.begin(31, 1);
        unsafeReason.record(FrameIntegrityOutcome::accepted, FrameIntegrityReason::unsupported);
        auto reasonPrefix = unsafeReason.part(0, false);
        auto clearedReason = reasonPrefix;
        clearedReason.partIndex = 1; clearedReason.partCount = 2;
        clearedReason.proof.reasons = 0; clearedReason.proof.sealed = true;
        FrameIntegrityReceipt preservedReason;
        preservedReason.accept(reasonPrefix, true, false);
        preservedReason.accept(clearedReason, false, true);
        require(!preservedReason.complete(), "A later packet erased an unsafe accepted reason");

        // More than512 streamed parts, with a single missing/replayed middle.
        FrameIntegrityAccumulator many;
        FrameIntegrityReceipt contiguous, missing, duplicate, wrongIdentity;
        many.begin(4, 1);
        for (unsigned i = 0; i != 514; ++i) {
            many.record(FrameIntegrityOutcome::accepted);
            auto part = many.part(i, i == 513);
            contiguous.accept(part, i == 0, i == 513);
            if (i != 255) missing.accept(part, i == 0, i == 513);
            duplicate.accept(part, i == 0, i == 513);
            if (i == 255) duplicate.accept(part, false, false);
            if (i == 255) ++part.proof.epoch;
            wrongIdentity.accept(part, i == 0, i == 513);
        }
        require(contiguous.complete() && !missing.complete() && !duplicate.complete() && !wrongIdentity.complete(),
                "Multipart gap/replay/identity change escaped continuity checks");
        FrameIntegrityReceipt finalWithoutPrefix;
        finalWithoutPrefix.accept(many.part(513, true), false, true);
        require(!finalWithoutPrefix.complete(), "Sealed tail without its prefix qualified");
        FrameIntegrityReceipt replay;
        FrameIntegrityAccumulator one;
        one.begin(5, 1); one.record(FrameIntegrityOutcome::accepted);
        const auto once = one.part(0, true);
        replay.accept(once, true, true);
        require(replay.complete(), "Single complete frame failed");
        require(frameIntegrityCompleteForWorld(once.proof, once.proof, 5, 1) &&
                    !frameIntegrityCompleteForWorld(once.proof, once.proof, 6, 1) &&
                    !frameIntegrityCompleteForWorld(once.proof, once.proof, 5, 2),
                "World eligibility borrowed another epoch or presented-frame identity");
        replay.accept(once, true, true);
        require(!replay.complete(), "Completed frame replay qualified");

        FrameIntegrityAccumulator late;
        late.begin(6, 1);
        auto old = late.start();
        const auto sealed = late.part(0, true);
        require(!sealed.proof.complete(), "Outstanding capture was sealed complete");
        for (uint64_t frame = 2; frame != 5; ++frame) {
            late.begin(6, frame); late.record(FrameIntegrityOutcome::accepted); late.seal();
            require(!late.complete(), "Old live ticket was forgotten after another frame");
        }
        require(!late.finish(old, FrameIntegrityOutcome::accepted) && !sealed.proof.complete(),
                "Late completion repaired an immutable sealed proof");
        late.begin(6, 5); late.record(FrameIntegrityOutcome::accepted); late.seal();
        require(!late.complete(), "Late evidence did not contaminate the next frame");
        late.begin(6, 6); late.record(FrameIntegrityOutcome::accepted); late.seal();
        require(late.complete(), "Resolved late ticket prevented later clean frame recovery");

        FrameIntegrityAccumulator lost;
        lost.begin(7, 1);
        auto overwritten = lost.start();
        overwritten = lost.start(); // The first ticket is irretrievably lost.
        require(lost.finish(overwritten, FrameIntegrityOutcome::accepted), "Moved ticket could not finish");
        lost.seal();
        for (uint64_t frame = 2; frame != 5; ++frame) {
            lost.begin(7, frame); lost.record(FrameIntegrityOutcome::accepted); lost.seal();
            require(!lost.complete(), "Lost/move-overwritten ticket silently recovered");
        }
        FrameIntegrityAccumulator cancelled;
        cancelled.begin(8, 1); cancelled.record(FrameIntegrityOutcome::accepted);
        cancelled.cancel(); cancelled.seal();
        require(!cancelled.complete(), "Shutdown-cancelled frame qualified");
        FrameIntegrityAccumulator empty;
        empty.begin(9, 1); empty.seal();
        require(empty.complete() && empty.snapshot().counts.attempted == 0,
                "Generic recognized empty frame contract failed");
        require(!frameIntegrityCompleteForWorld(empty.snapshot(), empty.snapshot(), 9, 1),
                "Generic empty proof certified uninstrumented world work");
        // The app/analyzer separately prohibit zero attempts for counted world
        // frames; generic empty proof is useful for safe non-world diagnostics.
        auto forged = once;
        forged.proof.counts.attempted = 0;
        FrameIntegrityReceipt unbalanced;
        unbalanced.accept(forged, true, true);
        require(!unbalanced.complete(), "Unbalanced counters certified completeness");
        std::puts("FrameIntegrity: owned514-part proofs, safe fallback/empty, loss/reason/gap/replay, persistent tickets, shutdown and counter validation passed.");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FrameIntegrity failed: %s\n", error.what());
        return 1;
    }
}
