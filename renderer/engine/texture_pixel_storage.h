#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#if defined(_WIN32)
#include <array>
#include <atomic>
#include <new>
#endif

namespace DarkRecomp::Native::TexturePixelStorage {

#if defined(_WIN32)
namespace Detail {

inline constexpr std::size_t byteLimit = 3 * 1024 * 1024;
inline constexpr std::size_t minimumBytes = 512 * 1024;
using Pixels = std::vector<std::uint8_t>;

inline constexpr bool eligible(std::size_t bytes) noexcept {
    return bytes >= minimumBytes && bytes <= byteLimit;
}

// The occupied prefix is ordered oldest first. There can never be more
// than six entries because every retained capacity is at least 512 KiB.
class FreeBuffers {
    std::array<Pixels, byteLimit / minimumBytes> buffers_{};
    std::size_t count_ = 0;
    std::size_t retained_ = 0;

    void closeGap(std::size_t emptySlot) noexcept {
        for (std::size_t i = emptySlot + 1; i < count_; ++i)
            buffers_[i - 1].swap(buffers_[i]);
        --count_;
    }

public:
    bool take(std::size_t bytes, Pixels& out) noexcept {
        for (std::size_t i = count_; i != 0; --i) {
            auto& candidate = buffers_[i - 1];
            if (candidate.size() != bytes) continue;
            candidate.swap(out);
            retained_ -= bytes;
            closeGap(i - 1);
            return true;
        }
        return false;
    }

    void put(Pixels& pixels) noexcept {
        const auto bytes = pixels.capacity();
        while (retained_ > byteLimit - bytes) {
            retained_ -= buffers_[0].capacity();
            Pixels{}.swap(buffers_[0]);
            closeGap(0);
        }
        buffers_[count_++].swap(pixels);
        retained_ += bytes;
    }
};

// Guest/render threads can still destroy images during executable shutdown.
// Keep the lock, pointer and storage alive for the process, as with the
// scene-work pool. The OS releases this bounded storage at process exit.
inline constinit std::atomic_flag gate{};
alignas(FreeBuffers) inline constinit std::byte storage[sizeof(FreeBuffers)]{};
inline constinit FreeBuffers* pool = nullptr; // Accessed only under gate.

class TryAccess {
    const bool locked_ = !gate.test(std::memory_order_relaxed) &&
                         !gate.test_and_set(std::memory_order_acquire);
public:
    TryAccess() noexcept = default;
    TryAccess(const TryAccess&) = delete;
    TryAccess& operator=(const TryAccess&) = delete;
    ~TryAccess() { if (locked_) gate.clear(std::memory_order_release); }
    explicit operator bool() const noexcept { return locked_; }
};

} // namespace Detail

// Call only while destroying the vector's exclusive owner. Keep its
// initialized size for an exact-size refill without a redundant zero pass.
inline void retire(std::vector<std::uint8_t>& pixels) noexcept {
    const auto bytes = pixels.capacity();
    if (!Detail::eligible(bytes) || pixels.size() != bytes) return;
    const Detail::TryAccess access;
    if (access && Detail::pool) Detail::pool->put(pixels);
}

#endif

// The caller must overwrite all bytes before publishing the output.
// A hit preserves the buffer's old bytes, while a miss behaves as resize().
inline void acquire(std::size_t bytes, std::vector<std::uint8_t>& out) {
#if defined(_WIN32)
    if (Detail::eligible(bytes) && !out.capacity()) {
        const Detail::TryAccess access;
        if (access) {
            if (!Detail::pool)
                Detail::pool = ::new (static_cast<void*>(Detail::storage)) Detail::FreeBuffers;
            if (Detail::pool->take(bytes, out)) return;
        }
    }
#endif
    out.resize(bytes);
}

} // namespace DarkRecomp::Native::TexturePixelStorage
