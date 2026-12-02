#include "runtime/native/frame_lifecycle.h"
#include "renderer/engine/video_provenance.h"
#include <cstdio>
#include <stdexcept>

using namespace DarkRecomp::Native;
static void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
static GuestLifecycleSnapshot readyGuest() {
    GuestLifecycleSnapshot guest;
    guest.application = 0x90000000;
    guest.client = 0x90100000;
    guest.localPlayerId = 7;
    guest.applicationKnown = guest.clientKnown = guest.playerReady = true;
    return guest;
}
int main() {
    try {
        FrameLifecycleSource source;
        FrameLifecycleAccumulator frame;
        source.publish(readyGuest());
        frame.begin(1, source.read());
        require(!frame.snapshot().ready(), "Disabled/unknown source certified gameplay");
        source.enable(true);
        auto guest = readyGuest();
        source.publish(guest);
        frame.begin(1, source.read());
        const auto queuedReady = frame.snapshot();
        require(queuedReady.ready(), "Validated ready client/player did not qualify");
        frame.begin(2, source.read(), queuedReady.lastSequence);
        require(!frame.snapshot().ready() && !frame.snapshot().updateFresh,
                "Render-only loop reused an old ready update as fresh gameplay");

        {
            FrameLifecycleSource updates;
            updates.enable(true);
            auto safe = readyGuest();
            updates.publish(safe);
            const auto previousCompleted = updates.read().completedSequence;
            FrameLifecycleAccumulator streamed;
            FrameLifecycleReceipt consumer;
            streamed.begin(100, updates.read(), previousCompleted);
            require(!streamed.snapshot().updateFresh, "A reused initial update was fresh");
            safe.updating = true;
            updates.publish(safe);
            streamed.observe(updates.read());
            consumer.accept(streamed.snapshot(), true, false);
            require(!consumer.snapshot().ready(), "An unfinished safe update qualified");
            safe.updating = false;
            updates.publish(safe);
            streamed.observe(updates.read());
            consumer.accept(streamed.snapshot(), false, true);
            require(streamed.snapshot().ready() && consumer.snapshot().ready() &&
                    streamed.snapshot().overlappedUpdate && !streamed.snapshot().crossedBlockedUpdate &&
                    updates.read().blockedSequence == 0,
                    "A completed ordinary ready update was treated as unsafe overlap");

            auto previous = streamed.snapshot().completedSequence;
            streamed.begin(101, updates.read(), previous);
            safe.updating = true;
            safe.preloading = true;
            updates.publish(safe); // Unsafe state occurs between part captures.
            safe.preloading = false;
            safe.updating = false;
            updates.publish(safe);
            streamed.observe(updates.read());
            require(!streamed.snapshot().ready() && streamed.snapshot().crossedBlockedUpdate,
                    "A cleared unsafe state inside an update escaped the semantic gate");
            previous = streamed.snapshot().completedSequence; // Excluded frames still consume it.
            streamed.begin(102, updates.read(), previous);
            require(!streamed.snapshot().ready() && !streamed.snapshot().updateFresh,
                    "A video/load-excluded update was replayed by a later ready frame");
            safe.updating = true;
            const auto blockedBefore = updates.read().blockedSequence;
            updates.publish(safe);
            streamed.observe(updates.read());
            require(!streamed.snapshot().ready() && streamed.snapshot().updating &&
                    updates.read().completedSequence == previous &&
                    updates.read().blockedSequence == blockedBefore,
                    "Unfinished update advanced completion or marked a semantic loading transition");
        }

        // An owned queued frame cannot borrow the next frame's loading state.
        guest.preloading = true;
        source.publish(guest);
        frame.begin(2, source.read());
        auto queuedLoading = frame.snapshot();
        require(!queuedLoading.ready() && queuedLoading.preloading && queuedReady.ready(),
                "Queue snapshot was mutable or preloading qualified");
        guest.preloading = false;
        source.publish(guest);
        frame.observe(source.read());
        require(!frame.snapshot().ready() && frame.snapshot().preloading,
                "Later readiness erased an earlier loading part");
        FrameLifecycleReceipt received;
        received.accept(queuedReady, true, true);
        require(received.snapshot().ready() && received.snapshot().frameId == 1,
                "Consumer read current source state instead of queued frame1");
        received.accept(queuedLoading, true, true);
        require(!received.snapshot().ready() && received.snapshot().frameId == 2,
                "Queued loading frame borrowed frame3 readiness");

        // Every disqualifier is independently exercised, including recognized
        // app with no recognized client, no actor/state, and pending profile IO.
        for (unsigned reason = 0; reason != 10; ++reason) {
            guest = readyGuest();
            switch (reason) {
            case 0: guest.applicationKnown = false; break;
            case 1: guest.clientKnown = false; break;
            case 2: guest.updating = true; break;
            case 3: guest.pendingCallback = true; break;
            case 4: guest.clientInactive = true; break;
            case 5: guest.clientGui = true; break;
            case 6: guest.clientGuiOwner = true; break;
            case 7: guest.playerReady = false; break;
            case 8: guest.localPlayerId = 0; break;
            case 9: guest.client = 0; break;
            }
            source.publish(guest);
            frame.begin(3 + reason, source.read());
            require(!frame.snapshot().ready(), "Unready/unknown lifecycle state certified gameplay");
        }
        guest = readyGuest();
        source.publish(guest);
        frame.begin(20, source.read());
        const auto firstPart = frame.snapshot();
        guest.preloading = true;
        source.publish(guest);
        guest.preloading = false;
        source.publish(guest);
        frame.observe(source.read());
        require(!frame.snapshot().ready() && frame.snapshot().crossedBlockedUpdate,
                "Transient preload between streamed parts escaped the gate");
        received.accept(firstPart, true, false);
        received.accept(frame.snapshot(), false, true);
        require(!received.snapshot().ready(), "Unsafe final part was requalified");

        frame.begin(21, source.read());
        received.accept(frame.snapshot(), false, true);
        require(!received.snapshot().ready(), "Final part without first part qualified");
        received.accept(frame.snapshot(), true, false);
        auto wrongFrame = frame.snapshot();
        ++wrongFrame.frameId;
        received.accept(wrongFrame, false, true);
        require(!received.snapshot().ready(), "Parts from different guest frames qualified");
        frame.begin(22, source.read());
        guest.client += 0x10000;
        source.publish(guest);
        frame.observe(source.read());
        require(!frame.snapshot().ready() && !frame.snapshot().identityConsistent,
                "A different ready client replaced the frame's owned identity");

        // Use the production texture-owner join: either owned Y/UV plane in
        // any sampled world slot identifies video without shader-name tests.
        VideoProvenanceRegistry videos;
        require(!videos.observe({0, 0x82097CF8, 0x00110012}), "Null owner accepted");
        require(!videos.observe({0x91000000, 123, 0x00110012}), "Unknown owner type accepted");
        require(videos.observe({0x91000000, 0x82097CF8, 0x00110012}), "WMV owner rejected");
        require(videos.observe({0x92000000, 0x82097E38, 0x00210022}), "Theora owner rejected");
        std::array<uint16_t,16> ids{};
        ids[13] = 0x12;
        auto validOwner = [](const VideoOwnerProvenance&) { return true; };
        require(videos.classify(1u << 13, ids, validOwner) == VideoDrawEvidence::video,
                "World-path chroma plane escaped video provenance");
        require(videos.classify(0, ids, validOwner) == VideoDrawEvidence::none,
                "Unsampled stale binding counted as video");
        require(videos.classify(1u << 13, ids, [](auto&) { return false; }) == VideoDrawEvidence::unknown,
                "Destroyed/reused owner silently certified a non-video draw");
        frame.begin(23, source.read());
        frame.noteVideo();
        frame.observe(source.read());
        require(!frame.snapshot().ready() && frame.snapshot().containsVideo,
                "Video was erased across a frame-part boundary");
        frame.begin(24, source.read());
        frame.noteVideo(false);
        require(!frame.snapshot().ready() && !frame.snapshot().videoProvenanceKnown,
                "Unknown video selection certified gameplay");
        for (unsigned i = 0; i != 64; ++i)
            videos.observe({0x93000000u + i * 256, 0x82097CF8, (0x100u + i) << 16 | (0x200u + i)});
        require(videos.classify(0, ids, validOwner) == VideoDrawEvidence::unknown,
                "Bounded owner-registry overflow silently lost provenance");
        std::puts("FrameLifecycle: owned queue association, ready/preload/GUI/pending/player/unknown, multipart transitions and WMV/Theora world-video provenance passed.");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FrameLifecycle failed: %s\n", error.what());
        return 1;
    }
}
