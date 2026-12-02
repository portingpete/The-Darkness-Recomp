#include "stored_geometry.h"
#if defined(_WIN32)
#include "native_layer.h"
#endif
#include "runtime/native/stall_profiler.h"
#include "simple_mesh.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <utility>
#include <vector>
#if defined(__APPLE__)
#include <windows.h>
#endif

namespace DarkRecomp::Native {
namespace {
constexpr uint32_t context = 0x82A69B00;
constexpr uint32_t maxVertices = 65535, maxIndices = 65535 * 3;
constexpr size_t maxVertexBytes = 4 * 1024 * 1024;
// Original byte-size table 82A3D31C, used by 82760538 and 82762328.
constexpr std::array<uint8_t, 27> formatSizes{0,4,8,12,16,2,4,6,8,2,4,6,8,6,4,4,4,4,4,4,2,4,8,2,4,6,8};
uint16_t be16(const uint8_t* p) { return uint16_t((uint16_t(p[0]) << 8) | p[1]); }
uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
bool read(uint8_t* base, uint32_t address, uint32_t& result) {
    uint8_t bytes[4];
    if (!copyRenderMemory(base, address, bytes, sizeof(bytes))) return false;
    result = be32(bytes); return true;
}
bool live(uint8_t* base, uint32_t address, uint32_t id, std::array<uint8_t, 108>& resource) {
    if (!id || id >= 65536) return false;
#if defined(__APPLE__)
    // Only these six metadata reads share the mapping lease. Callers may
    // already own their cache mutex; this helper never acquires it or waits
    // for a job, and releases the lease before returning to cache operations.
    DarkMacGuestMemoryReadLease readLease(DarkMacExtraMetadataLeasesEnabled(),
                                         DarkMacGuestReadSpanCacheEnabled());
#endif
    uint32_t table = 0, resolved = 0, manager = 0, validity = 0;
    uint8_t flags = 0;
    return copyRenderMemory(base, address, resource.data(), resource.size()) &&
        be16(resource.data() + 92) == id && read(base, context + 16636, table) && table &&
        uint64_t(table) + (uint64_t(id) + 1) * 4 + 4 <= 0x100000000ull &&
        read(base, table + (id + 1) * 4, resolved) && resolved == address &&
        read(base, context + 160, manager) && manager && uint64_t(manager) + 28 <= 0x100000000ull &&
        read(base, manager + 24, validity) && validity && uint64_t(validity) + id < 0x100000000ull &&
        copyRenderMemory(base, validity + id, &flags, 1) && (flags & 1);
}
uint32_t holder(const StoredGeometry& geometry, const uint8_t* resource, unsigned offset) {
    const uint32_t pointer = be32(resource + offset + 36);
    return pointer ? pointer : (be32(resource + offset) ? geometry.address + offset + 4 : 0);
}
bool sameBinding(const StoredGeometry& geometry, const uint8_t* current, bool vertices) {
    const auto* saved = geometry.resource.data();
    if (vertices)
        return current[96] == geometry.stride && std::memcmp(current + 8, saved + 8, 4) == 0 &&
            std::memcmp(current + 100, saved + 100, 8) == 0 && holder(geometry, current, 12) &&
            holder(geometry, current, 12) == holder(geometry, saved, 12);
    return be16(current + 94) * 3u == geometry.indices.size() && holder(geometry, current, 52) &&
        holder(geometry, current, 52) == holder(geometry, saved, 52);
}
}

bool decodeStoredAttribute(const StoredGeometry& geometry, uint32_t vertex, uint32_t slot,
                           std::array<float, 4>& out) noexcept {
    if (slot >= 16 || vertex >= geometry.vertexCount || !geometry.stride ||
        (geometry.conversionMask & ~31u) || uint64_t(geometry.vertexCount) * geometry.stride != geometry.vertices.size())
        return false;
    uint32_t stride = 0, offset = 0;
    for (size_t i = 0; i < geometry.formats.size(); ++i) {
        const auto format = geometry.formats[i];
        if (format >= formatSizes.size()) return false;
        if (i == slot) offset = stride;
        stride += formatSizes[format];
    }
    if (stride != geometry.stride) return false;
    const auto format = geometry.formats[slot];
    if (!format) return false;
    const uint8_t* p = geometry.vertices.data() + size_t(vertex) * stride + offset;
    std::array<float, 4> decoded{0, 0, 0, 1};
    if (format <= 4) {
        for (unsigned i = 0; i < format; ++i) decoded[i] = std::bit_cast<float>(be32(p + i * 4));
    } else if (format >= 9 && format <= 12) {
        for (unsigned i = 0; i < format - 8u; ++i) decoded[i] = float(be16(p + i * 2));
    } else if (format == 14 || format == 15) {
        // Original float constants: 8209DF0C (1/2047), 8209DF08
        // (1/1023), 8209DFE0 (1/511). These are unsigned 11:11:10
        // fields. Format 14 is not a signed DXGI normalized format.
        constexpr float s2047 = std::bit_cast<float>(0x3A001002u);
        constexpr float s1023 = std::bit_cast<float>(0x3A802008u);
        constexpr float s511 = std::bit_cast<float>(0x3B004020u);
        const uint32_t packed = be32(p);
        const float xy = format == 15 ? s2047 : s1023, z = format == 15 ? s1023 : s511;
        decoded[0] = float(packed & 2047u) * xy;
        decoded[1] = float((packed >> 11) & 2047u) * xy;
        decoded[2] = float(packed >> 22) * z;
    } else if (format >= 16 && format <= 18) {
        const uint32_t packed = be32(p);
        constexpr float s255 = std::bit_cast<float>(0x3B808081u); // 8209DCCC.
        for (unsigned i = 0; i < 4; ++i) {
            const unsigned component = format == 18 && (i == 0 || i == 2) ? 2 - i : i;
            decoded[i] = float((packed >> (component * 8)) & 255u);
            if (format != 17) decoded[i] *= s255;
        }
    } else return false;
    if (slot < 5 && (geometry.conversionMask & (1u << slot))) {
        const uint8_t* conversion = geometry.conversionConstants.data() + slot * 32;
        for (unsigned i = 0; i < 4; ++i) {
            const float scale = std::bit_cast<float>(be32(conversion + i * 4));
            const float offsetValue = std::bit_cast<float>(be32(conversion + 16 + i * 4));
            if (!std::isfinite(scale) || !std::isfinite(offsetValue)) return false;
            // Match the original single-round multiply-add in the AOT CPU
            // converter; do not round the product to float before addition.
            decoded[i] = float(double(scale) * double(decoded[i]) + double(offsetValue));
        }
    }
    if (!std::all_of(decoded.begin(), decoded.end(), [](float value) { return std::isfinite(value); })) return false;
    out = decoded;
    return true;
}

StoredGeometryCache::StoredGeometryCache(size_t byteLimit, size_t entryLimit)
    : byId_(65536), generations_(65536), byteLimit_(byteLimit), entryLimit_(entryLimit) {}

StoredGeometryCache::Entries::iterator StoredGeometryCache::eraseEntry(Entries::iterator entry) {
    byId_[entry->first]=nullptr;
    const uint32_t address = entry->second.geometry->address, id = entry->first;
    if (auto range = byAddress_.equal_range(address); range.first != range.second)
        for (auto it = range.first; it != range.second; ++it)
            if (it->second == id) { byAddress_.erase(it); break; }
    stats_.cachedBytes-=entry->second.geometry->bytes();
    return entries_.erase(entry);
}

bool StoredDrawRequest::matches(uint32_t returnAddress, uint32_t primitive, uint32_t baseVertex,
                                uint32_t first, uint32_t count) const noexcept {
    if (returnAddress != caller || primitive != 4 || baseVertex || first != firstIndex) return false;
    // 8225E218 reads the complete triangle count from resource+94 (BE16)
    // after preparation. 8225E2F0 instead receives an explicit subset.
    if (caller == 0x8225E2E0) return count && count % 3 == 0 && count <= 3u * 65535u;
    return caller == 0x8225E3B8 && uint64_t(triangles) * 3 == count;
}


StoredDraw StoredDrawRequest::resolve(StoredGeometryCache& cache, uint8_t* base, uint32_t returnAddress,
                                     uint32_t primitive, uint32_t baseVertex, uint32_t first, uint32_t count,
                                     uint32_t boundVertexId, uint32_t boundIndexBuffer) const noexcept {
    if (boundVertexId != vertices || !matches(returnAddress,primitive,baseVertex,first,count)) return {};
    auto owned = cache.draw(base,vertices,indices,first,count,boundIndexBuffer);
    if (owned && caller == 0x8225E2E0 && count != owned.indices->indices.size()) return {};
    return owned;
}

bool StoredDrawRequest::resolveInto(StoredGeometryCache& cache, uint8_t* base, uint32_t returnAddress,
                                  uint32_t primitive, uint32_t baseVertex, uint32_t first, uint32_t count,
                                  uint32_t boundVertexId, uint32_t boundIndexBuffer, StoredDraw& output) const noexcept {
    // Keep the legacy request, live-resource and whole-count checks above.
    // draw() constructs directly into this local; move assignment then transfers
    // only initialized members into the final capture destination.
    if (boundVertexId != vertices || !matches(returnAddress,primitive,baseVertex,first,count)) {
        output = {}; return false;
    }
    auto owned = cache.draw(base,vertices,indices,first,count,boundIndexBuffer);
    if (owned && caller == 0x8225E2E0 && count != owned.indices->indices.size()) {
        output = {}; return false;
    }
    output = std::move(owned);
    return bool(output);
}

StoredUpload StoredGeometryCache::begin(uint8_t* base, uint32_t address) noexcept {
    StallProfiler::Scope stallCache(StallProfiler::Section::Rendering, "StoredGeometryCache::begin",
        0, 0, address, "guest geometry resource");
    StoredUpload upload;
    try {
        std::unique_lock lock(mutex_, std::defer_lock);
        {
            StallProfiler::Scope stallWait(StallProfiler::Section::Wait, "StoredGeometryCache::begin mutex",
                0, 0, reinterpret_cast<uint64_t>(&mutex_), "stored geometry cache mutex");
            lock.lock();
        }
        ++stats_.started;
        // Invalidate before calling the original provider, including address
        // reuse under a new ID and failed replacements. An old in-flight
        // upload must not resurrect a newer generation. The address index
        // finds same-address entries directly instead of scanning all entries.
        if (auto range = byAddress_.equal_range(address); range.first != range.second) {
            std::vector<uint32_t> doomed;
            for (auto it = range.first; it != range.second; ++it) doomed.push_back(it->second);
            for (uint32_t id : doomed) {
                ++generations_[id];
                if (auto it = entries_.find(id); it != entries_.end()) eraseEntry(it);
            }
        }
        std::array<uint8_t, 108> resource;
        if (!copyRenderMemory(base, address, resource.data(), resource.size())) return upload;
        const uint32_t id = be16(resource.data() + 92);
        if (!id) return upload;
        upload.generation = ++generations_[id];
        if (auto it = entries_.find(id); it != entries_.end()) {
            eraseEntry(it);
        }
        upload.geometry = std::make_unique<StoredGeometry>();
        upload.geometry->address = address; upload.geometry->id = id;
    } catch (...) { upload.failed = true; }
    return upload;
}

void StoredGeometryCache::vertices(StoredUpload& upload, uint8_t* base, uint32_t descriptor,
    uint32_t destination, uint32_t formats, uint32_t constants, uint32_t mask) noexcept {
    StallProfiler::Scope stallCache(StallProfiler::Section::Rendering, "StoredGeometryCache::vertices",
        0, 0, destination, "guest converted vertices");
    if (!upload.geometry || upload.failed) return;
    try {
        auto& geometry = *upload.geometry;
        uint8_t description[448];
        if (!geometry.vertices.empty() || (mask & ~31u) ||
            !copyRenderMemory(base, descriptor, description, sizeof(description)) ||
            !copyRenderMemory(base, formats, geometry.formats.data(), geometry.formats.size())) {
            upload.failed = true; return;
        }
        // 82762328 does not consume incoming r8. At 827623E4 it loads
        // descriptor+424 and passes that count on the stack to 82760598.
        const uint32_t count = be32(description + 424);
        if (!count || count > maxVertices) { upload.failed = true; return; }
        uint32_t stride = 0;
        for (size_t slot = 0; slot < geometry.formats.size(); ++slot) {
            const auto format = geometry.formats[slot];
            const auto source = description[392 + slot];
            // 82762328 skips absent source slots without advancing the
            // output cursor. Both layouts must therefore have the same
            // occupied slots; otherwise cached semantic offsets are wrong.
            if (format >= formatSizes.size() || source >= formatSizes.size() ||
                bool(format) != bool(source) || (source && !be32(description + slot * 4))) {
                upload.failed = true; return;
            }
            stride += formatSizes[format];
        }
        const uint64_t bytes = uint64_t(count) * stride;
        if (!stride || stride > 255 || bytes > maxVertexBytes || bytes > byteLimit_ ||
            (mask && !constants) || (constants && !copyRenderMemory(base, constants,
                geometry.conversionConstants.data(), geometry.conversionConstants.size()))) {
            upload.failed = true; return;
        }
        geometry.vertices.resize(size_t(bytes));
        if (!copyRenderMemory(base, destination, geometry.vertices.data(), geometry.vertices.size())) {
            upload.failed = true; return;
        }
        geometry.vertexCount = count; geometry.stride = stride; geometry.conversionMask = mask;
    } catch (...) { upload.failed = true; }
}

void StoredGeometryCache::indices(StoredUpload& upload, uint8_t* base, uint32_t destination,
                                 uint32_t capacity, uint32_t produced) noexcept {
    StallProfiler::Scope stallCache(StallProfiler::Section::Rendering, "StoredGeometryCache::indices",
        0, 0, destination, "guest converted indices");
    if (!upload.geometry || upload.failed) return;
    try {
        auto& geometry = *upload.geometry;
        if (!geometry.indices.empty() || !capacity || capacity > maxIndices || produced != capacity ||
            !produced || produced % 3 || uint64_t(produced) * 2 > byteLimit_) {
            upload.failed = true; return;
        }
        // The stored expansion allocates the total count from 82764320. A
        // short result is not a complete stored IB, unlike immediate chunks.
        geometry.indices.resize(produced);
        if (!copyRenderMemory(base, destination, geometry.indices.data(), size_t(produced) * 2)) {
            upload.failed = true; return;
        }
        for (auto& index : geometry.indices) {
            index = be16(reinterpret_cast<const uint8_t*>(&index));
            geometry.maximumIndex = (std::max)(geometry.maximumIndex, index);
        }
    } catch (...) { upload.failed = true; }
}

bool StoredGeometryCache::finish(StoredUpload&& upload, uint8_t* base) noexcept {
    StallProfiler::Scope stallCache(StallProfiler::Section::Rendering, "StoredGeometryCache::finish",
        0, 0, upload.geometry ? upload.geometry->address : 0, "guest geometry resource");
    try {
        std::unique_lock lock(mutex_, std::defer_lock);
        {
            StallProfiler::Scope stallWait(StallProfiler::Section::Wait, "StoredGeometryCache::finish mutex",
                0, 0, reinterpret_cast<uint64_t>(&mutex_), "stored geometry cache mutex");
            lock.lock();
        }
        auto& geometry = upload.geometry;
        if (upload.failed || !geometry || !geometry->id || geometry->id>=byId_.size() ||
            !geometry->bytes() || geometry->bytes() > byteLimit_ || !entryLimit_ ||
            upload.generation != generations_[geometry->id] ||
            !live(base, geometry->address, geometry->id, geometry->resource) ||
            (!geometry->vertices.empty() && !sameBinding(*geometry, geometry->resource.data(), true)) ||
            (!geometry->indices.empty() && !sameBinding(*geometry, geometry->resource.data(), false))) {
            ++stats_.rejectedUploads; return false;
        }
        while (!entries_.empty() && (entries_.size() >= entryLimit_ || stats_.cachedBytes + geometry->bytes() > byteLimit_)) {
            StallProfiler::Scope stallEviction(StallProfiler::Section::Rendering, "StoredGeometryCache LRU eviction");
            auto oldest = std::min_element(entries_.begin(), entries_.end(),
                [](const auto& a, const auto& b) { return a.second.used < b.second.used; });
            eraseEntry(oldest); ++stats_.evicted;
        }
        const auto id = geometry->id;
        const auto bytes = geometry->bytes();
        auto [entry,inserted]=entries_.emplace(id, Entry{std::shared_ptr<const StoredGeometry>(std::move(geometry)), ++clock_});
        if(!inserted) {++stats_.rejectedUploads;return false;}
        byId_[id]=&entry->second;
        byAddress_.emplace(entry->second.geometry->address, id);
        stats_.cachedBytes += bytes; ++stats_.published; return true;
    } catch (...) { return false; }
}

StoredDraw StoredGeometryCache::draw(uint8_t* base, uint32_t vertexId, uint32_t indexId,
                                     uint32_t firstIndex, uint32_t indexCount, uint32_t boundIndexBuffer) noexcept {
    // Phase 1: snapshot owned geometry under the lock. Guest validation below
    // performs a dozen SEH-guarded guest reads; holding the lock across them
    // would serialize any concurrent hook on memory latency.
    std::shared_ptr<const StoredGeometry> vertices, indices;
    uint32_t vertexAddress = 0, indexAddress = 0;
    uint64_t vertexGeneration = 0, indexGeneration = 0;
    const void* vertexEntry = nullptr;
    const void* indexEntry = nullptr;
    bool combined = false;
    try {
        std::lock_guard lock(mutex_);
        auto* v=vertexId<byId_.size()?byId_[vertexId]:nullptr;
        auto* i=indexId<byId_.size()?byId_[indexId]:nullptr;
        if (!v || !i) { ++stats_.missingDraws; return {}; }
        vertices = v->geometry; indices = i->geometry;
        vertexAddress = vertices->address; indexAddress = indices->address;
        vertexGeneration = generations_[vertexId]; indexGeneration = generations_[indexId];
        vertexEntry = v; indexEntry = i; combined = (v == i);
    } catch (...) { return {}; }
    // Phase 2: lock-free validation against the snapshots. Owned vectors stay
    // alive through the snapshot references even if evicted concurrently.
    enum class Verdict { kMatch, kMissing, kInvalid };
    Verdict verdict = Verdict::kMatch;
    try {
        std::array<uint8_t, 108> currentV, currentI;
        // A combined vertex/index resource has one identity and one descriptor.
        // Validate that live descriptor once, then check BOTH bindings against
        // the same owned bytes. Separate IDs retain independent validation.
        if (!live(base, vertexAddress, vertexId, currentV) ||
            (!combined && !live(base, indexAddress, indexId, currentI))) {
            verdict = Verdict::kMissing;
        } else {
            const auto* currentIndex = combined ? currentV.data() : currentI.data();
            if (!sameBinding(*vertices, currentV.data(), true) || !sameBinding(*indices, currentIndex, false) ||
                vertices->vertices.empty() || indices->indices.empty() || !boundIndexBuffer ||
                boundIndexBuffer != holder(*indices, currentIndex, 52)) {
                verdict = Verdict::kMissing;
            } else if (!indexCount || indexCount % 3 || uint64_t(firstIndex) + indexCount > indices->indices.size()) {
                verdict = Verdict::kInvalid;
            } else if (indices->maximumIndex >= vertices->vertexCount &&
                std::any_of(indices->indices.begin() + firstIndex, indices->indices.begin() + firstIndex + indexCount,
                    [&](uint16_t index) { return index >= vertices->vertexCount; })) {
                // The common same-resource case is O(1). Separate IB/VB IDs may use
                // a valid subset even when another part of that IB exceeds this VB.
                verdict = Verdict::kInvalid;
            }
        }
    } catch (...) { return {}; }
    // Phase 3: confirm neither entry was replaced during validation, then
    // publish LRU/statistics. A replacement is a safe miss, never stale data.
    try {
        std::lock_guard lock(mutex_);
        auto* v=vertexId<byId_.size()?byId_[vertexId]:nullptr;
        auto* i=indexId<byId_.size()?byId_[indexId]:nullptr;
        if (!v || !i || v != vertexEntry || i != indexEntry ||
            generations_[vertexId] != vertexGeneration || generations_[indexId] != indexGeneration) {
            ++stats_.missingDraws; return {};
        }
        if (verdict == Verdict::kMissing) { ++stats_.missingDraws; return {}; }
        if (verdict == Verdict::kInvalid) { ++stats_.invalidDraws; return {}; }
        v->used = i->used = ++clock_;
        ++stats_.matchedDraws;
        return {std::move(vertices), std::move(indices), firstIndex, indexCount};
    } catch (...) { return {}; }
}
std::shared_ptr<const StoredGeometry> StoredGeometryCache::vertexStream(uint8_t* base,uint32_t id,uint32_t bound) noexcept {
    std::shared_ptr<const StoredGeometry> geometry;
    uint32_t address = 0;
    uint64_t generation = 0;
    const void* entry = nullptr;
    try {
        std::lock_guard lock(mutex_);
        auto* found=id<byId_.size()?byId_[id]:nullptr;
        if (!found || !bound) return {};
        geometry = found->geometry; address = geometry->address;
        generation = generations_[id]; entry = found;
    } catch (...) {return {};}
    std::array<uint8_t,108> current;
    bool valid = false;
    try {
        const auto& g=*geometry;
        valid = !g.vertices.empty() && live(base,address,id,current) && sameBinding(g,current.data(),true) &&
            bound==holder(g,current.data(),12);
    } catch (...) {return {};}
    if (!valid) return {};
    try {
        std::lock_guard lock(mutex_);
        auto* found=id<byId_.size()?byId_[id]:nullptr;
        if (!found || found != entry || generations_[id] != generation) return {};
        found->used=++clock_;return found->geometry;
    } catch (...) {return {};}
}
uint32_t StoredGeometryCache::takePins(std::vector<std::shared_ptr<const StoredGeometry>>& out) {
    std::lock_guard lock(mutex_);
    if (out.empty()) out.swap(pins_); // Also hands this cache the caller's reserved storage.
    else {
        out.insert(out.end(), std::make_move_iterator(pins_.begin()), std::make_move_iterator(pins_.end()));
        pins_.clear();
    }
    if (!++pinEpoch_) ++pinEpoch_;
    return pinEpoch_;
}
void StoredGeometryCache::pinnedNow(std::vector<const StoredGeometry*>& out) const {
    std::lock_guard lock(mutex_);
    for (const auto& pin : pins_) out.push_back(pin.get());
}
StoredGeometryStats StoredGeometryCache::stats() const {
    std::lock_guard lock(mutex_);
    auto result = stats_; result.cachedResources = entries_.size(); return result;
}
#if defined(_WIN32)
// NATIVE_LAYER_BEGIN: stored geometry fast path. Same conditions, statistics and LRU updates as
// draw(); guest reads are direct loads inside one SEH-covered call; the cache lock is held once.
namespace {
// Mirrors live() + sameBinding() + holder() directly on guest memory without 108-byte stack copies.
// A fault leaves the decision to the original draw(), which reports it as missing.
__attribute__((hot)) __declspec(noinline) bool fastVerifyDrawImpl(
    const uint8_t* base, const StoredGeometry& vertices, uint32_t vertexId,
    const StoredGeometry& indices, uint32_t indexId, bool combined, uint32_t boundIndexBuffer) {
    if (!vertexId || vertexId >= 65536 || !nativeGuestRange(vertices.address, 108)) return false;
    const uint8_t* vRes = base + vertices.address;
    if (be16(vRes + 92) != vertexId) return false;
    const uint32_t table = nativeGuest32(base, context + 16636);
    if (!table || uint64_t(table) + (uint64_t(vertexId) + 1) * 4 + 4 > 0x100000000ull) return false;
    if (nativeGuest32(base, table + (vertexId + 1) * 4) != vertices.address) return false;
    const uint32_t manager = nativeGuest32(base, context + 160);
    if (!manager || uint64_t(manager) + 28 > 0x100000000ull) return false;
    const uint32_t validity = nativeGuest32(base, manager + 24);
    if (!validity || uint64_t(validity) + vertexId >= 0x100000000ull) return false;
    if ((base[validity + vertexId] & 1) == 0) return false;
    const uint8_t* iRes = vRes;
    if (!combined) {
        if (!indexId || indexId >= 65536 || !nativeGuestRange(indices.address, 108)) return false;
        iRes = base + indices.address;
        if (be16(iRes + 92) != indexId) return false;
        if (uint64_t(table) + (uint64_t(indexId) + 1) * 4 + 4 > 0x100000000ull) return false;
        if (nativeGuest32(base, table + (indexId + 1) * 4) != indices.address) return false;
        if (uint64_t(validity) + indexId >= 0x100000000ull) return false;
        if ((base[validity + indexId] & 1) == 0) return false;
    }
    return sameBinding(vertices, vRes, true) && sameBinding(indices, iRes, false) &&
        boundIndexBuffer && boundIndexBuffer == holder(indices, iRes, 52);
}
// 1 = live & bound, 0 = missing/mismatched, -1 = fault.
int guardedVerifyDraw(const uint8_t* base, const StoredGeometry& vertices, uint32_t vertexId,
                      const StoredGeometry& indices, uint32_t indexId, bool combined, uint32_t boundIndexBuffer) noexcept {
#ifdef _WIN32
    __try { return fastVerifyDrawImpl(base, vertices, vertexId, indices, indexId, combined, boundIndexBuffer) ? 1 : 0; }
    __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION || GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
              ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) { return -1; }
#else
    // Preserve the original POSIX guarded-copy path until a native guard is available.
    return -1;
#endif
}
bool fastVerifyBatchVertexImpl(const uint8_t* base, const StoredGeometry& vertices, uint32_t vertexId,
                               const uint8_t*& outVRes, uint32_t& outTable, uint32_t& outValidity) {
    if (!vertexId || vertexId >= 65536 || !nativeGuestRange(vertices.address, 108)) return false;
    const uint8_t* vRes = base + vertices.address;
    if (be16(vRes + 92) != vertexId) return false;
    const uint32_t table = nativeGuest32(base, context + 16636);
    if (!table || uint64_t(table) + (uint64_t(vertexId) + 1) * 4 + 4 > 0x100000000ull) return false;
    if (nativeGuest32(base, table + (vertexId + 1) * 4) != vertices.address) return false;
    const uint32_t manager = nativeGuest32(base, context + 160);
    if (!manager || uint64_t(manager) + 28 > 0x100000000ull) return false;
    const uint32_t validity = nativeGuest32(base, manager + 24);
    if (!validity || uint64_t(validity) + vertexId >= 0x100000000ull) return false;
    if ((base[validity + vertexId] & 1) == 0) return false;
    if (!sameBinding(vertices, vRes, true)) return false;
    outVRes = vRes;
    outTable = table;
    outValidity = validity;
    return true;
}
int guardedVerifyBatchVertex(const uint8_t* base, const StoredGeometry& vertices, uint32_t vertexId,
                             const uint8_t*& outVRes, uint32_t& outTable, uint32_t& outValidity) noexcept {
#ifdef _WIN32
    __try { return fastVerifyBatchVertexImpl(base, vertices, vertexId, outVRes, outTable, outValidity) ? 1 : 0; }
    __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION || GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
              ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) { return -1; }
#else
    return -1;
#endif
}
bool fastVerifyBatchIndexImpl(const uint8_t* base, const uint8_t* vRes, const StoredGeometry& indices,
                              uint32_t indexId, uint32_t table, uint32_t validity, bool combined,
                              uint32_t& outBoundIB) {
    const uint8_t* iRes = vRes;
    if (!combined) {
        if (!indexId || indexId >= 65536 || !nativeGuestRange(indices.address, 108)) return false;
        iRes = base + indices.address;
        if (be16(iRes + 92) != indexId) return false;
        if (uint64_t(table) + (uint64_t(indexId) + 1) * 4 + 4 > 0x100000000ull) return false;
        if (nativeGuest32(base, table + (indexId + 1) * 4) != indices.address) return false;
        if (uint64_t(validity) + indexId >= 0x100000000ull) return false;
        if ((base[validity + indexId] & 1) == 0) return false;
    }
    if (!sameBinding(indices, iRes, false)) return false;
    outBoundIB = holder(indices, iRes, 52);
    return outBoundIB != 0;
}
bool fastVerifyBatchIndicesImpl(const uint8_t* base, const uint8_t* vRes, const StoredGeometry* verticesPtr,
                                uint32_t table, uint32_t validity, const StoredGeometryCache::FastBatchInput* inputs,
                                const StoredGeometry* const* indexGeoms, size_t scan, uint32_t* outBoundIBs,
                                size_t& outDone) {
    uint32_t prevIndexId = 0;
    uint32_t prevBoundIB = 0;
    for (size_t k = 0; k < scan; ++k) {
        const uint32_t indexId = inputs[k].indices;
        if (k > 0 && indexId == prevIndexId) {
            outBoundIBs[k] = prevBoundIB;
            outDone = k + 1;
            continue;
        }
        uint32_t boundIB = 0;
        const StoredGeometry* idxGeom = indexGeoms[k];
        if (!fastVerifyBatchIndexImpl(base, vRes, *idxGeom, indexId, table, validity,
                                      idxGeom == verticesPtr, boundIB)) {
            return false;
        }
        prevIndexId = indexId;
        prevBoundIB = boundIB;
        outBoundIBs[k] = boundIB;
        outDone = k + 1;
    }
    return true;
}
size_t guardedVerifyBatchIndices(const uint8_t* base, const uint8_t* vRes, const StoredGeometry* verticesPtr,
                                 uint32_t table, uint32_t validity, const StoredGeometryCache::FastBatchInput* inputs,
                                 const StoredGeometry* const* indexGeoms, size_t scan, uint32_t* outBoundIBs) noexcept {
#ifdef _WIN32
    size_t done = 0;
    __try {
        fastVerifyBatchIndicesImpl(base, vRes, verticesPtr, table, validity, inputs, indexGeoms, scan, outBoundIBs, done);
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION || GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
                ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
    }
    return done;
#else
    (void)base; (void)vRes; (void)verticesPtr; (void)table; (void)validity;
    (void)inputs; (void)indexGeoms; (void)scan; (void)outBoundIBs;
    return 0;
#endif
}
}
__attribute__((hot)) int StoredGeometryCache::drawFast(uint8_t* base, uint32_t vertexId, uint32_t indexId, uint32_t firstIndex,
                                  uint32_t indexCount, uint32_t boundIndexBuffer, StoredDraw& output) noexcept {
    try {
        std::lock_guard lock(mutex_);
        auto* v=vertexId<byId_.size()?byId_[vertexId]:nullptr;
        auto* i=indexId<byId_.size()?byId_[indexId]:nullptr;
        if (!v || !i) { ++stats_.missingDraws; return 1; }
        const auto& vertices = v->geometry;
        const auto& indices = i->geometry;
        const bool combined = v == i;
        const int verified = guardedVerifyDraw(base, *vertices, vertexId, *indices, indexId, combined, boundIndexBuffer);
        if (verified < 0) return 2;
        bool missing = false, invalid = false;
        if (!verified || vertices->vertices.empty() || indices->indices.empty()) {
            missing = true;
        } else if (!indexCount || indexCount % 3 || uint64_t(firstIndex) + indexCount > indices->indices.size()) {
            invalid = true;
        } else if (indices->maximumIndex >= vertices->vertexCount &&
            std::any_of(indices->indices.begin() + firstIndex, indices->indices.begin() + firstIndex + indexCount,
                [&](uint16_t index) { return index >= vertices->vertexCount; })) {
            invalid = true;
        }
        if (missing) { ++stats_.missingDraws; return 1; }
        if (invalid) { ++stats_.invalidDraws; return 1; }
        if (drawReferencesOwned) [[unlikely]] {
            output.vertices = vertices;
            output.indices = indices;
            output.pinEpoch = 0;
        } else {
            // One owner per entry and epoch instead of two reference counts per draw.
            if (v->pinEpoch != pinEpoch_) { pins_.push_back(vertices); v->pinEpoch = pinEpoch_; }
            if (i->pinEpoch != pinEpoch_) { pins_.push_back(indices); i->pinEpoch = pinEpoch_; }
            output.vertices = unownedReference(vertices.get());
            output.indices = unownedReference(indices.get());
            output.pinEpoch = pinEpoch_;
        }
        v->used = i->used = ++clock_;
        ++stats_.matchedDraws;
        output.firstIndex = firstIndex;
        output.indexCount = indexCount;
        output.transforms.reset();
        output.vertexBindings.reset();
        return 0;
    } catch (...) { return 2; }
}
__attribute__((hot)) size_t StoredGeometryCache::drawFastBatch(uint8_t* base, uint32_t vertexId, const FastBatchInput* inputs,
                                                                 size_t count, FastBatchOutput* outputs) noexcept {
    if (!count || !vertexId || vertexId >= byId_.size() || !inputs || !outputs || drawReferencesOwned) return 0;
    try {
        std::lock_guard lock(mutex_);
        auto* v = byId_[vertexId];
        if (!v) return 0;
        const auto& vertices = v->geometry;
        if (vertices->vertices.empty()) return 0;
        const StoredGeometry* verticesPtr = vertices.get();
        const uint8_t* vRes = nullptr;
        uint32_t table = 0, validity = 0;
        if (guardedVerifyBatchVertex(base, *vertices, vertexId, vRes, table, validity) <= 0) return 0;
        size_t totalDone = 0;
        bool vertexPinned = false;
        while (totalDone < count) {
            constexpr size_t kChunk = 64;
            std::array<Entry*, kChunk> entries{};
            std::array<const StoredGeometry*, kChunk> indexGeoms{};
            std::array<uint32_t, kChunk> boundIBs{};
            const size_t remaining = (std::min)(count - totalDone, kChunk);
            size_t scan = 0;
            uint32_t prevIndexId = 0;
            Entry* prevEntry = nullptr;
            const size_t byIdCount = byId_.size();
            const uint32_t vertexCount = vertices->vertexCount;
            for (; scan < remaining; ++scan) {
                const auto& in = inputs[totalDone + scan];
                if (in.vertices != vertexId || !in.indexCount || (in.indexCount % 3)) break;
                Entry* i = (in.indices == prevIndexId && prevEntry) ? prevEntry
                                                                    : (in.indices < byIdCount ? byId_[in.indices] : nullptr);
                if (!i) break;
                const StoredGeometry* indices = i->geometry.get();
                if (indices->indices.empty()) break;
                if (uint64_t(in.firstIndex) + in.indexCount > indices->indices.size()) break;
                if (indices->maximumIndex >= vertexCount &&
                    std::any_of(indices->indices.begin() + in.firstIndex, indices->indices.begin() + in.firstIndex + in.indexCount,
                                [&](uint16_t index) { return index >= vertexCount; }))
                    break;
                prevIndexId = in.indices;
                prevEntry = i;
                entries[scan] = i;
                indexGeoms[scan] = indices;
            }
            if (!scan) break;
            const size_t verified = guardedVerifyBatchIndices(base, vRes, verticesPtr, table, validity,
                                                              inputs + totalDone, indexGeoms.data(), scan, boundIBs.data());
            if (!verified) break;
            if (!vertexPinned) {
                if (v->pinEpoch != pinEpoch_) { pins_.push_back(vertices); v->pinEpoch = pinEpoch_; }
                v->used = ++clock_;
                vertexPinned = true;
            }
            const uint64_t stamp = clock_;
            Entry* prevPinned = nullptr;
            for (size_t k = 0; k < verified; ++k) {
                Entry* i = entries[k];
                if (i != prevPinned) {
                    if (i->pinEpoch != pinEpoch_) { pins_.push_back(i->geometry); i->pinEpoch = pinEpoch_; }
                    i->used = stamp;
                    prevPinned = i;
                }
                const auto& in = inputs[totalDone + k];
                outputs[totalDone + k] = {verticesPtr, indexGeoms[k], in.firstIndex, in.indexCount, pinEpoch_, boundIBs[k]};
            }
            stats_.matchedDraws += verified;
            totalDone += verified;
            if (verified < remaining) break;
        }
        return totalDone;
    } catch (...) { return 0; }
}
NativeLayerResult storedGeometryDrawFast(StoredGeometryCache& cache, uint8_t* base, uint32_t vertexId, uint32_t indexId,
                                         uint32_t firstIndex, uint32_t indexCount, uint32_t boundIndexBuffer,
                                         StoredDraw& output) noexcept {
    const int result = cache.drawFast(base, vertexId, indexId, firstIndex, indexCount, boundIndexBuffer, output);
    return result == 0 ? NativeLayerResult::ok : result == 1 ? NativeLayerResult::empty : NativeLayerResult::fallback;
}
__attribute__((hot)) NativeLayerResult resolveStoredDrawFast(const StoredDrawRequest& request, StoredGeometryCache& cache, uint8_t* base,
                                        uint32_t returnAddress, uint32_t primitive, uint32_t baseVertex, uint32_t first,
                                        uint32_t count, uint32_t boundVertexId, uint32_t boundIndexBuffer,
                                        StoredDraw& output) noexcept {
    if (boundVertexId != request.vertices || !request.matches(returnAddress, primitive, baseVertex, first, count))
        return NativeLayerResult::empty;
    const auto result = storedGeometryDrawFast(cache, base, request.vertices, request.indices, first, count,
                                               boundIndexBuffer, output);
    if (result == NativeLayerResult::ok && request.caller == 0x8225E2E0 && count != output.indices->indices.size()) {
        output = {};
        return NativeLayerResult::empty;
    }
    return result;
}
#endif
// NATIVE_LAYER_END
StoredGeometryCache& storedGeometryCache() { static StoredGeometryCache cache; return cache; }
void printStoredGeometryCounters() {
    const auto s = storedGeometryCache().stats();
    std::fprintf(stderr, "[StoredGeometry] started=%llu published=%llu rejectedUploads=%llu evicted=%llu cachedResources=%zu cachedBytes=%zu matchedDraws=%llu missingDraws=%llu invalidDraws=%llu\n",
        s.started, s.published, s.rejectedUploads, s.evicted, s.cachedResources, s.cachedBytes,
        s.matchedDraws, s.missingDraws, s.invalidDraws);
    printEngineTransformCounters();
}
}
