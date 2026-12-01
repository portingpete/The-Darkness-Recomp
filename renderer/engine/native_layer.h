#pragma once
// Native graphics layer v1 (private). Lean stored-draw capture: one SEH guard per
// stage, direct big-endian guest loads, no 4 KiB constant-bank copy, no redundant
// re-reads of engine-thread-owned device state. Every unusual case (fault, reject,
// diagnostic log, palette fallback, streaming race) returns to the original path.
#include "world_mesh.h"
#include "stored_geometry.h"
#include "engine_vertex_program.h"
#include <windows.h>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace DarkRecomp::Native {
// DARK_NATIVE_LAYER: 0 = original capture, 1 = native layer (default), 2 = check
// (run both, compare every field, queue the original result).
enum class NativeLayerMode : unsigned { off = 0, on = 1, check = 2 };
NativeLayerMode nativeLayerMode() noexcept;

// The queue mutex protects both sampling and validation. Retain generations
// when images are selected, before a budget wait can release that mutex.
// This includes a currently unresolved ID: a later upload must end the repeat.
struct SampledTextureGenerations {
    std::array<uint32_t,16> generations{};
    uint16_t mask=0;
    void sample(unsigned slot,uint32_t generation) noexcept {
        generations[slot]=generation;mask|=uint16_t(1u<<slot);
    }
    bool current(const std::array<uint16_t,16>& ids,const std::array<uint32_t,65536>& latest) const noexcept {
        for(uint32_t slots=mask;slots;slots&=slots-1) {
            const unsigned slot=std::countr_zero(slots);
            if(generations[slot]!=latest[ids[slot]])return false;
        }
        return true;
    }
};

// Guest memory helpers. Valid when the original guarded copy would be: nonzero
// address and address + size within the 32-bit guest space.
inline bool nativeGuestRange(uint64_t address, uint64_t size) noexcept {
    return address && address < 0x100000000ull && size <= 0x100000000ull - address;
}
inline uint32_t nativeGuest32(const uint8_t* base, uint32_t address) noexcept {
    uint32_t value; std::memcpy(&value, base + address, 4); return _byteswap_ulong(value);
}
inline uint16_t nativeGuest16(const uint8_t* base, uint32_t address) noexcept {
    uint16_t value; std::memcpy(&value, base + address, 2); return _byteswap_ushort(value);
}

enum class NativeLayerResult : uint8_t { ok, empty, fallback };
// Stored geometry with direct guarded validation under one cache lock.
NativeLayerResult storedGeometryDrawFast(StoredGeometryCache&, uint8_t* base, uint32_t vertexId, uint32_t indexId,
                                         uint32_t firstIndex, uint32_t indexCount, uint32_t boundIndexBuffer,
                                         StoredDraw& output) noexcept;
NativeLayerResult resolveStoredDrawFast(const StoredDrawRequest&, StoredGeometryCache&, uint8_t* base, uint32_t returnAddress,
                                        uint32_t primitive, uint32_t baseVertex, uint32_t first, uint32_t count,
                                        uint32_t boundVertexId, uint32_t boundIndexBuffer, StoredDraw& output) noexcept;
// Current completed vertex-program binding, checked with direct loads and without
// copying the bank. ok fills output; empty means the original capture would fail.
NativeLayerResult currentEngineVertexBindingFast(uint8_t* base, EngineVertexBindingState& output) noexcept;
// Fast snapshot. Constants are read from the live device bank (device+1920) through
// the original preparation recipe. On fallback the geometry is left untouched.
std::shared_ptr<WorldDraw> captureWorldDrawFast(uint8_t* base, const EngineVertexBindingState& binding,
                                                StoredDraw& geometry) noexcept;
// Field-by-field (bitwise for floats) comparison for the check mode.
// stateOnly leaves out the geometry and the images attached when a draw is queued.
bool sameCapturedWorldDraw(const WorldDraw& a, const WorldDraw& b, const char*& field, bool stateOnly = false, bool ignoreTextureObjects = false) noexcept;
// Queue an already captured draw through the unchanged budget/queue code.
void previewQueueCapturedWorld(uint8_t* base, std::shared_ptr<WorldDraw> draw);
// The complete stored-draw observation: native layer with exact fallback.
void nativeLayerObserveStoredDraw(uint8_t* base, const StoredDrawRequest& request, uint32_t returnAddress,
                                  uint32_t primitive, uint32_t baseVertex, uint32_t first, uint32_t count,
                                  uint32_t boundVertexId, uint32_t boundIndexBuffer) noexcept;
// Screen-space depth fog (screen_fog.h): true when the fog draw about to be
// issued belongs to the held run, so neither it nor the original indexed draw
// needs to be observed.
bool screenFogAbsorb(uint8_t* base, uint32_t vertices, uint32_t indices, uint32_t first, uint32_t count) noexcept;
// The game queues most fog draws as records of many elements that share one
// set of attributes and one transform (82299EA0 called from 825A2E18, one
// 8225E2F0 per element). Once the indexed draw of one element has been
// absorbed, the device state and the fog mapping that decision compared are
// those of every later element of the record: preparing another element only
// rebinds geometry. Such an element is therefore decided before the game
// prepares it, by its geometry alone (screen_fog.h: late twins are executed).
// screenFogEmitterBegin: nonzero when the caller executes the record's
// elements itself; elements and count describe them. For each element with a
// vertex resource the caller asks screenFogEmitterSkip (true: do not execute
// it), executes it through 8225E2F0 otherwise and then calls
// screenFogEmitterExecuted. The indexed draw reports its own decision in
// between (screenFogEmitterObserved).
struct ScreenFogQueuedElement;
bool screenFogEmitterBegin(uint8_t* base, uint32_t record, const ScreenFogQueuedElement*& elements, size_t& count) noexcept;
bool screenFogEmitterSkip(const ScreenFogQueuedElement& element) noexcept;
void screenFogEmitterObserved(bool absorbed) noexcept;
void screenFogEmitterExecuted() noexcept;
void screenFogEmitterEnd() noexcept; // After the record's last element.
struct FastRepeatCheckState {
    bool active = false;
    uint32_t expectedBoundIB = 0;
    uint32_t device = 0;
    const StoredGeometry* vertices = nullptr;
    const StoredGeometry* indices = nullptr;
    uint32_t firstIndex = 0;
    uint32_t indexCount = 0;
};
size_t screenFogEmitterTryRepeatBatch(uint8_t* base, const ScreenFogQueuedElement* elements, size_t remaining,
                                      FastRepeatCheckState& checkState) noexcept;
void screenFogEmitterVerifyRepeatCheck(uint8_t* base, const FastRepeatCheckState& checkState) noexcept;
// How often this thread has run the game's vertex program preparation
// (82248C80), which rewrites the retained vertex binding and its constants.
uint64_t engineVertexProgramPrepares() noexcept;
void printNativeLayerCounters();
// v1b: retained vertex binding after 82248C80 with direct loads (exact fallback), the immediate
// world path through the fast binding/snapshot, and check-mode reporting for both.
void retainCompletedVertexBindingLayer(uint8_t* base, uint32_t stack) noexcept;
bool nativeLayerObserveImmediate(uint8_t* base, uint32_t device, StoredDraw& geometry) noexcept;
void nativeLayerReportCheck(const char* kind, bool same) noexcept;
// v2: dry-run Xbox packet payload emitters for the draw paths (render_trace.cpp).
void printNativeEmitterCounters();
}
