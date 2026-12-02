#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <type_traits>

namespace DarkRecomp::Native::WorldControlBlock {
inline constexpr size_t maximumBlocks = 4096;
inline constexpr size_t maximumCachedBytes = 1024 * 1024;
inline constexpr size_t maximumBlockBytes = 256;
inline constexpr size_t maximumAlignment = 64;
struct Config {
    size_t maxBlocks = maximumBlocks, maxCachedBytes = maximumCachedBytes;
    size_t maxBlockBytes = maximumBlockBytes, maxAlignment = maximumAlignment;
};
struct Stats {
    uint64_t allocations = 0, hits = 0, misses = 0;
    uint64_t upstreamAllocations = 0, upstreamFailures = 0, upstreamInFlight = 0;
    uint64_t deallocations = 0, returns = 0, overflowReturns = 0;
    uint64_t unsupportedAllocations = 0, unsupportedDeallocations = 0;
    uint64_t liveBlocks = 0, peakLiveBlocks = 0, liveRequestedBytes = 0;
    uint64_t cachedBlocks = 0, cachedRequestedBytes = 0, peakCachedRequestedBytes = 0;
    uint64_t registeredBlockBytes = 0, registeredBlockAlignment = 0;
    uint64_t capacityBlocks = 0, budgetRequestedBytes = 0, maxBlockBytes = 0, maxAlignment = 0;
    uint64_t bookkeepingFailures = 0;
    bool snapshotKnown = false;
};
template<class T> class Allocator;

// Cache outlives ALL allocator copies and weak owners. Production deliberately
// gives it process lifetime. Isolated tests must release every owner before its
// destructor. Only already-deallocated control storage enters slots_: this
// class never decides when a shared_ptr's strong/weak counts reach zero.
class Cache {
public:
    explicit Cache(Config config = {}) noexcept : config_{
        (std::min)(config.maxBlocks, maximumBlocks), (std::min)(config.maxCachedBytes, maximumCachedBytes),
        (std::min)(config.maxBlockBytes, maximumBlockBytes), (std::min)(config.maxAlignment, maximumAlignment)} {}
    Cache(const Cache &) = delete;
    Cache &operator=(const Cache &) = delete;
    ~Cache() {
        // Destruction requires exclusive lifetime ownership, as documented.
        // Ordinary production never destroys the cache under guest workers.
        while (size_) free_(slots_[--size_]);
    }
    Stats snapshot() const noexcept {
        try {
            std::lock_guard lock(mutex_);
            auto result = stats_;
            result.cachedBlocks = size_; result.cachedRequestedBytes = size_ * blockBytes_;
            result.registeredBlockBytes = blockBytes_; result.registeredBlockAlignment = blockAlignment_;
            result.capacityBlocks = config_.maxBlocks; result.budgetRequestedBytes = config_.maxCachedBytes;
            result.maxBlockBytes = config_.maxBlockBytes; result.maxAlignment = config_.maxAlignment;
            result.bookkeepingFailures = failures_.load(std::memory_order_relaxed); result.snapshotKnown = true;
            return result;
        } catch (...) {
            failures_.fetch_add(1, std::memory_order_relaxed);
            Stats result; result.bookkeepingFailures = failures_.load(std::memory_order_relaxed); return result;
        }
    }
    // Isolated test seam: consume only on the next UPSTREAM allocation, never
    // a cache hit. The real shared_ptr constructor still owns deleter-on-error.
    void failNextUpstreamAllocation() noexcept {
        try { std::lock_guard lock(mutex_); failNext_ = true; }
        catch (...) { failures_.fetch_add(1, std::memory_order_relaxed); }
    }
private:
    template<class T> friend class Allocator;
    struct Decision { void *storage = nullptr; bool accounted = false, failUpstream = false; };
    const Config config_;
    mutable std::mutex mutex_;
    mutable std::atomic<uint64_t> failures_{0}; // Exceptional accounting failure only; not a per-draw atomic.
    std::array<void *, maximumBlocks> slots_{};
    size_t size_ = 0, blockBytes_ = 0, blockAlignment_ = 0;
    const void *type_ = nullptr;
    void (*free_)(void *) noexcept = nullptr;
    bool failNext_ = false;
    Stats stats_;

    Decision take(const void *type, size_t bytes, size_t alignment, size_t count,
                  void (*free)(void *) noexcept) noexcept {
        try {
            std::lock_guard lock(mutex_);
            ++stats_.allocations;
            const bool supported = count == 1 && bytes && bytes <= config_.maxBlockBytes && alignment <= config_.maxAlignment;
            if (supported && !type_) { type_ = type; blockBytes_ = bytes; blockAlignment_ = alignment; free_ = free; }
            const bool eligible = supported && type == type_ && bytes == blockBytes_ && alignment == blockAlignment_;
            if (eligible && size_) {
                ++stats_.hits; ++stats_.liveBlocks; stats_.liveRequestedBytes += bytes;
                stats_.peakLiveBlocks = (std::max)(stats_.peakLiveBlocks, stats_.liveBlocks);
                return {slots_[--size_], true, false};
            }
            if (eligible) ++stats_.misses; else ++stats_.unsupportedAllocations;
            ++stats_.upstreamInFlight;
            const bool fail = failNext_; failNext_ = false;
            return {nullptr, true, fail};
        } catch (...) {
            failures_.fetch_add(1, std::memory_order_relaxed); return {};
        }
    }
    void upstreamResult(bool success, size_t bytes) noexcept {
        try {
            std::lock_guard lock(mutex_);
            if (stats_.upstreamInFlight) --stats_.upstreamInFlight;
            else failures_.fetch_add(1, std::memory_order_relaxed);
            if (!success) { ++stats_.upstreamFailures; return; }
            ++stats_.upstreamAllocations; ++stats_.liveBlocks; stats_.liveRequestedBytes += bytes;
            stats_.peakLiveBlocks = (std::max)(stats_.peakLiveBlocks, stats_.liveBlocks);
        } catch (...) { failures_.fetch_add(1, std::memory_order_relaxed); }
    }
    bool put(const void *type, void *storage, size_t bytes, size_t alignment, size_t count) noexcept {
        try {
            std::lock_guard lock(mutex_);
            ++stats_.deallocations;
            if (stats_.liveBlocks && stats_.liveRequestedBytes >= bytes) {
                --stats_.liveBlocks; stats_.liveRequestedBytes -= bytes;
            } else failures_.fetch_add(1, std::memory_order_relaxed);
            if (count != 1 || type != type_ || bytes != blockBytes_ || alignment != blockAlignment_) {
                ++stats_.unsupportedDeallocations; return false;
            }
            // Subtraction form remains safe for tiny/zero configured budgets.
            if (size_ >= config_.maxBlocks || bytes > config_.maxCachedBytes ||
                size_ > (config_.maxCachedBytes - bytes) / bytes) {
                ++stats_.overflowReturns; return false;
            }
            slots_[size_++] = storage; ++stats_.returns;
            stats_.peakCachedRequestedBytes = (std::max)(stats_.peakCachedRequestedBytes, uint64_t(size_ * bytes));
            return true;
        } catch (...) {
            failures_.fetch_add(1, std::memory_order_relaxed); return false;
        }
    }
};
static_assert(sizeof(Cache) + maximumCachedBytes < 4 * 1024 * 1024);

template<class T> class Allocator {
    template<class U> friend class Allocator;
    Cache *cache_ = nullptr;
    static const void *type() noexcept { static const unsigned char token = 0; return &token; }
    static void free(void *storage) noexcept { std::allocator<T>{}.deallocate(static_cast<T *>(storage), 1); }
    static size_t bytes(size_t n) noexcept {
        return n <= std::numeric_limits<size_t>::max() / sizeof(T) ? n * sizeof(T) : 0;
    }
public:
    using value_type = T;
    using is_always_equal = std::false_type;
    template<class U> struct rebind { using other = Allocator<U>; };
    Allocator() noexcept = default;
    explicit Allocator(Cache *cache) noexcept : cache_(cache) {}
    template<class U> Allocator(const Allocator<U> &other) noexcept : cache_(other.cache_) {}
    [[nodiscard]] T *allocate(size_t n) {
        const auto decision = cache_ ? cache_->take(type(), sizeof(T), alignof(T), n, free) : Cache::Decision{};
        if (decision.storage) return static_cast<T *>(decision.storage);
        try {
            if (decision.failUpstream) throw std::bad_alloc();
            auto *storage = std::allocator<T>{}.allocate(n);
            if (decision.accounted) cache_->upstreamResult(true, bytes(n));
            return storage;
        } catch (...) {
            if (decision.accounted) cache_->upstreamResult(false, 0);
            throw;
        }
    }
    void deallocate(T *storage, size_t n) noexcept {
        if (cache_ && cache_->put(type(), storage, bytes(n), alignof(T), n)) return;
        std::allocator<T>{}.deallocate(storage, n);
    }
    template<class U> bool operator==(const Allocator<U> &other) const noexcept { return cache_ == other.cache_; }
    template<class U> bool operator!=(const Allocator<U> &other) const noexcept { return !(*this == other); }
};
} // namespace DarkRecomp::Native::WorldControlBlock
