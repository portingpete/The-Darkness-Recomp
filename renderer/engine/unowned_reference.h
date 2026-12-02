#pragma once
#include <cstdint>
#include <memory>

namespace DarkRecomp {
// Non-copyable intrusive cache back-link on immutable geometry/image objects.
// Cloned objects never inherit an existing cache entry link.
struct GpuCacheLink {
    mutable uint64_t owner = 0;
    mutable void* entry = nullptr;
    GpuCacheLink() noexcept = default;
    GpuCacheLink(const GpuCacheLink&) noexcept {}
    GpuCacheLink(GpuCacheLink&&) noexcept {}
    GpuCacheLink& operator=(const GpuCacheLink&) noexcept { owner = 0; entry = nullptr; return *this; }
    GpuCacheLink& operator=(GpuCacheLink&&) noexcept { owner = 0; entry = nullptr; return *this; }
};
// A queued world draw refers to its stored geometry and decoded images
// without owning them: reference counts taken and released for every draw
// were the largest shared cost of the engine and display threads. The owners
// are kept once per pin epoch (a few frames) instead and travel with the
// parts published in that epoch (SimpleMesh::retained), so the references are
// valid while the part that carries the draw exists.
// unownedReference() makes such a reference. Copying, moving and destroying
// it touches no reference count; use_count() is zero.
template<class T> std::shared_ptr<const T> unownedReference(const T* object) noexcept {
    return std::shared_ptr<const T>(std::shared_ptr<const T>(),object);
}
// A real owner of a live object, for anything kept beyond the draw's part: a
// GPU cache entry, a worker job, a weak reference. An object that was never
// owned by a shared pointer is returned as given.
template<class T> std::shared_ptr<const T> ownerOf(const std::shared_ptr<const T>& reference) noexcept {
    if(!reference)return {};
    if(auto owner=reference->weak_from_this().lock())return owner;
    return reference;
}
}
