#pragma once
#include <d3d11_1.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include "stall_profile_d3d11.h"
#include "world_constant_ranges.h"

namespace DarkRecomp {

class ConstantRingBuffer {
    template <typename T>
    using Ptr = Microsoft::WRL::ComPtr<T>;

    ID3D11DeviceContext* context_ = nullptr;
    Ptr<ID3D11DeviceContext1> context1_;
    Ptr<ID3D11Buffer> buffer_;
    uint32_t capacity_ = 0;
    uint32_t offset_ = 0;
    uint64_t generation_ = 0;
    uint8_t* mappedPtr_ = nullptr;
    uint32_t batchReserve_ = 0;
    bool batchArmed_ = false;
    bool enabled_ = false;

    uint32_t reserveLocked(uint32_t alignedBytes) {
        if (alignedBytes > capacity_)
            throw std::runtime_error("ConstantRingBuffer slice exceeds capacity");
        if (offset_ + alignedBytes > capacity_) {
            if (mappedPtr_) {
                context_->Unmap(buffer_.Get(), 0);
                mappedPtr_ = nullptr;
            }
            offset_ = 0;
            ++generation_;
            if (generation_ == 0)
                ++generation_;
            D3D11_MAPPED_SUBRESOURCE mapped{};
            const HRESULT hr = stallProfileMap(
                context_, buffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped, "ConstantRingBuffer::Map");
            if (FAILED(hr))
                throw std::runtime_error("ConstantRingBuffer map failed: " + std::to_string(hr));
            mappedPtr_ = static_cast<uint8_t*>(mapped.pData);
        } else if (!mappedPtr_) {
            D3D11_MAP mode = D3D11_MAP_WRITE_NO_OVERWRITE;
            const uint32_t needed = batchArmed_ ? (std::max)(alignedBytes, batchReserve_) : alignedBytes;
            if (offset_ + needed > capacity_) {
                mode = D3D11_MAP_WRITE_DISCARD;
                offset_ = 0;
                ++generation_;
                if (generation_ == 0)
                    ++generation_;
            }
            D3D11_MAPPED_SUBRESOURCE mapped{};
            const HRESULT hr = stallProfileMap(
                context_, buffer_.Get(), 0, mode, 0, &mapped, "ConstantRingBuffer::Map");
            if (FAILED(hr))
                throw std::runtime_error("ConstantRingBuffer map failed: " + std::to_string(hr));
            mappedPtr_ = static_cast<uint8_t*>(mapped.pData);
        }
        const uint32_t sliceOffset = offset_;
        offset_ += alignedBytes;
        return sliceOffset;
    }

public:
    struct Slice {
        uint64_t generation = 0;
        UINT firstConstant = 0;
        UINT numConstants = 0;

        bool valid(uint64_t ringGeneration) const noexcept {
            return numConstants != 0 && generation == ringGeneration;
        }
    };

    class BatchGuard {
        ConstantRingBuffer* ring_ = nullptr;
    public:
        BatchGuard() = default;
        explicit BatchGuard(ConstantRingBuffer* ring, uint32_t reserveBytes = 10240) noexcept
            : ring_(ring) {
            if (ring_ && ring_->enabled())
                ring_->armBatch(reserveBytes);
            else
                ring_ = nullptr;
        }
        BatchGuard(const BatchGuard&) = delete;
        BatchGuard& operator=(const BatchGuard&) = delete;
        ~BatchGuard() { finish(); }

        void finish() noexcept {
            if (ring_) {
                ring_->endBatch();
                ring_ = nullptr;
            }
        }
    };

    ConstantRingBuffer() = default;

    ConstantRingBuffer(ID3D11Device* device, ID3D11DeviceContext* context, uint32_t capacityBytes)
        : context_(context), capacity_(capacityBytes), offset_(capacityBytes) {
        if (!device || !context || capacityBytes < 256 || (capacityBytes & 255u) != 0)
            return;

        D3D11_FEATURE_DATA_D3D11_OPTIONS options{};
        if (FAILED(device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &options, sizeof(options))) ||
            !options.ConstantBufferOffsetting ||
            !options.MapNoOverwriteOnDynamicConstantBuffer) {
            return;
        }

        if (FAILED(context->QueryInterface(IID_PPV_ARGS(&context1_))) || !context1_)
            return;

        const D3D11_BUFFER_DESC desc{
            capacityBytes,
            D3D11_USAGE_DYNAMIC,
            D3D11_BIND_CONSTANT_BUFFER,
            D3D11_CPU_ACCESS_WRITE,
            0,
            0
        };
        if (FAILED(device->CreateBuffer(&desc, nullptr, &buffer_)) || !buffer_) {
            context1_.Reset();
            return;
        }

        enabled_ = true;
    }

    ~ConstantRingBuffer() {
        endBatch();
    }

    bool enabled() const noexcept { return enabled_; }
    uint64_t generation() const noexcept { return generation_; }
    uint32_t capacity() const noexcept { return capacity_; }
    ID3D11Buffer* buffer() const noexcept { return buffer_.Get(); }

    void armBatch(uint32_t reserveBytes = 10240) noexcept {
        if (!enabled_)
            return;
        batchArmed_ = true;
        batchReserve_ = ((reserveBytes ? reserveBytes : 256u) + 255u) & ~255u;
    }

    void endBatch() noexcept {
        batchArmed_ = false;
        batchReserve_ = 0;
        if (mappedPtr_) {
            context_->Unmap(buffer_.Get(), 0);
            mappedPtr_ = nullptr;
        }
    }

    Slice write(const void* data, uint32_t bytes) {
        if (!enabled_ || !data)
            return {};
        const uint32_t aligned = ((bytes ? bytes : 16u) + 255u) & ~255u;
        const bool keepOpen = batchArmed_;
        const uint32_t sliceOffset = reserveLocked(aligned);
        std::memcpy(mappedPtr_ + sliceOffset, data, bytes);
        if (!keepOpen)
            endBatch();
        return Slice{
            generation_,
            static_cast<UINT>(sliceOffset >> 4),
            static_cast<UINT>(aligned >> 4)
        };
    }

    Slice writeRanges(const Native::EngineVector* src, uint32_t sliceBytes, const WorldConstantRanges& ranges) {
        if (!enabled_ || !src)
            return {};
        const uint32_t aligned = ((sliceBytes ? sliceBytes : 16u) + 255u) & ~255u;
        const bool keepOpen = batchArmed_;
        const uint32_t sliceOffset = reserveLocked(aligned);
        auto* dst = reinterpret_cast<Native::EngineVector*>(mappedPtr_ + sliceOffset);
        for (unsigned i = 0; i < ranges.count; ++i) {
            const auto range = ranges.ranges[i];
            std::memcpy(dst + range.first, src + range.first, size_t(range.count) * sizeof(Native::EngineVector));
        }
        if (!keepOpen)
            endBatch();
        return Slice{
            generation_,
            static_cast<UINT>(sliceOffset >> 4),
            static_cast<UINT>(aligned >> 4)
        };
    }

    void bindVS(UINT slot, const Slice& slice) const {
        if (!enabled_)
            return;
        ID3D11Buffer* buf = buffer_.Get();
        context1_->VSSetConstantBuffers1(slot, 1, &buf, &slice.firstConstant, &slice.numConstants);
    }

    void bindPS(UINT slot, const Slice& slice) const {
        if (!enabled_)
            return;
        ID3D11Buffer* buf = buffer_.Get();
        context1_->PSSetConstantBuffers1(slot, 1, &buf, &slice.firstConstant, &slice.numConstants);
    }

    void bindPSRange(UINT startSlot, UINT count, const UINT* firstConstants, const UINT* numConstants) const {
        if (!enabled_ || !count || count > 6)
            return;
        ID3D11Buffer* bufs[6]{
            buffer_.Get(), buffer_.Get(), buffer_.Get(),
            buffer_.Get(), buffer_.Get(), buffer_.Get()
        };
        context1_->PSSetConstantBuffers1(startSlot, count, bufs, firstConstants, numConstants);
    }
};

}
