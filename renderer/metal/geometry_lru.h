#pragma once
#include <cstddef>
#include <functional>
#include <iterator>
#include <list>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace DarkRecomp::Metal {
// Geometry identity and its primary-buffer budget are independent of mutable
// siblings such as expanded cull indices. List nodes keep Value references
// stable across hash rehashes and recency touches. Removing a cache owner does
// not revoke any independent ownership held by submitted GPU commands.
template <class Key, class Value, class Hash = std::hash<Key>> class GeometryLruCache {
    struct Entry {
        Key key;
        Value value;
        size_t primaryBytes;
    };
    using Entries = std::list<Entry>;
    Entries entries_; // Oldest first, most recently touched last.
    std::unordered_map<Key, typename Entries::iterator, Hash> lookup_;
    size_t byteLimit_ = 0, primaryBytes_ = 0;

  public:
    explicit GeometryLruCache(size_t byteLimit) : byteLimit_(byteLimit) {}
    GeometryLruCache(const GeometryLruCache &) = delete;
    GeometryLruCache &operator=(const GeometryLruCache &) = delete;

    Value *find(const Key &key) {
        const auto found = lookup_.find(key);
        if (found == lookup_.end())
            return nullptr;
        entries_.splice(entries_.end(), entries_, found->second);
        return &found->second->value;
    }
    const Value *peek(const Key &key) const {
        const auto found = lookup_.find(key);
        return found == lookup_.end() ? nullptr : &found->second->value;
    }
    bool needsEviction(size_t incomingPrimaryBytes) const noexcept {
        // Keep the original admission policy: a single oversized resource is
        // allowed after removing all older entries. Avoid sum overflow.
        return !empty() &&
               (incomingPrimaryBytes > byteLimit_ || primaryBytes_ > byteLimit_ - incomingPrimaryBytes);
    }
    Value *oldest() noexcept { return empty() ? nullptr : &entries_.front().value; }
    const Value *oldest() const noexcept { return empty() ? nullptr : &entries_.front().value; }
    bool evictOldest() {
        if (empty())
            return false;
        const auto &entry = entries_.front();
        lookup_.erase(entry.key);
        primaryBytes_ -= entry.primaryBytes;
        entries_.pop_front();
        return true;
    }
    Value &insert(Key key, Value value, size_t primaryBytes) {
        if (lookup_.find(key) != lookup_.end())
            throw std::logic_error("Duplicate immutable geometry cache identity");
        if (needsEviction(primaryBytes))
            throw std::logic_error("Geometry cache insertion requires eviction");
        entries_.push_back({std::move(key), std::move(value), primaryBytes});
        const auto entry = std::prev(entries_.end());
        try {
            if (!lookup_.emplace(entry->key, entry).second)
                throw std::logic_error("Duplicate immutable geometry cache identity");
        } catch (...) {
            entries_.pop_back();
            throw;
        }
        primaryBytes_ += primaryBytes;
        return entry->value;
    }
    void clear() noexcept {
        lookup_.clear();
        entries_.clear();
        primaryBytes_ = 0;
    }
    bool empty() const noexcept { return entries_.empty(); }
    size_t size() const noexcept { return entries_.size(); }
    size_t primaryBytes() const noexcept { return primaryBytes_; }
    size_t byteLimit() const noexcept { return byteLimit_; }
};
} // namespace DarkRecomp::Metal
