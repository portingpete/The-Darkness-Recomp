#pragma once
#include <d3d11.h>
#include <wrl/client.h>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include "stall_profile_d3d11.h"

namespace DarkRecomp {

class StreamingGeometryRing {
    template <typename T>
    using Ptr = Microsoft::WRL::ComPtr<T>;

    ID3D11DeviceContext* context_ = nullptr;
    Ptr<ID3D11Buffer> buffer_;
    uint32_t capacity_ = 0;
    uint32_t offset_ = 0;
    uint64_t generation_ = 0;

public:
    struct Allocation {
        ID3D11Buffer* buffer = nullptr;
        uint32_t offset = 0;
        uint64_t generation = 0;
    };

    StreamingGeometryRing() = default;

    StreamingGeometryRing(ID3D11Device* device, ID3D11DeviceContext* context,
                          UINT bindFlags, uint32_t capacityBytes)
        : context_(context), capacity_(capacityBytes), offset_(capacityBytes) {
        if (!device || !context || capacityBytes == 0)
            return;
        const D3D11_BUFFER_DESC desc{
            capacityBytes,
            D3D11_USAGE_DYNAMIC,
            bindFlags,
            D3D11_CPU_ACCESS_WRITE,
            0,
            0
        };
        if (FAILED(device->CreateBuffer(&desc, nullptr, &buffer_)))
            buffer_.Reset();
    }

    bool enabled() const noexcept { return buffer_ != nullptr; }
    uint64_t generation() const noexcept { return generation_; }
    uint32_t maxSingleUpload() const noexcept { return capacity_ / 4; }
    ID3D11Buffer* buffer() const noexcept { return buffer_.Get(); }

    Allocation write(const void* data, uint32_t bytes, uint32_t alignment = 16) {
        if (!buffer_ || !data || bytes == 0)
            return {};
        const uint32_t mask = alignment ? (alignment - 1u) : 15u;
        const uint32_t aligned = (bytes + mask) & ~mask;
        if (aligned > capacity_)
            throw std::runtime_error("StreamingGeometryRing allocation exceeds capacity");

        D3D11_MAP mode = D3D11_MAP_WRITE_NO_OVERWRITE;
        if (offset_ + aligned > capacity_) {
            mode = D3D11_MAP_WRITE_DISCARD;
            offset_ = 0;
            ++generation_;
            if (generation_ == 0)
                ++generation_;
        }

        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT hr = stallProfileMap(
            context_, buffer_.Get(), 0, mode, 0, &mapped, "StreamingGeometryRing::Map");
        if (FAILED(hr))
            throw std::runtime_error("StreamingGeometryRing map failed: " + std::to_string(hr));

        std::memcpy(static_cast<uint8_t*>(mapped.pData) + offset_, data, bytes);
        context_->Unmap(buffer_.Get(), 0);

        const Allocation alloc{buffer_.Get(), offset_, generation_};
        offset_ += aligned;
        return alloc;
    }
};

}
