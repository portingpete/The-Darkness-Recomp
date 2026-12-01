#pragma once
#include <d3d11.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace DarkRecomp {

enum class GpuPassBucket : uint8_t {
    DepthPrepass = 0,
    ShadowProj,
    Ndsp,
    Nds,
    Ndseatp,
    LfLfm,
    RenderSurface,
    DepthFog,
    Decal,
    BloomBlur,
    Final5,
    Water,
    TexEnv,
    OtherWorld,
    Resolve,
    ClearFull,
    ClearPartial,
    PresentCopy,
    DisplayGamma,
    CopyToDisplay,
    SimpleGui,
    Count
};

inline constexpr const char* gpuPassBucketName(GpuPassBucket bucket) noexcept {
    constexpr std::array<const char*, size_t(GpuPassBucket::Count)> names{
        "DepthPrepass",
        "ShadowProj",
        "Ndsp",
        "Nds",
        "Ndseatp",
        "LfLfm",
        "RenderSurface",
        "DepthFog",
        "Decal",
        "BloomBlur",
        "Final5",
        "Water",
        "TexEnv",
        "OtherWorld",
        "Resolve",
        "ClearFull",
        "ClearPartial",
        "PresentCopy",
        "DisplayGamma",
        "CopyToDisplay",
        "SimpleGui",
    };
    const size_t idx = size_t(bucket);
    return idx < names.size() ? names[idx] : "Unknown";
}

class GpuPassProfiler {
    template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;
    static constexpr size_t kFrameSlots = 4;
    static constexpr size_t kMaxStamps = 512;
    static constexpr uint64_t kSampleStride = 16;
    static constexpr size_t kBucketCount = size_t(GpuPassBucket::Count);

    struct Segment {
        uint16_t startIdx = 0;
        uint16_t endIdx = 0;
        GpuPassBucket bucket = GpuPassBucket::Count;
        uint32_t calls = 0;
    };

    struct FrameSlot {
        Ptr<ID3D11Query> disjoint;
        std::array<Ptr<ID3D11Query>, kMaxStamps> stamps{};
        std::vector<Segment> segments;
        uint16_t cursor = 0;
        uint16_t frameStartIdx = 0;
        uint16_t frameEndIdx = 0;
        uint16_t openStartIdx = 0;
        uint32_t openCalls = 0;
        GpuPassBucket currentBucket = GpuPassBucket::Count;
        bool inFlight = false;
        bool overflowed = false;
    };

    ID3D11DeviceContext* context_ = nullptr;
    std::array<FrameSlot, kFrameSlots> slots_{};
    uint64_t frameCounter_ = 0;
    uint64_t nextSlot_ = 0;
    uint64_t oldestSlot_ = 0;
    FrameSlot* activeSlot_ = nullptr;
    bool enabled_ = false;
    bool ready_ = false;

    std::array<double, kBucketCount> bucketMs_{};
    std::array<uint64_t, kBucketCount> bucketCalls_{};
    std::unordered_map<std::string, uint64_t> otherWorldDraws_;
    double totalFrameGpuMs_ = 0.0;
    uint32_t completedFrames_ = 0;
    uint32_t disjointFrames_ = 0;
    uint32_t overflowFrames_ = 0;
    uint32_t skippedFrames_ = 0;
    std::array<UINT64, kMaxStamps> readbackTimes_{};

    void closeOpenSegment(uint16_t endIdx) {
        if (!activeSlot_ || activeSlot_->currentBucket == GpuPassBucket::Count) return;
        activeSlot_->segments.push_back({
            activeSlot_->openStartIdx, endIdx, activeSlot_->currentBucket, activeSlot_->openCalls
        });
        activeSlot_->currentBucket = GpuPassBucket::Count;
        activeSlot_->openCalls = 0;
    }

public:
    class ScopedSpan {
        GpuPassProfiler* profiler_ = nullptr;
        GpuPassBucket previous_ = GpuPassBucket::Count;
    public:
        ScopedSpan() = default;
        ScopedSpan(GpuPassProfiler& profiler, GpuPassBucket bucket, uint32_t calls = 1) noexcept {
            if (profiler.sampling()) {
                profiler_ = &profiler;
                previous_ = profiler.currentBucket();
                profiler.enterBucket(bucket, calls);
            }
        }
        ~ScopedSpan() {
            if (profiler_) profiler_->enterBucket(previous_, 0);
        }
        ScopedSpan(const ScopedSpan&) = delete;
        ScopedSpan& operator=(const ScopedSpan&) = delete;
    };

    void init(ID3D11Device* device, ID3D11DeviceContext* context) {
        const char* env = std::getenv("DARK_GPU_PASS_PROFILE");
        enabled_ = env && std::strcmp(env, "1") == 0;
        if (!enabled_ || !device || !context) return;
        D3D11_QUERY_DESC disjointDesc{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        D3D11_QUERY_DESC stampDesc{D3D11_QUERY_TIMESTAMP, 0};
        for (auto& slot : slots_) {
            if (FAILED(device->CreateQuery(&disjointDesc, &slot.disjoint))) {
                enabled_ = false;
                return;
            }
            for (auto& stamp : slot.stamps) {
                if (FAILED(device->CreateQuery(&stampDesc, &stamp))) {
                    enabled_ = false;
                    return;
                }
            }
            slot.segments.reserve(128);
        }
        context_ = context;
        ready_ = true;
    }

    bool active() const noexcept { return enabled_ && ready_; }
    bool sampling() const noexcept { return activeSlot_ != nullptr; }
    GpuPassBucket currentBucket() const noexcept {
        return activeSlot_ ? activeSlot_->currentBucket : GpuPassBucket::Count;
    }

    void beginFrame() {
        if (!active()) return;
        if (activeSlot_) endFrame();
        poll();
        const uint64_t idx = frameCounter_++;
        if ((idx % kSampleStride) != 0) return;
        auto& slot = slots_[nextSlot_ % kFrameSlots];
        if (slot.inFlight) {
            ++skippedFrames_;
            return;
        }
        slot.segments.clear();
        slot.cursor = 0;
        slot.frameStartIdx = 0;
        slot.frameEndIdx = 0;
        slot.openStartIdx = 0;
        slot.openCalls = 0;
        slot.currentBucket = GpuPassBucket::Count;
        slot.overflowed = false;
        context_->Begin(slot.disjoint.Get());
        context_->End(slot.stamps[0].Get());
        slot.cursor = 1;
        activeSlot_ = &slot;
    }

    void enterBucket(GpuPassBucket bucket, uint32_t calls = 1) {
        if (!activeSlot_) return;
        auto& slot = *activeSlot_;
        if (bucket == slot.currentBucket) {
            slot.openCalls += calls;
            return;
        }
        if (slot.overflowed) return;
        if (slot.cursor + 1 >= kMaxStamps) {
            const uint16_t closeIdx = slot.cursor++;
            context_->End(slot.stamps[closeIdx].Get());
            closeOpenSegment(closeIdx);
            slot.frameEndIdx = closeIdx;
            slot.overflowed = true;
            return;
        }
        const uint16_t boundaryIdx = slot.cursor++;
        context_->End(slot.stamps[boundaryIdx].Get());
        if (slot.currentBucket != GpuPassBucket::Count) {
            closeOpenSegment(boundaryIdx);
        }
        if (bucket != GpuPassBucket::Count) {
            slot.currentBucket = bucket;
            slot.openStartIdx = boundaryIdx;
            slot.openCalls = calls;
        }
    }

    void addCalls(uint32_t calls) noexcept {
        if (!activeSlot_ || activeSlot_->currentBucket == GpuPassBucket::Count) return;
        activeSlot_->openCalls += calls;
    }

    void noteOtherWorld(std::string_view name, uint32_t calls = 1) {
        if (!activeSlot_ || name.empty()) return;
        auto it = otherWorldDraws_.find(std::string(name));
        if (it != otherWorldDraws_.end()) {
            it->second += calls;
        } else if (otherWorldDraws_.size() < 64) {
            otherWorldDraws_.emplace(std::string(name), calls);
        }
    }

    void endFrame() {
        if (!activeSlot_) return;
        auto& slot = *activeSlot_;
        if (!slot.overflowed) {
            const uint16_t endIdx = slot.cursor++;
            context_->End(slot.stamps[endIdx].Get());
            if (slot.currentBucket != GpuPassBucket::Count) {
                closeOpenSegment(endIdx);
            }
            slot.frameEndIdx = endIdx;
        }
        context_->End(slot.disjoint.Get());
        slot.inFlight = true;
        activeSlot_ = nullptr;
        ++nextSlot_;
    }

    void poll() {
        if (!active()) return;
        while (oldestSlot_ < nextSlot_) {
            auto& slot = slots_[oldestSlot_ % kFrameSlots];
            if (!slot.inFlight) {
                ++oldestSlot_;
                continue;
            }
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT timing{};
            constexpr UINT flags = D3D11_ASYNC_GETDATA_DONOTFLUSH;
            if (context_->GetData(slot.disjoint.Get(), &timing, sizeof(timing), flags) != S_OK) {
                return;
            }
            if (timing.Disjoint || !timing.Frequency || slot.cursor <= slot.frameEndIdx) {
                ++disjointFrames_;
                slot.inFlight = false;
                ++oldestSlot_;
                continue;
            }
            for (uint16_t i = 0; i < slot.cursor; ++i) {
                if (context_->GetData(slot.stamps[i].Get(), &readbackTimes_[i], sizeof(UINT64), flags) != S_OK) {
                    return;
                }
            }
            const UINT64 startTick = readbackTimes_[slot.frameStartIdx];
            const UINT64 endTick = readbackTimes_[slot.frameEndIdx];
            if (endTick >= startTick) {
                const double toMs = 1000.0 / double(timing.Frequency);
                totalFrameGpuMs_ += double(endTick - startTick) * toMs;
                ++completedFrames_;
                if (slot.overflowed) ++overflowFrames_;
                for (const auto& seg : slot.segments) {
                    const size_t b = size_t(seg.bucket);
                    if (b < kBucketCount && readbackTimes_[seg.endIdx] >= readbackTimes_[seg.startIdx]) {
                        bucketMs_[b] += double(readbackTimes_[seg.endIdx] - readbackTimes_[seg.startIdx]) * toMs;
                        bucketCalls_[b] += seg.calls;
                    }
                }
            } else {
                ++disjointFrames_;
            }
            slot.inFlight = false;
            ++oldestSlot_;
        }
    }

    void reportAndReset() {
        if (!active()) return;
        poll();
        if (!completedFrames_ && !disjointFrames_ && !skippedFrames_) return;
        const double invFrames = completedFrames_ ? (1.0 / double(completedFrames_)) : 0.0;
        const double avgGpuMs = totalFrameGpuMs_ * invFrames;
        struct Entry { size_t index; double avgMs; uint64_t totalCalls; };
        std::array<Entry, kBucketCount> entries{};
        size_t count = 0;
        double sumBucketsMs = 0.0;
        for (size_t i = 0; i < kBucketCount; ++i) {
            const double avgMs = bucketMs_[i] * invFrames;
            sumBucketsMs += avgMs;
            if (avgMs > 0.01) {
                entries[count++] = {i, avgMs, bucketCalls_[i]};
            }
        }
        std::sort(entries.begin(), entries.begin() + count, [](const Entry& a, const Entry& b) {
            return a.avgMs > b.avgMs;
        });
        std::fprintf(stderr,
            "[GpuPassProfile] frames=%u disjoint=%u overflow=%u skipped=%u gpuAvgMs=%.2f sumBucketsMs=%.2f",
            completedFrames_, disjointFrames_, overflowFrames_, skippedFrames_, avgGpuMs, sumBucketsMs);
        for (size_t i = 0; i < count; ++i) {
            const double avgCalls = double(entries[i].totalCalls) * invFrames;
            std::fprintf(stderr, " %s=%.2fms(%.0f)",
                gpuPassBucketName(GpuPassBucket(entries[i].index)), entries[i].avgMs, avgCalls);
        }
        std::fputc('\n', stderr);
        if (!otherWorldDraws_.empty()) {
            std::vector<std::pair<std::string, uint64_t>> ow(otherWorldDraws_.begin(), otherWorldDraws_.end());
            std::sort(ow.begin(), ow.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
            std::fprintf(stderr, "[GpuPassOtherWorld]");
            const size_t limit = (std::min)(ow.size(), size_t(4));
            for (size_t i = 0; i < limit; ++i) {
                std::fprintf(stderr, " %s=%llu", ow[i].first.c_str(),
                    static_cast<unsigned long long>(ow[i].second));
            }
            std::fputc('\n', stderr);
        }
        bucketMs_.fill(0.0);
        bucketCalls_.fill(0);
        otherWorldDraws_.clear();
        totalFrameGpuMs_ = 0.0;
        completedFrames_ = 0;
        disjointFrames_ = 0;
        overflowFrames_ = 0;
        skippedFrames_ = 0;
    }
};

} // namespace DarkRecomp
