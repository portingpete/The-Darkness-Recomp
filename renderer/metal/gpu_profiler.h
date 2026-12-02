#pragma once

#if defined(__APPLE__) && defined(__OBJC__)
#import <Metal/Metal.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <numeric>
#include <string>
#include <string_view>
#include <vector>

namespace DarkRecomp {

// Opt-in diagnostics for existing encoder boundaries; no GPU waits, barriers,
// completion callbacks, or additional encoders are introduced here.
//
// DARK_METAL_PROFILE_GPU=120 samples every 120th eligible guest frame.
// Optional START_FRAME (default0), FRAMES (8, max64), PASSES (512, max512),
// and ROWS (32, max512) suffixes use DARK_METAL_PROFILE_GPU_<suffix>.
// Eligibility belongs to the caller so loading/menu frames need not consume
// the bounded capture budget. Create, attach, record, and retire on one thread.
class MetalGpuProfiler {
    static uint64_t setting(const char *name, uint64_t fallback, uint64_t maximum) {
        const char *value = std::getenv(name);
        if (!value || !*value || *value == '-')
            return fallback;
        char *end = nullptr;
        const auto parsed = std::strtoull(value, &end, 10);
        return end && !*end ? std::min(uint64_t(parsed), maximum) : fallback;
    }
    static std::string label(std::string_view value) {
        std::string result(value.substr(0, 128));
        for (auto &c : result)
            if (static_cast<unsigned char>(c) < 32 || c == '"' || c == '\\')
                c = '_';
        return result;
    }

  public:
    static constexpr size_t invalidPass = size_t(-1);
    // A count-only intersection, not a certificate that a fragment stage is
    // effect-free. Depth/sample-mask/storage/atomic effects remain unaudited.
    struct FragmentDrawDiagnostic {
        bool fragmentPresent = false, pipelineKnown = false;
        bool colorWriteMaskNone = false, alphaToCoverage = false, mayDiscard = false;
        bool colorAttached = false, depthAttached = false, activeQuery = false;
        uint32_t sampleCount = 0;
    };
    // Immediate pre-clear observations only. These neither certify that a
    // store can be elided nor change any attachment/store/command state.
    enum PreClearStoreRejection : uint32_t {
        PreClearNoEncoder = 1u << 0, PreClearFlags = 1u << 1, PreClearMrt = 1u << 2,
        PreClearMissing = 1u << 3, PreClearGrowth = 1u << 4, PreClearOverflow = 1u << 5,
        PreClearPartial = 1u << 6, PreClearIdentity = 1u << 7, PreClearShapeAlias = 1u << 8,
        PreClearOtherTargetUnproven = 1u << 9, PreClearAdjacentPolicy = 1u << 10
    };
    struct PreClearStoreAspect {
        uint64_t key = 0, resource = 0, width = 0, height = 0, pixels = 0;
        uint32_t logicalWidth = 0, logicalHeight = 0, format = 0, rejected = 0;
        std::array<int32_t, 4> rectangle{};
    };
    struct PreClearStoreDiagnostic {
        size_t openPass = invalidPass;
        uint64_t encodedColor = 0, encodedDepth = 0;
        uint32_t flags = 0, requestedMask = 0, candidateMask = 0, commonRejected = 0;
        bool encoderOpen = false, activeQuery = false, visibilityBuffer = false, adjacentPolicy = false;
        PreClearStoreAspect color, depthStencil;
    };
    class Frame {
        friend class MetalGpuProfiler;
        struct FragmentCounts {
            uint32_t worldDraws = 0, fsPresent = 0, fsNil = 0, missingPipeline = 0;
            uint32_t colorMask = 0, alphaToCoverage = 0, mayDiscard = 0, intersection = 0;
            uint32_t colorAttached = 0, depthAttached = 0, activeQuery = 0;
            uint32_t sample1 = 0, sampleOther = 0;
            void record(const FragmentDrawDiagnostic &d) noexcept {
                ++worldDraws;
                if (!d.fragmentPresent) { ++fsNil; return; }
                ++fsPresent;
                if (!d.pipelineKnown) { ++missingPipeline; return; }
                colorMask += !d.colorWriteMaskNone;
                alphaToCoverage += d.alphaToCoverage;
                mayDiscard += d.mayDiscard;
                if (!d.colorWriteMaskNone || d.alphaToCoverage || d.mayDiscard) return;
                ++intersection;
                colorAttached += d.colorAttached;
                depthAttached += d.depthAttached;
                activeQuery += d.activeQuery;
                sample1 += d.sampleCount == 1;
                sampleOther += d.sampleCount != 1;
            }
        };
        struct Program {
            std::string name;
            uint32_t draws = 0;
            FragmentCounts fragments;
        };
        struct Pass {
            std::string name;
            std::array<Program, 8> programs;
            size_t first = 0;
            uint32_t width = 0, height = 0, draws = 0, programCount = 0, otherDraws = 0;
            uint32_t color = 0, depth = 0;
            uint8_t colorLoad = 0, colorStore = 0, depthLoad = 0, depthStore = 0;
            bool render = true;
            FragmentCounts fragments, otherFragments;
        };
        id<MTLDevice> device_;
        id<MTLCounterSampleBuffer> buffer_;
        uint64_t id_;
        MTLTimestamp cpuStart_ = 0, gpuStart_ = 0;
        size_t next_ = 0, limit_, rows_, omitted_ = 0;
        bool reported_ = false;
        std::vector<Pass> passes_;
        FragmentCounts fragments_;
        static constexpr size_t preClearRowLimit = 64;
        std::array<PreClearStoreDiagnostic, preClearRowLimit> preClears_{};
        size_t preClearRows_ = 0;
        struct PreClearCounts {
            uint64_t calls = 0, open = 0, candidateEvents = 0, zeroCandidateEvents = 0, mixedEvents = 0;
            uint64_t requestedAspects = 0, candidateAspects = 0, rejectedAspects = 0;
            uint64_t colorPixels = 0, depthPixels = 0, stencilPixels = 0;
            uint64_t queryEvents = 0, visibilityEvents = 0, candidateQueryEvents = 0;
            uint64_t noEncoder = 0, flags = 0, mrt = 0, missing = 0, growth = 0, overflow = 0;
            uint64_t partial = 0, identity = 0, shapeAlias = 0, otherTarget = 0, adjacentPolicy = 0;
            bool masksValid = true;
        } preClearCounts_;

        static unsigned clearAspectCount(uint32_t mask) noexcept {
            return unsigned(bool(mask & 1u)) + unsigned(bool(mask & 16u)) + unsigned(bool(mask & 32u));
        }
        void reportPreClearStores(FILE *output, bool gpuSucceeded) const {
            const auto &c = preClearCounts_;
            const bool equations = c.masksValid && c.calls == c.candidateEvents + c.zeroCandidateEvents &&
                c.requestedAspects == c.candidateAspects + c.rejectedAspects &&
                preClearRows_ == std::min<uint64_t>(c.calls, preClearRowLimit);
            std::fprintf(output,
                "[MetalGPUPreClearStores] schema=1 frame=%llu scope=frame storeElisionCertified=0 "
                "nominalContentBytesOnly=1 dispatchedWorldClearOnly=1 primaryAttachmentsOnly=1 "
                "gpuSucceeded=%u equationsValid=%u rejectionsNonexclusive=1 "
                "clearCalls=%llu openEncoderCalls=%llu candidateEvents=%llu zeroCandidateEvents=%llu mixedEvents=%llu "
                "requestedAspects=%llu candidateAspects=%llu rejectedAspects=%llu "
                "candidateColorPixels=%llu candidateDepthPixels=%llu candidateStencilPixels=%llu "
                "nominalColorContentBytes=%llu nominalDepthContentBytes=%llu nominalStencilContentBytes=%llu "
                "queryEvents=%llu visibilityEvents=%llu candidateQueryEvents=%llu "
                "rejectedNoEncoder=%llu rejectedFlags=%llu rejectedMrt=%llu rejectedMissing=%llu "
                "rejectedGrowth=%llu rejectedOverflow=%llu rejectedPartial=%llu rejectedIdentity=%llu "
                "rejectedShapeAlias=%llu rejectedOtherTarget=%llu rejectedAdjacentPolicy=%llu shown=%zu omittedClearRows=%llu\n",
                static_cast<unsigned long long>(id_), unsigned(gpuSucceeded), unsigned(equations),
                c.calls, c.open, c.candidateEvents, c.zeroCandidateEvents, c.mixedEvents,
                c.requestedAspects, c.candidateAspects, c.rejectedAspects,
                c.colorPixels, c.depthPixels, c.stencilPixels, c.colorPixels * 8, c.depthPixels * 4, c.stencilPixels,
                c.queryEvents, c.visibilityEvents, c.candidateQueryEvents,
                c.noEncoder, c.flags, c.mrt, c.missing, c.growth, c.overflow, c.partial, c.identity,
                c.shapeAlias, c.otherTarget, c.adjacentPolicy, preClearRows_, c.calls - preClearRows_);
            for (size_t row = 0; row != preClearRows_; ++row) {
                const auto &d = preClears_[row];
                const auto &a = d.color;
                const auto &b = d.depthStencil;
                std::fprintf(output,
                    "[MetalGPUPreClearStores] schema=1 frame=%llu scope=clear ordinal=%zu storeElisionCertified=0 "
                    "nominalContentBytesOnly=1 dispatchedWorldClearOnly=1 primaryAttachmentsOnly=1 "
                    "gpuSucceeded=%u open=%u openPass=%zu activeQuery=%u visibilityBuffer=%u adjacentPolicy=%u "
                    "flags=%u requestedMask=%u candidateMask=%u commonRejected=%u colorRejected=%u depthStencilRejected=%u "
                    "encodedColor=%016llx encodedDepth=%016llx colorKey=%016llx depthKey=%016llx "
                    "clearColor=%016llx clearDepth=%016llx colorFormat=%u depthFormat=%u "
                    "colorLogical=%ux%u depthLogical=%ux%u colorNative=%llux%llu depthNative=%llux%llu "
                    "colorRect=%d,%d,%d,%d depthRect=%d,%d,%d,%d "
                    "candidateColorPixels=%llu candidateDepthPixels=%llu candidateStencilPixels=%llu "
                    "nominalColorContentBytes=%llu nominalDepthContentBytes=%llu nominalStencilContentBytes=%llu\n",
                    static_cast<unsigned long long>(id_), row, unsigned(gpuSucceeded), unsigned(d.encoderOpen),
                    d.openPass, unsigned(d.activeQuery), unsigned(d.visibilityBuffer), unsigned(d.adjacentPolicy),
                    d.flags, d.requestedMask,
                    d.candidateMask, d.commonRejected, a.rejected, b.rejected,
                    d.encodedColor, d.encodedDepth, a.key, b.key, a.resource, b.resource, a.format, b.format,
                    a.logicalWidth, a.logicalHeight, b.logicalWidth, b.logicalHeight,
                    a.width, a.height, b.width, b.height,
                    a.rectangle[0], a.rectangle[1], a.rectangle[2], a.rectangle[3],
                    b.rectangle[0], b.rectangle[1], b.rectangle[2], b.rectangle[3],
                    (d.candidateMask & 1u) ? a.pixels : 0,
                    (d.candidateMask & 16u) ? b.pixels : 0,
                    (d.candidateMask & 32u) ? b.pixels : 0,
                    (d.candidateMask & 1u) ? a.pixels * 8 : 0,
                    (d.candidateMask & 16u) ? b.pixels * 4 : 0,
                    (d.candidateMask & 32u) ? b.pixels : 0);
            }
        }

        void reportFragments(FILE *output, std::string_view scope, size_t pass,
                             const char *program, const FragmentCounts &c) const {
            if (!c.worldDraws) return;
            std::fprintf(output,
                "[MetalGPUFragmentIntersection] schema=1 frame=%llu scope=%.*s pass=%zu program=\"%s\" "
                "candidateIntersectionOnly=1 sideEffectsCertified=0 rejectionsNonexclusive=1 worldDraws=%u fsPresent=%u "
                "alreadyFsNil=%u missingPipeline=%u rejectedColorMask=%u rejectedA2C=%u "
                "rejectedMayDiscard=%u intersection=%u intersectionColor=%u intersectionDepth=%u "
                "intersectionQuery=%u intersectionSample1=%u intersectionSampleOther=%u\n",
                static_cast<unsigned long long>(id_), int(scope.size()), scope.data(), pass, program,
                c.worldDraws, c.fsPresent, c.fsNil, c.missingPipeline, c.colorMask, c.alphaToCoverage,
                c.mayDiscard, c.intersection, c.colorAttached, c.depthAttached, c.activeQuery,
                c.sample1, c.sampleOther);
        }

        Frame(id<MTLDevice> device, id<MTLCounterSampleBuffer> buffer, uint64_t id, size_t limit, size_t rows)
            : device_(device), buffer_(buffer), id_(id), limit_(limit), rows_(rows) {
            passes_.reserve(limit);
            [device_ sampleTimestamps:&cpuStart_ gpuTimestamp:&gpuStart_];
        }
        size_t reserve(std::string_view name, bool render) {
            if (passes_.size() == limit_) {
                ++omitted_;
                return invalidPass;
            }
            Pass pass;
            pass.name = label(name);
            pass.first = next_;
            pass.render = render;
            next_ += render ? 4 : 2;
            passes_.push_back(std::move(pass));
            return passes_.size() - 1;
        }

      public:
        void recordPreClearStores(const PreClearStoreDiagnostic &d) noexcept {
            auto &c = preClearCounts_;
            ++c.calls;
            c.open += d.encoderOpen;
            c.queryEvents += d.activeQuery;
            c.visibilityEvents += d.visibilityBuffer;
            const uint32_t mask = d.candidateMask & d.requestedMask & 49u;
            c.masksValid = c.masksValid && mask == d.candidateMask && !(d.requestedMask & ~49u);
            const auto requested = clearAspectCount(d.requestedMask);
            const auto candidates = clearAspectCount(mask);
            c.requestedAspects += requested;
            c.candidateAspects += candidates;
            c.rejectedAspects += requested - candidates;
            c.candidateEvents += mask != 0;
            c.zeroCandidateEvents += mask == 0;
            c.mixedEvents += mask && mask != d.requestedMask;
            c.candidateQueryEvents += mask && d.activeQuery;
            if (mask & 1u) c.colorPixels += d.color.pixels;
            if (mask & 16u) c.depthPixels += d.depthStencil.pixels;
            if (mask & 32u) c.stencilPixels += d.depthStencil.pixels;
            const auto rejected = d.commonRejected | d.color.rejected | d.depthStencil.rejected;
            c.noEncoder += bool(rejected & PreClearNoEncoder);
            c.flags += bool(rejected & PreClearFlags);
            c.mrt += bool(rejected & PreClearMrt);
            c.missing += bool(rejected & PreClearMissing);
            c.growth += bool(rejected & PreClearGrowth);
            c.overflow += bool(rejected & PreClearOverflow);
            c.partial += bool(rejected & PreClearPartial);
            c.identity += bool(rejected & PreClearIdentity);
            c.shapeAlias += bool(rejected & PreClearShapeAlias);
            c.otherTarget += bool(rejected & PreClearOtherTargetUnproven);
            c.adjacentPolicy += bool(rejected & PreClearAdjacentPolicy);
            if (preClearRows_ < preClears_.size())
                preClears_[preClearRows_++] = d;
        }
        size_t attachRenderPass(MTLRenderPassDescriptor *descriptor, std::string_view name) {
            const auto token = reserve(name, true);
            if (token == invalidPass)
                return token;
            auto &pass = passes_[token];
            auto samples = descriptor.sampleBufferAttachments[0];
            samples.sampleBuffer = buffer_;
            samples.startOfVertexSampleIndex = pass.first;
            samples.endOfVertexSampleIndex = pass.first + 1;
            samples.startOfFragmentSampleIndex = pass.first + 2;
            samples.endOfFragmentSampleIndex = pass.first + 3;
            auto color = descriptor.colorAttachments[0];
            auto depth = descriptor.depthAttachment;
            id<MTLTexture> extent = color.texture ?: depth.texture;
            pass.width = uint32_t(extent.width);
            pass.height = uint32_t(extent.height);
            pass.color = uint32_t(color.texture.pixelFormat);
            pass.depth = uint32_t(depth.texture.pixelFormat);
            pass.colorLoad = uint8_t(color.loadAction);
            pass.colorStore = uint8_t(color.storeAction);
            pass.depthLoad = uint8_t(depth.loadAction);
            pass.depthStore = uint8_t(depth.storeAction);
            return token;
        }
        size_t attachBlitPass(MTLBlitPassDescriptor *descriptor, std::string_view name) {
            const auto token = reserve(name, false);
            if (token == invalidPass)
                return token;
            auto samples = descriptor.sampleBufferAttachments[0];
            samples.sampleBuffer = buffer_;
            samples.startOfEncoderSampleIndex = passes_[token].first;
            samples.endOfEncoderSampleIndex = passes_[token].first + 1;
            return token;
        }
        void recordDraw(size_t token, std::string_view program,
                        const FragmentDrawDiagnostic *diagnostic = nullptr) {
            if (token >= passes_.size())
                return;
            auto &pass = passes_[token];
            ++pass.draws;
            if (diagnostic) {
                fragments_.record(*diagnostic);
                pass.fragments.record(*diagnostic);
            }
            program = program.substr(0, 128);
            for (unsigned i = 0; i < pass.programCount; ++i)
                if (pass.programs[i].name == program) {
                    ++pass.programs[i].draws;
                    if (diagnostic) pass.programs[i].fragments.record(*diagnostic);
                    return;
                }
            if (pass.programCount < pass.programs.size()) {
                auto &entry = pass.programs[pass.programCount++];
                entry.name = label(program);
                entry.draws = 1;
                if (diagnostic) entry.fragments.record(*diagnostic);
            } else {
                ++pass.otherDraws;
                if (diagnostic) pass.otherFragments.record(*diagnostic);
            }
        }
        // Retain this Frame alongside the corresponding submitted command.
        // Call at ordered asynchronous retirement after status is Completed.
        // Returns false if called too early; it never waits for the GPU.
        bool reportCompleted(id<MTLCommandBuffer> command, FILE *output = stderr) {
            if (reported_)
                return true;
            if (command.status != MTLCommandBufferStatusCompleted &&
                command.status != MTLCommandBufferStatusError)
                return false;
            reported_ = true;
            if (command.status == MTLCommandBufferStatusError) {
                reportPreClearStores(output, false);
                std::fprintf(output, "[MetalGPUProfile] frame=%llu commandError=1\n",
                             static_cast<unsigned long long>(id_));
                return true;
            }
            MTLTimestamp cpuEnd = 0, gpuEnd = 0;
            [device_ sampleTimestamps:&cpuEnd gpuTimestamp:&gpuEnd];
            // Count-only CPU observations do not depend on valid timestamps.
            // Keep every selected frame/call visible even on error paths,
            // without moving the existing paired device clock sample later.
            reportPreClearStores(output, true);
            // Apple's CPU timestamps are nanoseconds. Two correlated clock
            // samples convert GPU ticks without assuming a GPU clock period.
            if (cpuEnd <= cpuStart_ || gpuEnd <= gpuStart_ || !next_) {
                std::fprintf(output, "[MetalGPUProfile] frame=%llu invalidClockOrEmpty=1\n",
                             static_cast<unsigned long long>(id_));
                return true;
            }
            const double millisecondsPerTick = double(cpuEnd - cpuStart_) / double(gpuEnd - gpuStart_) / 1e6;
            NSData *data = [buffer_ resolveCounterRange:NSMakeRange(0, next_)];
            if (!data || data.length != next_ * sizeof(MTLCounterResultTimestamp)) {
                std::fprintf(output, "[MetalGPUProfile] frame=%llu invalidResolvedBytes=%llu expected=%zu\n",
                             static_cast<unsigned long long>(id_),
                             static_cast<unsigned long long>(data.length),
                             next_ * sizeof(MTLCounterResultTimestamp));
                return true;
            }
            const auto *values = static_cast<const MTLCounterResultTimestamp *>(data.bytes);
            auto valid = [](uint64_t t) { return t && t != MTLCounterErrorValue; };
            uint64_t earliest = UINT64_MAX, latest = 0;
            for (size_t i = 0; i < next_; ++i)
                if (valid(values[i].timestamp)) {
                    earliest = std::min(earliest, values[i].timestamp);
                    latest = std::max(latest, values[i].timestamp);
                }
            auto duration = [&](uint64_t first, uint64_t last) {
                return valid(first) && valid(last) && last >= first
                           ? double(last - first) * millisecondsPerTick
                           : -1.0;
            };
            struct Result {
                double vertex = -1, fragment = -1, span = -1, start = -1, end = -1;
            };
            std::vector<Result> results(passes_.size());
            size_t invalid = 0;
            uint64_t draws = 0;
            for (size_t i = 0; i < passes_.size(); ++i) {
                const auto &pass = passes_[i];
                auto &result = results[i];
                const auto *v = values + pass.first;
                result.vertex = pass.render ? duration(v[0].timestamp, v[1].timestamp) : -1;
                result.fragment = pass.render ? duration(v[2].timestamp, v[3].timestamp) : -1;
                if (!pass.render)
                    result.span = duration(v[0].timestamp, v[1].timestamp);
                else if (result.vertex >= 0 && result.fragment >= 0)
                    result.span = duration(std::min(v[0].timestamp, v[2].timestamp),
                                           std::max(v[1].timestamp, v[3].timestamp));
                else
                    result.span = std::max(result.vertex, result.fragment);
                uint64_t first = UINT64_MAX, last = 0;
                for (size_t j = 0; j < (pass.render ? 4u : 2u); ++j)
                    if (valid(v[j].timestamp)) {
                        first = std::min(first, v[j].timestamp);
                        last = std::max(last, v[j].timestamp);
                    }
                if (first != UINT64_MAX) {
                    result.start = double(first - earliest) * millisecondsPerTick;
                    result.end = double(last - earliest) * millisecondsPerTick;
                }
                if (result.span < 0 || !std::isfinite(result.span))
                    ++invalid;
                draws += pass.draws;
            }
            std::fprintf(
                output,
                "[MetalGPUProfile] frame=%llu commandGpuMs=%.6f counterWindowMs=%.6f passes=%zu draws=%llu "
                "invalidPasses=%zu omittedPasses=%zu shown=%zu nsPerGpuTick=%.9f\n",
                static_cast<unsigned long long>(id_), (command.GPUEndTime - command.GPUStartTime) * 1e3,
                earliest == UINT64_MAX ? -1.0 : double(latest - earliest) * millisecondsPerTick,
                passes_.size(), static_cast<unsigned long long>(draws), invalid, omitted_,
                std::min(rows_, passes_.size()), millisecondsPerTick * 1e6);
            // Frame totals include every retained pass. Encoder/program rows
            // follow the existing ROWS bound; at most8 named programs and one
            // explicit overflow group per encoder. Existing timing/program
            // records and their draw counts are unchanged.
            reportFragments(output, "frame", invalidPass, "", fragments_);
            std::vector<size_t> order(passes_.size());
            std::iota(order.begin(), order.end(), size_t(0));
            std::stable_sort(order.begin(), order.end(),
                             [&](size_t a, size_t b) { return results[a].span > results[b].span; });
            for (size_t rank = 0; rank < std::min(rows_, order.size()); ++rank) {
                const auto i = order[rank];
                const auto &p = passes_[i];
                const auto &r = results[i];
                std::fprintf(
                    output,
                    "[MetalGPUProfilePass] frame=%llu pass=%zu kind=%s label=\"%s\" "
                    "size=%ux%u color=%u depth=%u cLoad=%u cStore=%u dLoad=%u dStore=%u "
                    "draws=%u vertexMs=%.6f fragmentMs=%.6f spanMs=%.6f startMs=%.6f endMs=%.6f programs=",
                    static_cast<unsigned long long>(id_), i, p.render ? "render" : "blit", p.name.c_str(),
                    p.width, p.height, p.color, p.depth, unsigned(p.colorLoad), unsigned(p.colorStore),
                    unsigned(p.depthLoad), unsigned(p.depthStore), p.draws, r.vertex, r.fragment, r.span,
                    r.start, r.end);
                for (unsigned j = 0; j < p.programCount; ++j)
                    std::fprintf(output, "%s%s:%u", j ? "," : "", p.programs[j].name.c_str(),
                                 p.programs[j].draws);
                if (p.otherDraws)
                    std::fprintf(output, ",other:%u", p.otherDraws);
                std::fputc('\n', output);
                reportFragments(output, "encoder", i, "", p.fragments);
                for (unsigned j = 0; j < p.programCount; ++j)
                    reportFragments(output, "program", i, p.programs[j].name.c_str(),
                                    p.programs[j].fragments);
                reportFragments(output, "program-overflow", i, "other", p.otherFragments);
            }
            // Pass spans can overlap; their sum is not command GPU duration.
            return true;
        }
    };
    using FramePtr = std::shared_ptr<Frame>;

  private:
    id<MTLDevice> device_;
    id<MTLCounterSet> timestamps_ = nil;
    uint64_t interval_ = 0, start_ = 0, captures_ = 0, captureLimit_ = 8;
    size_t passLimit_ = 512, rows_ = 32;

  public:
    explicit MetalGpuProfiler(id<MTLDevice> device) : device_(device) {
        interval_ = setting("DARK_METAL_PROFILE_GPU", 0, 1000000);
        if (!interval_)
            return;
        if (![device_ supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary]) {
            std::fprintf(stderr, "[MetalGPUProfile] disabled: stage-boundary sampling unsupported\n");
            interval_ = 0;
            return;
        }
        for (id<MTLCounterSet> set in device_.counterSets)
            if ([set.name isEqualToString:MTLCommonCounterSetTimestamp])
                for (id<MTLCounter> counter in set.counters)
                    if ([counter.name isEqualToString:MTLCommonCounterTimestamp])
                        timestamps_ = set;
        if (!timestamps_) {
            std::fprintf(stderr, "[MetalGPUProfile] disabled: timestamp counter set unavailable\n");
            interval_ = 0;
            return;
        }
        start_ = setting("DARK_METAL_PROFILE_GPU_START_FRAME", 0, UINT64_MAX);
        captureLimit_ = std::max(uint64_t(1), setting("DARK_METAL_PROFILE_GPU_FRAMES", 8, 64));
        passLimit_ = std::max(uint64_t(1), setting("DARK_METAL_PROFILE_GPU_PASSES", 512, 512));
        rows_ = std::max(uint64_t(1), setting("DARK_METAL_PROFILE_GPU_ROWS", 32, 512));
        std::fprintf(stderr,
                     "[MetalGPUProfile] enabled every=%llu start=%llu frames=%llu passes=%zu rows=%zu\n",
                     static_cast<unsigned long long>(interval_), static_cast<unsigned long long>(start_),
                     static_cast<unsigned long long>(captureLimit_), passLimit_, rows_);
    }
    FramePtr beginFrame(uint64_t frameId, bool eligible) {
        if (!interval_ || !eligible || frameId < start_ || (frameId - start_) % interval_ ||
            captures_ >= captureLimit_)
            return {};
        MTLCounterSampleBufferDescriptor *descriptor = [MTLCounterSampleBufferDescriptor new];
        descriptor.counterSet = timestamps_;
        descriptor.storageMode = MTLStorageModeShared;
        descriptor.sampleCount = passLimit_ * 4;
        descriptor.label = @"DarkRecomp sampled encoder timestamps";
        NSError *error = nil;
        id<MTLCounterSampleBuffer> buffer = [device_ newCounterSampleBufferWithDescriptor:descriptor
                                                                                    error:&error];
        if (!buffer) {
            std::fprintf(stderr, "[MetalGPUProfile] disabled: counter buffer allocation failed: %s\n",
                         error ? error.localizedDescription.UTF8String : "Metal returned nil");
            interval_ = 0;
            return {};
        }
        ++captures_;
        return FramePtr(new Frame(device_, buffer, frameId, passLimit_, rows_));
    }
};
} // namespace DarkRecomp
#endif
