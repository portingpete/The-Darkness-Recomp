#include "renderer/metal/geometry_lru.h"
#include <cstdio>
#include <memory>
#include <stdexcept>

using DarkRecomp::Metal::GeometryLruCache;
namespace {
void require(bool value, const char *message) {
    if (!value)
        throw std::runtime_error(message);
}
struct Value {
    int id = 0;
};
void recencyAndAccounting() {
    GeometryLruCache<int, Value> cache(10);
    require(cache.empty() && cache.size() == 0 && cache.primaryBytes() == 0 &&
                cache.byteLimit() == 10 && !cache.oldest(), "Initial LRU state");
    cache.insert(1, Value{1}, 2);
    cache.insert(2, Value{2}, 3);
    cache.insert(3, Value{3}, 4);
    require(cache.size() == 3 && cache.primaryBytes() == 9 && cache.oldest()->id == 1,
            "Insertion order or primary-byte accounting changed");
    const auto &view = cache;
    require(view.peek(1) && view.peek(1)->id == 1 && cache.oldest()->id == 1,
            "Read-only peek changed recency");
    require(cache.find(1) && cache.oldest()->id == 2, "Cache hit did not touch recency");
    require(!cache.find(99) && !view.peek(99) && cache.oldest()->id == 2,
            "Cache miss changed recency");
    cache.insert(4, Value{4}, 1);
    require(cache.primaryBytes() == 10 && cache.needsEviction(1) && !cache.needsEviction(0),
            "Exact byte-limit boundary changed");
    require(cache.evictOldest() && !view.peek(2) && cache.primaryBytes() == 7 &&
                cache.oldest()->id == 3, "Oldest eviction/accounting changed");
    require(cache.find(3) && cache.oldest()->id == 1, "Second touch order changed");
    require(cache.evictOldest() && !view.peek(1) && cache.primaryBytes() == 5 &&
                cache.oldest()->id == 4, "Touched entry was evicted before older entries");
    require(view.peek(3) && cache.oldest()->id == 4, "Const peek touched the oldest order");
    require(cache.evictOldest() && cache.primaryBytes() == 4 && cache.oldest()->id == 3,
            "Oldest ordering after several touches changed");
    require(cache.evictOldest() && cache.empty() && cache.primaryBytes() == 0 &&
                !cache.evictOldest() && !cache.oldest(), "Empty-cache eviction changed");
}
void oversizedSingleEntry() {
    GeometryLruCache<int, Value> cache(10);
    cache.insert(1, Value{1}, 4);
    cache.insert(2, Value{2}, 6);
    unsigned evictions = 0;
    while (cache.needsEviction(12)) {
        require(cache.evictOldest(), "Oversized insertion could not drain existing entries");
        ++evictions;
    }
    require(evictions == 2 && cache.empty(), "Oversized single-entry policy changed");
    cache.insert(3, Value{3}, 12);
    require(cache.size() == 1 && cache.primaryBytes() == 12 && cache.needsEviction(1),
            "Empty cache did not retain its one oversized entry");
    require(cache.evictOldest() && !cache.needsEviction(1), "Oversized entry could not be replaced");
    cache.insert(4, Value{4}, 1);
    cache.clear();
    require(cache.empty() && cache.primaryBytes() == 0 && !cache.peek(4),
            "Clear left stale entries or byte charges");
}
void stableReferences() {
    GeometryLruCache<int, Value> cache(2048);
    auto *held = &cache.insert(1, Value{1}, 1);
    for (int key = 2; key != 1025; ++key)
        cache.insert(key, Value{key}, 1);
    require(cache.find(1) == held && held->id == 1 && cache.size() == 1024 &&
                cache.primaryBytes() == 1024 && cache.oldest()->id == 2,
            "Map growth invalidated stable production value references or touch order");
}
struct Payload {
    int id = 0;
    std::shared_ptr<int> source, buffer, cullSibling;
};
void evictionAndClearOwnership() {
    GeometryLruCache<int, Payload> cache(16);
    auto source = std::make_shared<int>(1), buffer = std::make_shared<int>(2);
    const std::weak_ptr<int> sourceWeak = source, bufferWeak = buffer;
    cache.insert(1, Payload{1, std::move(source), std::move(buffer), {}}, 4);
    auto *resident = cache.find(1);
    resident->cullSibling = std::make_shared<int>(3);
    const std::weak_ptr<int> cullWeak = resident->cullSibling;
    require(cache.primaryBytes() == 4, "Lazy cull sibling changed the fixed primary-byte policy");
    // A submitted command retains the GPU resources independently of the
    // cache's ownership of its CPU snapshot. Eviction must not invalidate them.
    auto submittedBuffer = resident->buffer, submittedCull = resident->cullSibling;
    require(cache.evictOldest() && sourceWeak.expired() && !bufferWeak.expired() &&
                !cullWeak.expired() && *submittedBuffer == 2 && *submittedCull == 3 &&
                cache.primaryBytes() == 0, "Eviction damaged retained command resources");
    submittedBuffer.reset();
    submittedCull.reset();
    require(bufferWeak.expired() && cullWeak.expired(), "Evicted resource ownership leaked");
    auto secondSource = std::make_shared<int>(4), secondBuffer = std::make_shared<int>(5),
         secondCull = std::make_shared<int>(6);
    const std::weak_ptr<int> a = secondSource, b = secondBuffer, c = secondCull;
    cache.insert(2, Payload{2, std::move(secondSource), std::move(secondBuffer), std::move(secondCull)}, 8);
    cache.clear();
    require(a.expired() && b.expired() && c.expired() && cache.empty() && cache.primaryBytes() == 0,
            "Clear did not release source, primary and cull sibling ownership");
}
} // namespace
int main() {
    try {
        recencyAndAccounting();
        oversizedSingleEntry();
        stableReferences();
        evictionAndClearOwnership();
        std::puts("GeometryLRU passed: recency, deterministic eviction, byte limits, oversized policy, "
                  "stable references and retained source/buffer/cull lifetimes.");
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "GeometryLRU: %s\n", error.what());
        return 1;
    }
}
