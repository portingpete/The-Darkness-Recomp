#include "renderer/engine/world_control_block_allocator.h"
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <vector>

namespace W = DarkRecomp::Native::WorldControlBlock;
namespace {
void require(bool ok, const char *message) { if (!ok) throw std::runtime_error(message); }
W::Stats checked(const W::Cache &cache) {
    const auto s = cache.snapshot();
    require(s.snapshotKnown && !s.bookkeepingFailures, "Cache accounting became unknown");
    require(s.cachedBlocks <= s.capacityBlocks && s.cachedRequestedBytes <= s.budgetRequestedBytes &&
            s.peakCachedRequestedBytes <= s.budgetRequestedBytes,
            "Retained control storage exceeded the configured free-cache bound");
    require(s.allocations == s.hits + s.misses + s.unsupportedAllocations &&
            s.misses + s.unsupportedAllocations == s.upstreamAllocations + s.upstreamFailures + s.upstreamInFlight &&
            s.liveBlocks + s.deallocations == s.hits + s.upstreamAllocations && s.upstreamInFlight == 0,
            "Quiescent allocation/return/failure ledger is unbalanced");
    return s;
}
W::Config config(size_t blocks, size_t bytes = W::maximumCachedBytes) {
    W::Config c; c.maxBlocks = blocks; c.maxCachedBytes = bytes; return c;
}
struct Payload {
    std::array<uint64_t, 4> words;
    std::atomic<unsigned> *destroyed;
    ~Payload() { destroyed->fetch_add(1, std::memory_order_relaxed); }
};
struct Recycler {
    std::atomic<unsigned> *calls;
    void operator()(Payload *p) const noexcept {
        calls->fetch_add(1, std::memory_order_relaxed); delete p;
    }
};
std::shared_ptr<Payload> make(W::Cache *cache, std::atomic<unsigned> &calls,
                              std::atomic<unsigned> &destroyed, uint64_t value) {
    return std::shared_ptr<Payload>(new Payload{{value, value + 1, value + 2, value + 3}, &destroyed},
                                   Recycler{&calls}, W::Allocator<Payload>(cache));
}

void strongAliasWeakLifetime() {
    std::atomic<unsigned> calls{0}, destroyed{0};
    W::Cache cache(config(1)); // The cache outlives every allocator/strong/weak copy.
    auto first = make(&cache, calls, destroyed, 100);
    std::shared_ptr<uint64_t> alias(first, &first->words[2]);
    std::weak_ptr<Payload> weak = first;
    std::weak_ptr<uint64_t> aliasWeak = alias;
    const auto initial = checked(cache);
    require(initial.liveBlocks == 1 && initial.cachedBlocks == 0 && initial.upstreamAllocations == 1,
            "First real shared_ptr control block was not allocated through the rebound allocator");
    first.reset();
    require(calls == 0 && destroyed == 0 && *alias == 102 && !weak.expired(),
            "Aliasing strong owner failed to retain the payload");
    alias.reset();
    require(calls == 1 && destroyed == 1 && weak.expired() && aliasWeak.expired() &&
            checked(cache).liveBlocks == 1 && checked(cache).cachedBlocks == 0,
            "Strong retirement must recycle the payload while weak owners still retain control storage");
    auto second = make(&cache, calls, destroyed, 200);
    std::weak_ptr<Payload> secondWeak(second);
    require(weak.owner_before(secondWeak) || secondWeak.owner_before(weak),
            "A live weak owner shared the next allocation's control-block identity");
    require(checked(cache).hits == initial.hits && checked(cache).upstreamAllocations == 2 &&
            checked(cache).liveBlocks == 2, "Control block was reused before the last weak owner retired");
    weak.reset();
    require(checked(cache).cachedBlocks == 0, "One surviving alias weak owner did not retain control storage");
    aliasWeak.reset();
    require(checked(cache).cachedBlocks == 1 && checked(cache).liveBlocks == 1,
            "Last weak retirement did not return exactly one control block");
    auto third = make(&cache, calls, destroyed, 300);
    require(checked(cache).hits == initial.hits + 1 && checked(cache).upstreamAllocations == 2 &&
            third->words[3] == 303 && second->words[3] == 203,
            "Eligible post-weak reuse did not preserve the new and held payloads");
    // secondWeak deliberately stays alive until after second's deleter, too.
    second.reset(); third.reset();
    require(calls == 3 && destroyed == 3 && checked(cache).liveBlocks == 1,
            "Payload recycler count or retained weak control ownership changed");
    secondWeak.reset();
    require(checked(cache).liveBlocks == 0 && checked(cache).cachedBlocks == 1,
            "Final weak cleanup did not leave only bounded free control storage");
}

template<class T> struct StorageDelete {
    W::Allocator<T> allocator;
    size_t count;
    void operator()(T *p) noexcept { allocator.deallocate(p, count); }
};
template<class T> auto storage(W::Cache *cache, size_t count = 1) {
    W::Allocator<T> a(cache);
    return std::unique_ptr<T, StorageDelete<T>>(a.allocate(count), StorageDelete<T>{a, count});
}
struct alignas(16) Cell { unsigned char bytes[32]; };
struct alignas(16) OtherCell { unsigned char bytes[32]; };
struct alignas(128) OverAligned { unsigned char bytes[128]; };
struct TooLarge { unsigned char bytes[W::maximumBlockBytes + 1]; };
static_assert(std::is_same_v<std::allocator_traits<W::Allocator<Cell>>::rebind_alloc<OtherCell>, W::Allocator<OtherCell>>);

void boundedRetentionAndFallbacks() {
    W::Cache cache(config(2, sizeof(Cell) * 2));
    auto a = storage<Cell>(&cache), b = storage<Cell>(&cache), c = storage<Cell>(&cache);
    std::memset(a.get(), 0x11, sizeof(Cell)); std::memset(b.get(), 0x22, sizeof(Cell));
    std::memset(c.get(), 0x33, sizeof(Cell));
    require(checked(cache).liveBlocks == 3 && checked(cache).cachedBlocks == 0,
            "The free-cache bound must not cap or alias simultaneously live storage");
    a.reset(); b.reset(); c.reset();
    auto s = checked(cache);
    require(s.cachedBlocks == 2 && s.cachedRequestedBytes == 2 * sizeof(Cell) &&
            s.overflowReturns == 1 && s.liveBlocks == 0,
            "Exhausted free cache did not release excess through the original allocator");
    a = storage<Cell>(&cache); b = storage<Cell>(&cache); c = storage<Cell>(&cache);
    s = checked(cache);
    require(s.hits == 2 && s.upstreamAllocations == 4 && s.liveBlocks == 3,
            "Retained control storage and fresh upstream fallback were not distinguished");
    a.reset(); b.reset(); c.reset();
    const auto before = checked(cache);
    {
        auto array = storage<Cell>(&cache, 2);
        auto other = storage<OtherCell>(&cache);
        auto aligned = storage<OverAligned>(&cache);
        auto large = storage<TooLarge>(&cache);
        require(reinterpret_cast<uintptr_t>(aligned.get()) % alignof(OverAligned) == 0,
                "Over-aligned upstream fallback lost its required alignment");
        std::memset(array.get(), 0xa5, 2 * sizeof(Cell)); std::memset(other.get(), 0xb6, sizeof(OtherCell));
        std::memset(aligned.get(), 0xc7, sizeof(OverAligned)); std::memset(large.get(), 0xd8, sizeof(TooLarge));
        require(array.get()[1].bytes[31] == 0xa5 && aligned->bytes[127] == 0xc7 &&
                large->bytes[W::maximumBlockBytes] == 0xd8,
                "Array/type/alignment/size fallback did not provide all requested storage");
        require(checked(cache).cachedBlocks == before.cachedBlocks,
                "Unsupported requests consumed eligible cached storage");
    }
    s = checked(cache);
    require(s.unsupportedAllocations == before.unsupportedAllocations + 4 &&
            s.unsupportedDeallocations == before.unsupportedDeallocations + 4 &&
            s.liveBlocks == 0 && s.liveRequestedBytes == 0 && s.cachedBlocks == before.cachedBlocks,
            "Unsupported fallback returned to the wrong type cache or leaked live accounting");
    W::Cache tiny(config(9, sizeof(Cell) - 1));
    { auto p = storage<Cell>(&tiny); }
    require(checked(tiny).cachedBlocks == 0 && checked(tiny).overflowReturns == 1,
            "Tiny byte budget retained an oversized free block");
    W::Cache zero(config(0, 0));
    { auto p = storage<Cell>(&zero); }
    require(checked(zero).cachedBlocks == 0 && checked(zero).cachedRequestedBytes == 0,
            "Zero configured capacity retained storage");
    W::Config huge;
    huge.maxBlocks = huge.maxCachedBytes = huge.maxBlockBytes = huge.maxAlignment = std::numeric_limits<size_t>::max();
    W::Cache clamped(huge); s = checked(clamped);
    require(s.capacityBlocks == W::maximumBlocks && s.budgetRequestedBytes == W::maximumCachedBytes &&
            s.maxBlockBytes == W::maximumBlockBytes && s.maxAlignment == W::maximumAlignment,
            "Configuration escaped the fixed upper bounds");
    W::Allocator<Cell> same(&cache), sameAgain(&cache), different(&tiny), empty;
    W::Allocator<OtherCell> rebound(same);
    require(same == sameAgain && same == rebound && same != different && same != empty,
            "Allocator rebind/equality lost its cache identity");
}

void constructionFailureRecyclesExactlyOnce() {
    std::atomic<unsigned> calls{0}, destroyed{0};
    W::Cache cache(config(1));
    { auto warm = make(&cache, calls, destroyed, 1); }
    const auto before = checked(cache);
    require(before.cachedBlocks == 1, "Failure fixture did not warm a real control block");
    cache.failNextUpstreamAllocation();
    auto hit = make(&cache, calls, destroyed, 2);
    require(checked(cache).hits == before.hits + 1 && checked(cache).upstreamFailures == 0,
            "Cache hit consumed the injected upstream failure");
    bool failed = false;
    try { auto rejected = make(&cache, calls, destroyed, 3); }
    catch (const std::bad_alloc &) { failed = true; }
    require(failed && calls == 2 && destroyed == 2 && hit->words[0] == 2 &&
            checked(cache).upstreamFailures == 1 && checked(cache).liveBlocks == 1,
            "Real shared_ptr construction failure did not call its recycler exactly once");
    auto retry = make(&cache, calls, destroyed, 4);
    require(retry && retry->words[0] == 4 && checked(cache).upstreamFailures == 1,
            "One-shot upstream failure persisted into a valid retry");
    hit.reset(); retry.reset();
    require(calls == 4 && destroyed == 4 && checked(cache).liveBlocks == 0,
            "Failure/retry path duplicated a recycler or retained live storage");
    // A null cache remains a normal allocator path, including alias/weak life.
    auto ordinary = make(nullptr, calls, destroyed, 5);
    std::weak_ptr<Payload> weak = ordinary;
    ordinary.reset(); weak.reset();
    require(calls == 5 && destroyed == 5, "Null-cache fallback changed shared ownership destruction");
}

void crossThreadAndOriginExit() {
    std::atomic<unsigned> calls{0}, destroyed{0};
    W::Cache cache(config(4)); // Models the production process-lifetime cache.
    std::shared_ptr<Payload> held;
    std::shared_ptr<uint64_t> alias;
    std::weak_ptr<Payload> weak;
    std::exception_ptr error;
    std::thread origin([&] {
        try { held = make(&cache, calls, destroyed, 70);
              alias = std::shared_ptr<uint64_t>(held, &held->words[1]); weak = held; }
        catch (...) { error = std::current_exception(); }
    });
    origin.join(); if (error) std::rethrow_exception(error);
    held.reset();
    require(*alias == 71 && calls == 0, "Origin-thread exit invalidated an alias owner");
    std::thread strongRetirer([&] { alias.reset(); }); strongRetirer.join();
    require(calls == 1 && destroyed == 1 && weak.expired() && checked(cache).cachedBlocks == 0 &&
            checked(cache).liveBlocks == 1, "Foreign last strong release prematurely freed weak control storage");
    std::thread weakRetirer([&] { weak.reset(); }); weakRetirer.join();
    require(checked(cache).cachedBlocks == 1 && checked(cache).liveBlocks == 0,
            "Late foreign weak retirement after origin exit failed to return storage");
    const auto before = checked(cache);
    { auto reused = make(&cache, calls, destroyed, 80); require(reused->words[3] == 83, "Reused payload bytes changed"); }
    require(checked(cache).hits == before.hits + 1, "Post-origin-exit control storage was not reused");
    std::array<std::vector<std::shared_ptr<Payload>>, 4> owners;
    std::array<std::vector<std::weak_ptr<Payload>>, 4> weakOwners;
    std::array<std::exception_ptr, 4> errors{};
    std::vector<std::jthread> threads;
    for (size_t t = 0; t < owners.size(); ++t) threads.emplace_back([&, t] {
        try {
            for (unsigned i = 0; i < 64; ++i) {
                auto p = make(&cache, calls, destroyed, 1000 + t * 64 + i);
                weakOwners[t].push_back(p); owners[t].push_back(std::move(p));
            }
        } catch (...) { errors[t] = std::current_exception(); }
    });
    threads.clear();
    for (const auto &e : errors) if (e) std::rethrow_exception(e);
    require(checked(cache).liveBlocks == 256, "Concurrent producers lost control allocations");
    for (size_t t = 0; t < owners.size(); ++t) threads.emplace_back([&, t] {
        const auto source = (t + 1) % owners.size();
        try {
            for (size_t i = 0; i < owners[source].size(); ++i)
                require(owners[source][i]->words[0] == 1000 + source * 64 + i,
                        "Foreign-held payload was overwritten after producer exit");
            owners[source].clear(); // Payloads die, weak-held control blocks remain.
            for (const auto &w : weakOwners[source]) require(w.expired(), "Last strong owner was retained");
            weakOwners[source].clear();
        } catch (...) { errors[t] = std::current_exception(); }
    });
    threads.clear();
    for (const auto &e : errors) if (e) std::rethrow_exception(e);
    require(calls == 258 && destroyed == 258 && checked(cache).liveBlocks == 0 &&
            checked(cache).liveRequestedBytes == 0 && checked(cache).cachedBlocks <= 4,
            "Concurrent foreign retirement leaked/doubled ownership or exceeded cache capacity");
}
} // namespace

int main() {
    try {
        strongAliasWeakLifetime(); boundedRetentionAndFallbacks();
        constructionFailureRecyclesExactlyOnce(); crossThreadAndOriginExit();
        std::puts("World control-block allocator contracts passed"); return 0;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "World control-block allocator failure: %s\n", e.what()); return 1;
    }
}
