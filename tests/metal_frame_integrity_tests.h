#pragma once
#include "metal_unused_depth_tests.h"
#include "runtime/native/frame_integrity.h"
#include "runtime/native/graphics_settings.h"
#include <utility>

namespace DarkRecomp::MetalFrameIntegrityRegression {
using namespace Native;
namespace U = MetalUnusedDepthRegression;
inline void require(bool value, const char *message) {
    if (!value)
        throw std::runtime_error(message);
}
struct Collection {
    Collection() {
        require(!integrityCollectionEpoch(), "Integrity fixture requires an isolated collection epoch");
        setFrameIntegrityCollectionEnabled(true);
    }
    ~Collection() { setFrameIntegrityCollectionEnabled(false); }
};
struct Settings {
    Native::GraphicsSettings saved = Native::graphicsSettings();
    ~Settings() { Native::setGraphicsSettings(saved); }
};
inline PreviewFramePart packet(FrameIntegrityAccumulator &source, uint32_t index, bool first, bool last) {
    PreviewFramePart p;
    p.first = first;
    p.last = last;
    p.integrity = source.part(index, last);
    return p;
}
inline std::vector<SimpleMesh> colored(EngineVector color) {
    U::Batch batch;
    batch.commands = {U::clear(U::extent, 0, 0), U::command(U::draw(color))};
    U::present(batch);
    return batch.commands;
}
inline std::vector<SimpleMesh> rejectedDraw() {
    auto commands = colored({1, 0, 0, 1});
    auto invalid = std::make_shared<WorldDraw>(*commands[1].world);
    invalid->geometry.vertices.reset();
    commands[1].world = invalid;
    return commands;
}
inline void run() {
    Settings restoreSettings;
    auto settings = Native::graphicsSettings();
    settings.antialiasing = Native::AntialiasingMode::Off;
    require(Native::setGraphicsSettings(settings), "Select deterministic integrity fixture settings");
    {
        Collection collection;
        const auto epoch = integrityCollectionEpoch();
        NSView *view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, U::extent, U::extent)];
        EnginePreviewMetal renderer((__bridge void *)view, U::extent, U::extent, 1);
        std::vector<FrameIntegrityProof> expected;
        uint64_t nextId = 1;
        const auto submit = [&](const std::vector<SimpleMesh> &commands, uint64_t sourceId = 0,
                                bool display = false) {
            FrameIntegrityAccumulator source;
            source.begin(epoch, sourceId ? sourceId : nextId);
            for (size_t i = 0; i < commands.size(); ++i)
                source.record(FrameIntegrityOutcome::accepted);
            renderer.render(commands, packet(source, 0, true, true));
            require(!renderer.frameIntegrity().sealed,
                    "Tail marker alone must not publish a sealed encode receipt");
            if (display)
                renderer.copyToDisplay();
            else
                renderer.submitToGpu();
            auto proof = renderer.frameIntegrity();
            require(proof.epoch == epoch && proof.frameId == nextId && proof.sealed && proof.counts.balanced(),
                    "Encode receipt must retain this exact logical frame identity");
            expected.push_back(proof);
            ++nextId;
            return proof;
        };
        require(submit(colored({1, 0, 0, 1})).complete(), "Complete real render/resolve/present must qualify");
        auto rejected = submit(rejectedDraw());
        require(!rejected.complete() && rejected.counts.rejected == 1 && renderer.worldPresented(),
                "A presented frame with an omitted world draw must remain incomplete");

        // A failed resolve can otherwise present the previous frame's cached
        // destination. Its visible stale image cannot establish completeness.
        auto failedResolve = colored({0, 0, 1, 1});
        auto badResolve = std::make_shared<WorldResolve>(*failedResolve[2].worldResolve);
        badResolve->destination.format = 0xffff;
        failedResolve[2].worldResolve = badResolve;
        auto lostResolve = submit(failedResolve);
        require(!lostResolve.complete() && lostResolve.counts.rejected == 1 && renderer.worldPresented(),
                "Rejected resolve followed by stale successful present must not qualify");
        auto clippedResolve = colored({0, 0, 1, 1});
        auto noCopy = std::make_shared<WorldResolve>(*clippedResolve[2].worldResolve);
        noCopy->rectangle = {U::extent, 0, U::extent + 8, U::extent};
        clippedResolve[2].worldResolve = noCopy;
        auto lostCopy = submit(clippedResolve);
        require(!lostCopy.complete() && lostCopy.counts.rejected == 1 && renderer.worldPresented(),
                "A nonempty resolve request that encodes no transfer cannot borrow its stale destination");

        SimpleMesh missing;
        missing.worldPresent = std::make_shared<WorldTexture>(WorldTexture{89990, 89991, U::extent,
                                                                          U::extent, 6, 0});
        auto lostPresent = submit({missing});
        require(!lostPresent.complete() && lostPresent.counts.rejected == 1 && !renderer.worldPresented(),
                "Missing resolved frontbuffer must remain incomplete after end marker");

        auto emptyScissor = colored({1, 0, 0, 1});
        auto clipped = std::make_shared<WorldDraw>(*emptyScissor[1].world);
        U::scissor(*clipped, 8, 8, 8, 8);
        emptyScissor[1].world = clipped;
        auto safe = submit(emptyScissor);
        require(safe.complete() && safe.counts.safeEmpty == 1,
                "Proven empty scissor must be distinguished from rejected geometry");
        auto emptyImmediate = colored({0, 1, 0, 1});
        emptyImmediate.insert(emptyImmediate.begin() + 1, SimpleMesh{});
        safe = submit(emptyImmediate);
        require(safe.complete() && safe.counts.safeEmpty == 1,
                "An immediate command without primitives is safely empty");
        SimpleMesh absentVertices;
        absentVertices.indices = {0, 0, 0};
        auto droppedImmediate = colored({0, 1, 0, 1});
        droppedImmediate.insert(droppedImmediate.begin() + 1, absentVertices);
        auto dropped = submit(droppedImmediate);
        require(!dropped.complete() && dropped.counts.rejected == 1,
                "Indexed immediate work without vertices is missing work, not a safely empty command");

        auto radial = colored({0, 0, 0, 1});
        auto fallback = std::make_shared<WorldDraw>(*radial[1].world);
        fallback->material = WorldMaterial::post;
        fallback->fragmentName = "XREngine_RadialBlurInvert";
        auto red = std::make_shared<ColorImage>();
        red->width = red->height = 1;
        red->pixels = {255, 0, 0, 255};
        fallback->textures[0] = red;
        radial[1].world = fallback;
        auto equivalent = submit(radial);
        require(equivalent.complete() && equivalent.counts.fallback == 1 && !equivalent.counts.rejected,
                "Authorized black-texture fallback must record a successful equivalent path");
        renderer.waitForGpu();
        require(renderer.readPixel(8, 8) == 0xffffffff,
                "Radial black fallback must execute its actual white-output shader control");
        auto unsupportedLive = std::make_shared<WorldDraw>(*fallback);
        unsupportedLive->capturedUnsupportedSamplerMask = 1;
        radial[1].world = unsupportedLive;
        auto approximateSampler = submit(radial);
        require(!approximateSampler.complete() && approximateSampler.counts.unknown == 1 &&
                    (approximateSampler.reasons & frameIntegrityReason(FrameIntegrityReason::nonEquivalentFallback)),
                "A live unsupported captured sampler must not certify default sampling as equivalent");
        auto unusedSampler = colored({0, 1, 0, 1});
        auto dead = std::make_shared<WorldDraw>(*unusedSampler[1].world);
        dead->capturedUnsupportedSamplerMask = 1u << 3;
        unusedSampler[1].world = dead;
        require(submit(unusedSampler).complete(),
                "An unsupported captured sampler unused by actual fragment reflection must not reject work");
        auto missingRequired = std::make_shared<WorldDraw>(*fallback);
        missingRequired->textures[0].reset();
        radial[1].world = missingRequired;
        auto absent = submit(radial);
        require(!absent.complete() && absent.counts.rejected == 1,
                "Missing required texture0 must not borrow the optional black fallback contract");

        // Exercise the cold ShadowProj:T1 record without changing the missing
        // input outcome or allowing a later GPU completion to certify it.
        auto projector = std::make_shared<WorldDraw>(*fallback);
        projector->fragmentName = "XREngine_ShadowProj";
        projector->fragmentFlags = 8;
        projector->fragmentConstants[9] = {1, 1, 0, 0};
        radial[1].world = projector;
        auto missingProjector = submit(radial);
        require(!missingProjector.complete() && missingProjector.counts.rejected == 1 &&
                    (missingProjector.reasons & frameIntegrityReason(FrameIntegrityReason::missingInput)),
                "Missing ShadowProj:T1 must retain its actual rejected encode/GPU receipt");
        projector = std::make_shared<WorldDraw>(*projector);
        projector->textureObjects[1] = {89980, 89981, U::extent, U::extent, 6, 0};
        radial[1].world = projector;
        missingProjector = submit(radial);
        require(!missingProjector.complete() && missingProjector.counts.rejected == 1 &&
                    (missingProjector.reasons & frameIntegrityReason(FrameIntegrityReason::missingInput)),
                "Missing exact resolved ShadowProj:T1 key must remain rejected without repair");

        auto wrongIdentity = submit(colored({0, 1, 0, 1}), nextId + 100);
        require(!wrongIdentity.complete() &&
                    (wrongIdentity.reasons & frameIntegrityReason(FrameIntegrityReason::identity)),
                "Source/encode frame mismatch must fail closed without relabeling GPU work");

        FrameIntegrityAccumulator source;
        source.begin(epoch, nextId);
        source.record(FrameIntegrityOutcome::accepted);
        renderer.render({U::clear(U::extent, 0, 0)}, packet(source, 0, true, false));
        require(renderer.frameInProgress() && !renderer.frameIntegrity().complete(),
                "A partial frame must remain unsealed");
        auto tail = colored({0, 0, 1, 1});
        tail.erase(tail.begin());
        for (size_t i = 0; i < tail.size(); ++i)
            source.record(FrameIntegrityOutcome::accepted);
        renderer.render(tail, packet(source, 1, false, true));
        renderer.submitToGpu();
        auto split = renderer.frameIntegrity();
        require(split.complete() && split.frameId == nextId,
                "Consecutive partial packets must seal only their matching complete frame");
        expected.push_back(split);
        ++nextId;

        settings.antialiasing = Native::AntialiasingMode::SMAA;
        require(Native::setGraphicsSettings(settings), "Select existing approximate AA fallback");
        auto approximate = submit(colored({0, 1, 0, 1}), 0, true);
        require(!approximate.complete(), "Requested SMAA replaced by FXAA cannot certify requested work");
        // A missing drawable is independently incomplete. If one was available,
        // the requested unsupported AA must have been classified as unknown.
        require(approximate.counts.rejected ||
                    (approximate.counts.unknown &&
                     (approximate.reasons & frameIntegrityReason(FrameIntegrityReason::nonEquivalentFallback))),
                "Approximate display fallback requires an explicit incomplete outcome");
        settings.antialiasing = Native::AntialiasingMode::Off;
        require(Native::setGraphicsSettings(settings), "Restore native AA control");
        require(submit(colored({0, 0, 1, 1})).complete(),
                "A clean later frame must not borrow or erase an earlier rejected receipt");

        // Closing collection cannot invalidate already sealed successful GPU
        // submissions or make later failures borrow their immutable receipts.
        setFrameIntegrityCollectionEnabled(false);
        renderer.waitForGpu();
        std::vector<MetalFrameTimings> completed;
        renderer.takeCompletedTimings(completed);
        require(completed.size() == expected.size(), "Every complete logical command has one GPU record");
        for (size_t i = 0; i < expected.size(); ++i) {
            const auto &gpu = completed[i];
            const auto &proof = gpu.completedIntegrity;
            const auto &wanted = expected[i];
            require(gpu.gpuSucceeded && gpu.completedFrameId == i + 1 &&
                        gpu.submittedFrameId == gpu.completedFrameId && proof.frameId == gpu.completedFrameId &&
                        proof.epoch == epoch && proof.complete() == wanted.complete() &&
                        proof.known == wanted.known && proof.sealed == wanted.sealed &&
                        proof.cancelled == wanted.cancelled &&
                        proof.reasons == wanted.reasons && proof.counts.attempted == wanted.counts.attempted &&
                        proof.counts.accepted == wanted.counts.accepted &&
                        proof.counts.outstanding == wanted.counts.outstanding &&
                        proof.counts.rejected == wanted.counts.rejected && proof.counts.unknown == wanted.counts.unknown &&
                        proof.counts.safeEmpty == wanted.counts.safeEmpty && proof.counts.fallback == wanted.counts.fallback,
                    "GPU completion must retain the exact submitted receipt, including rejected work");
        }
    }
    {
        Collection collection;
        const auto epoch = integrityCollectionEpoch();
        NSView *view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, U::extent, U::extent)];
        EnginePreviewMetal renderer((__bridge void *)view, U::extent, U::extent, 1);
        FrameIntegrityAccumulator source;
        source.begin(epoch, 1);
        source.record(FrameIntegrityOutcome::accepted);
        renderer.render({U::clear(U::extent, 0, 0)}, packet(source, 0, true, false));
        unsigned blocked = 0;
        try { renderer.submitToGpu(); } catch (const std::logic_error &) { ++blocked; }
        try { renderer.copyToDisplay(); } catch (const std::logic_error &) { ++blocked; }
        try { renderer.readPixel(0, 0); } catch (const std::logic_error &) { ++blocked; }
        require(blocked == 3, "No read/present/submit API may publish a partial logical GPU frame");
        renderer.waitForGpu();
        require(renderer.timings().submittedFrameId == 0, "Partial wait must not submit remaining work");
        setFrameIntegrityCollectionEnabled(false);
        renderer.waitForGpu();
        require(renderer.frameIntegrity().cancelled && !renderer.frameIntegrity().complete(),
                "Epoch closure must cancel only the current unfinished encode receipt");
    }
    {
        Collection collection;
        const auto epoch = integrityCollectionEpoch();
        NSView *view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, U::extent, U::extent)];
        EnginePreviewMetal renderer((__bridge void *)view, U::extent, U::extent, 1);
        FrameIntegrityAccumulator source;
        source.begin(epoch, 1);
        source.record(FrameIntegrityOutcome::accepted);
        SimpleMesh malformed;
        malformed.vertices.resize(1);
        malformed.indices = {1};
        bool threw = false;
        try { renderer.render({malformed}, packet(source, 0, true, true)); }
        catch (const std::invalid_argument &) { threw = true; }
        const auto proof = renderer.frameIntegrity();
        require(threw && !proof.complete() && proof.counts.unknown == 1 && !proof.counts.outstanding &&
                    (proof.reasons & frameIntegrityReason(FrameIntegrityReason::exception)),
                "An existing encode exception must finish its ticket as unknown, never success");
    }
}
} // namespace DarkRecomp::MetalFrameIntegrityRegression
inline void runMetalFrameIntegrityTests() { DarkRecomp::MetalFrameIntegrityRegression::run(); }
