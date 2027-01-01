#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <new>
#include <utility>
#include <vector>

namespace DarkRecomp::Native {
// Each cache owns its index, under the same lock or on the same thread.
// Normal admissions receive unique nonzero use serials. A hit can only
// increase (priority, use serial) within a frame. Store lower bounds, then
// check the winner against the live map. This keeps work off the hit path.
// Every admission, including ID reuse, must be recorded. Erases are lazy.
template<class Key, class Frame, bool PinPrompts>
class TextureVictimIndex {
    struct Candidate {
        uint64_t used;
        Key id;
        unsigned priority;
        auto rank() const noexcept { return std::pair{priority, used}; }
        bool operator<(const Candidate& rhs) const noexcept { return rank() > rhs.rank(); }
    };
    std::vector<Candidate> heap_;
    Frame frame_ = 0;
    size_t limit_ = 0;
    static constexpr unsigned scanWindow = 6;
    unsigned requests_ = 0, scanLimit_ = scanWindow;
    bool demand_ = false;
    bool indexed_ = false;

    static bool pinned(const auto& entry) noexcept {
        if constexpr (PinPrompts) return entry.image->promptOrigin;
        else return false;
    }
    Candidate candidate(Key id, const auto& entry) const noexcept {
        return {entry.used, id, demand_ ? entry.reuse.priority(frame_) : 0u};
    }
    void push(Candidate value) {
        heap_.push_back(value);
        std::push_heap(heap_.begin(), heap_.end());
    }
    template<class Cache>
    auto scan(Cache& cache) const -> typename Cache::iterator {
        if constexpr (!PinPrompts) {
            if (demand_) {
                auto rank = [this](const auto& entry) {
                    return std::pair{entry.reuse.priority(frame_), entry.used};
                };
                return std::min_element(cache.begin(), cache.end(), [&](const auto& a, const auto& b) {
                    return rank(a.second) < rank(b.second);
                });
            }
            return std::min_element(cache.begin(), cache.end(), [](const auto& a, const auto& b) {
                return a.second.used < b.second.used;
            });
        }
        auto best = cache.end();
        std::pair<unsigned, uint64_t> bestRank{~0u, UINT64_MAX};
        for (auto it = cache.begin(); it != cache.end(); ++it) {
            if (pinned(it->second)) continue;
            const auto rank = candidate(it->first, it->second).rank();
            if (rank < bestRank) {
                bestRank = rank;
                best = it;
            }
        }
        return best;
    }

    template<class Cache>
    auto indexedOldest(Cache& cache) -> typename Cache::iterator {
        if (!indexed_) {
            heap_.clear();
            // Build once with spare slots for admissions. The index never
            // allocates after an insertion has committed to the cache.
            limit_ = cache.size() * 2;
            heap_.reserve(limit_);
            for (const auto& [id, entry] : cache)
                if (!pinned(entry)) heap_.push_back(candidate(id, entry));
            std::make_heap(heap_.begin(), heap_.end());
            indexed_ = true;
        }
        while (!heap_.empty()) {
            std::pop_heap(heap_.begin(), heap_.end());
            const auto old = heap_.back();
            heap_.pop_back();
            const auto it = cache.find(old.id);
            if (it == cache.end() || pinned(it->second)) continue;
            const auto current = candidate(old.id, it->second);
            if (old.rank() == current.rank()) {
                // Speculative uploads tie at rank (0, 0). Match the scan's
                // first such entry, retaining the popped one if different.
                if (!PinPrompts && !current.used) {
                    auto first = std::find_if(cache.begin(), cache.end(), [](const auto& value) {
                        return !value.second.used;
                    });
                    if (first != it) push(current);
                    return first;
                }
                return it;
            }
            if (old.rank() < current.rank()) push(current);
            // A replacement with a lower rank already has its own candidate.
        }
        return cache.end();
    }
public:
    void admitted(Key id, const auto& entry, Frame frame) noexcept {
        if (!indexed_) return;
        if (frame != frame_ || heap_.size() >= limit_ || heap_.size() == heap_.capacity()) {
            indexed_ = false;
            return;
        }
        if (!pinned(entry)) push(candidate(id, entry));
    }

    // The caller removes the returned victim immediately. Pinned prompt
    // images retain metadata that cannot be recovered from guest pixels.
    template<class Cache>
    auto oldest(Cache& cache, Frame frame, bool demand) -> typename Cache::iterator {
        if (frame != frame_ || demand != demand_) {
            // At light pressure a scan is cheaper than building a heap.
            // If the last frame stayed busy, index at the first request.
            scanLimit_ = (frame == frame_ + 1 && demand == demand_ && requests_ >= scanWindow)
                ? 0 : scanWindow;
            frame_ = frame;
            demand_ = demand;
            requests_ = 0;
            indexed_ = false;
        }
        // Zero is the reuse tracker's sentinel. If the frame counter
        // wraps, a hit at zero may decrease the reuse rank.
        if (++requests_ <= scanLimit_ || cache.size() < 64 || !frame) {
            indexed_ = false;
            return scan(cache);
        }
        try {
            return indexedOldest(cache);
        } catch (const std::bad_alloc&) {
            // An index is optional, especially during memory pressure.
            indexed_ = false;
            scanLimit_ = ~0u;
            return scan(cache);
        }
    }
};
// CPU entries keep prompt metadata. Display resources can all be recreated.
using TextureVictims = TextureVictimIndex<uint32_t, uint64_t, true>;
template<class Image> using DisplayTextureVictims = TextureVictimIndex<const Image*, unsigned, false>;
}
