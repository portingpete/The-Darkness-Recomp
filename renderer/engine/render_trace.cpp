#include "render_trace.h"
#if DARK_RUST_RESOURCE_WAIT
#include "resource_wait_backoff.h"
#include "runtime/native/native_timed_wait.h"
#endif
#include "runtime/native/stall_profiler.h"
#include "runtime/native/graphics_settings.h"
#include "runtime/native/draw_distance.h"
#if defined(_WIN32)
#include "app/windows/stall_watch.h"
#endif
#include "engine_performance.h"
#include "prompt_origin.h"
#include "simple_mesh.h"
#include "texture_upload.h"
#include "stored_geometry.h"
#include "decoded_geometry.h"
#include "engine_texture_constants.h"
#include "engine_vertex_descriptor.h"
#include "engine_vertex_program.h"
#include "world_mesh.h"
#if defined(_WIN32)
#include "native_layer.h"
#include "screen_fog.h"
#endif
#include "runtime/native/runtime.h"
#include "runtime/native/audio_refill_trace.h"
#include "ppc_recomp_shared.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <limits>
#include <mutex>
#include <optional>
#include <sstream>
#include <unordered_set>
#include <utility>
#include <vector>
#if defined(__APPLE__)
#include "guest_read_macos.h"
namespace RenderWitness = DarkRecomp::Native::RenderFrameWitness;
#define SIMDE_ENABLE_NATIVE_ALIASES
#include <x86/sse.h>
#include "platform/macos/floating_point.h"
#undef _mm_getcsr
#undef _mm_setcsr
#define _mm_getcsr DarkMacGetMxcsr
#define _mm_setcsr DarkMacSetMxcsr
#else
#include <xmmintrin.h>
#endif

// Bounded read-only input diagnostics for the original axis conversion path.
extern "C" PPC_FUNC(__imp__sub_82793C48);

namespace {
constexpr uint32_t renderContext = 0x82A69B00;
std::atomic<bool> enabled{false};
std::atomic<bool> ownedEnabled{false};
std::atomic<unsigned> requestedInspection{0};
std::mutex traceMutex;
std::filesystem::path traceDirectory;
uint64_t captureGeneration=0;
std::ofstream traceLog;
uint64_t sequence = 0, writtenBytes = 0, epoch = 0;
uint64_t generalBytes = 0, geometryBytes = 0, textureConstantBytes = 0;
thread_local uint32_t preparingTexture = 0;
thread_local uint32_t preparingTextureFaces = 1;
thread_local DarkRecomp::Native::TextureUpload* preparingImage = nullptr;
constexpr uint64_t maxBytes = 16 * 1024 * 1024;
thread_local DarkRecomp::Native::StoredUpload* preparingGeometry = nullptr;
using StoredRequest = DarkRecomp::Native::StoredDrawRequest;
thread_local const StoredRequest* drawingGeometry = nullptr;
thread_local DarkRecomp::Native::DecodedDrawRequest* drawingDecodedGeometry = nullptr;
thread_local uint8_t* clearingBase = nullptr;
struct PromptManagerExecution { uint8_t* base; uint32_t manager; uint64_t generation; };
thread_local PromptManagerExecution* executingPromptManager = nullptr;

template<class T> struct ScopedPointer {
    T*& slot; T* previous;
    ScopedPointer(T*& slot, T* current) : slot(slot), previous(slot) { slot = current; }
    ~ScopedPointer() { slot = previous; }
};

// Guarded host copies reject a racing decommit. No engine memory or register
// is modified, and failed copies are never published to the renderer.
bool copyGuest(uint8_t* base, uint32_t address, void* out, size_t size) {
    if (!address || uint64_t(address) + size > 0x100000000ull) return false;
    return DarkRecomp::Native::copyRenderMemory(base,address,out,size);
}
uint32_t word(uint8_t* base, uint32_t address) {
    uint32_t result = 0;
    return copyGuest(base, address, &result, 4) ? _byteswap_ulong(result) : 0;
}
thread_local uint32_t olderSelectedIndex = 0;
thread_local uint32_t olderSelectedContainer = 0;
thread_local bool olderSelectedValid = false;
void notePromptResult(uint8_t* base, uint32_t container, uint32_t actualIndex, uint32_t image, const char* which) {
    if (!image) return;
    char name[64]{};
    uint8_t origin = DarkRecomp::Prompts::resolveXtc2Origin(base, container, actualIndex, name);
    const char* layout = "XTC2";
    if (!origin && !name[0]) {
        origin = DarkRecomp::Prompts::resolveXtcOrigin(base, container, actualIndex);
        layout = "XTC";
    }
    // Unknown observations commit too (inside the fetch scope): they
    // invalidate stale origins. Upload notes go directly to the sticky
    // collector independently of TLS scope. Bounded logs only.
    DarkRecomp::Native::previewCommitPromptOrigin(image, origin);
    if (preparingImage) preparingImage->notePromptOrigin(origin);
    DarkRecomp::Native::countPromptOriginAttempt(origin != 0);
    if (origin) {
        static std::atomic<unsigned> logs{0};
        if (logs++ < 8)
            std::fprintf(stderr, "[PromptOrigin] %s container=%08X index=%u image=%08X name=%s origin=%u\n",
                which, container, actualIndex, image, name[0] ? name : "?",
                unsigned(origin));
    } else {
        static std::atomic<unsigned> rejectLogs{0};
        if (rejectLogs++ < 6)
            std::fprintf(stderr, "[PromptOriginReject] %s/%s container=%08X index=%u image=%08X name=%s\n",
                which, layout, container, actualIndex, image, name[0] ? name : "(unresolved)");
    }
}
// A small, separate budget retains ordered engine calls at world startup even
// when intro-video snapshots have exhausted the general trace budget.
void captureWorldBoundary(uint32_t function,PPCContext& ctx,uint8_t* base) noexcept {
    if (!enabled.load(std::memory_order_relaxed)) return;
    struct RestoreFloatingPoint {unsigned mode=_mm_getcsr();~RestoreFloatingPoint(){_mm_setcsr(mode);}} restore;
    try {
        std::lock_guard lock(traceMutex);
        static bool world=false;
        static bool level=false;
        static unsigned frames=0,events=0;
        static unsigned inspection=0;
        static size_t bytes=0;
        static const bool effectProbe=std::getenv("DARK_EFFECT_PROBE")!=nullptr;
        static bool effectCapture=false,effectSeen=false;
        static std::unordered_set<std::string> levelDraws;
        const auto requested=requestedInspection.load(std::memory_order_relaxed);
        if(requested!=inspection && !effectCapture) {
            inspection=requested;frames=events=0;bytes=0;levelDraws.clear();
        }
        if (function==0x82868FE8 && uint32_t(ctx.lr)==0x8225E3B8) world=true;
        std::array<char,96> programName{};
        const auto programAddress=word(base,renderContext+16896);
        if (world && function==0x82868FE8 && (!level || frames<3 || (effectProbe && !effectSeen))) {
            copyGuest(base,word(base,programAddress+4),programName.data(),programName.size()-1);
            if(effectProbe && !effectSeen && std::string_view(programName.data())=="XREngine_RadialBlurInvert") {
                // The ordinary frame budget may end before postprocessing.
                // Restart it once at the effect, retaining its following
                // draw/clear/resolve/present chain with the same hard limits.
                effectCapture=effectSeen=true;frames=events=0;bytes=0;levelDraws.clear();
            }
            if (!inspection && !level && std::string_view(programName.data()).starts_with("XRShader_FP20_LFM")) {
                level=true;frames=events=0;bytes=0;
            }
            // Keep complete resolve/present boundaries while bounding the
            // thousands of repeated mesh draws in each level frame.
            const auto key=std::string(programName.data())+":"+std::to_string(word(base,programAddress+16)>>8);
            if (level && !inspection && !effectCapture && !levelDraws.insert(key).second) return;
        }
        if (!world || frames>=3 || events>=512 || bytes>=2*1024*1024) return;
        std::ostringstream line;
        line<<"{\"event\":"<<++events<<",\"frame\":"<<frames<<",\"function\":"<<function<<",\"lr\":"<<uint32_t(ctx.lr)
            <<",\"r\":["<<ctx.r3.u32<<','<<ctx.r4.u32<<','<<ctx.r5.u32<<','<<ctx.r6.u32<<','<<ctx.r7.u32<<','<<ctx.r8.u32<<','<<ctx.r9.u32<<','<<ctx.r10.u32<<']';
        line<<",\"ms\":"<<(GetTickCount64()-epoch)<<",\"thread\":"<<GetCurrentThreadId()<<",\"stack_lr\":[";
        auto stack=ctx.r1.u32;
        for(unsigned n=0;n<16;++n) {
            const auto caller=word(base,stack);
            if(caller<=stack || uint64_t(caller)-stack>1024*1024)break;
            if(n)line<<',';line<<word(base,caller-8);stack=caller;
        }
        line<<']';
        auto memory=[&](const std::string& label,uint32_t address,size_t size,const uint8_t* owned=nullptr) {
            std::vector<uint8_t> data(size);
            if (owned) std::copy_n(owned,size,data.data());
            else if (!address || !copyGuest(base,address,data.data(),size)) return;
            line<<",\""<<label<<"\":{\"address\":"<<address<<",\"hex\":\"";
            constexpr char digits[]="0123456789abcdef";
            for (auto b:data) line<<digits[b>>4]<<digits[b&15];
            line<<"\"}";
        };
        const auto device=word(base,renderContext+15748);
        memory("attributes",renderContext+16896,160);memory("viewport",renderContext+17152,24);
        memory("targets",device+12432,20);
        memory("rasterizer_state",device+10568,4);
        for (unsigned i=0;i<5;++i)memory("surface"+std::to_string(i),word(base,device+12432+i*4),40);
        const auto program=word(base,renderContext+16896);
        memory("program",program,20);memory("program_name",word(base,program+4),96);
        if (program) memory("fragment_constants",word(base,program+12),(std::min)(word(base,program+16)&255u,16u)*16);
        else memory("fixed_constants",device+6016,64);
        const auto textureTable=word(base,renderContext+17964);
        for(unsigned slot=0;slot<16;++slot) {
            const auto id=word(base,renderContext+16904+slot*2)>>16;
            if (id && textureTable && uint64_t(textureTable)+(id+1ull)*4+4<=0x100000000ull) {
                const auto resource=word(base,textureTable+(id+1)*4);
                memory("texture_resource"+std::to_string(slot),resource,192);
                const auto pointer=word(base,resource+84);
                memory("texture_object"+std::to_string(slot),pointer?pointer:word(base,resource+8)?resource+12:0,64);
            }
        }
        line<<",\"stored_vertex_id\":"<<word(base,renderContext+16532);
        auto descriptor=word(base,renderContext+16512);
        if (!descriptor && !word(base,renderContext+12564)) descriptor=renderContext+12480;
        memory("vertex_descriptor",descriptor,68);
        if (descriptor) {
            const auto count=word(base,descriptor)>>16;
            if (count && count<=4096) {
                memory("positions",word(base,descriptor+4),count*12);
                memory("colors",word(base,descriptor+52),count*4);
                uint8_t components[8]{};copyGuest(base,descriptor+40,components,8);
                for(unsigned slot=0;slot<8;++slot)if(components[slot] && components[slot]<=4)
                    memory("uv"+std::to_string(slot),word(base,descriptor+8+slot*4),count*components[slot]*4);
            }
        }
        if (function==0x82868FE8 && uint32_t(ctx.lr)==0x8225DD38 && ctx.r7.u32<=12288)
            memory("indices",ctx.r30.u32,ctx.r7.u32*2);
        if (function==0x82865FD0) {
            memory("destination",ctx.r6.u32,64);memory("resolve_rectangle",ctx.r5.u32,16);
            memory("resolve_offset",ctx.r7.u32,8);memory("resolve_clear",ctx.r10.u32,16);
        }
        if (function==0x828630D8) {memory("clear_rectangle",ctx.r5.u32,16);memory("clear_color",ctx.r6.u32,16);}
        if (function==0x82867620) {memory("frontbuffer",ctx.r4.u32,64);++frames;levelDraws.clear();}
        DarkRecomp::Native::EngineVertexBindingSnapshot binding;
        if (function==0x82868FE8 && DarkRecomp::Native::snapshotEngineVertexBindings(base,binding)) {
            const auto descriptor=DarkRecomp::Native::encodeEngineVertexDescriptor(binding.descriptor);
            memory("binding_descriptor",binding.descriptorAddress,80,descriptor.data());
            memory("binding_declaration",binding.key[0],96);
            // Original82250AD0 stores an allocator handle at declaration+0;
            // handle+16 (low two bits cleared) is the D3D declaration payload.
            const auto declarationHandle=word(base,binding.key[0]);
            memory("declaration_handle",declarationHandle,32);
            memory("native_declaration",word(base,declarationHandle+16)&~3u,256);
            memory("binding_constants",0,4096,binding.constantBytes.data());
        }
        line<<"}\n";const auto value=line.str();bytes+=value.size();
        const auto filename=effectCapture?std::string("effect-boundaries.jsonl"):inspection?"inspection-"+std::to_string(inspection)+"-boundaries.jsonl":
            std::string(level?"level-boundaries.jsonl":"world-boundaries.jsonl");
        std::ofstream file(traceDirectory/filename,std::ios::binary|std::ios::app);file<<value;
    } catch (...) {}
}
void chunk(std::ostream& metadata, uint8_t* base, const char* label, uint32_t address, uint32_t size,
           bool geometry = false, bool textureConstants = false, const uint8_t* owned = nullptr) {
    auto& categoryBytes = textureConstants ? textureConstantBytes : geometry ? geometryBytes : generalBytes;
    constexpr uint64_t textureBudget = 512 * 1024;
    const uint64_t categoryLimit = textureConstants ? textureBudget : geometry ? maxBytes / 2 : maxBytes / 2 - textureBudget;
    // Reserve half the trace for stored uploads/indices/actual draw calls;
    // earlier image and immediate draws must not consume their evidence.
    if (!address || !size || size > 1024 * 1024 || writtenBytes + size > maxBytes ||
        categoryBytes + size > categoryLimit) return;
    std::vector<uint8_t> bytes(size);
    if (owned) std::copy_n(owned, size, bytes.data());
    else if (!copyGuest(base, address, bytes.data(), bytes.size())) return;
    char filename[96];
    std::snprintf(filename, sizeof(filename), "%06llu-%s-%08X.bin", sequence, label, address);
    std::ofstream file(traceDirectory / filename, std::ios::binary);
    file.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    file.close();
    if (!file) { enabled = false; return; }
    writtenBytes += size;
    categoryBytes += size;
    metadata << ",\"" << label << "\":{\"address\":" << address << ",\"size\":" << size
             << ",\"file\":\"" << filename << "\"}";
}
void capture(uint32_t function, uint64_t call, PPCContext& ctx, uint8_t* base) noexcept {
    if (!enabled.load(std::memory_order_relaxed)) return;
    bool sampled = call <= 4 || !(call & (call - 1)) || preparingTexture == 0x3158;
    const bool draw = function == 0x8225DBC8 || function == 0x8225CDD8 || function == 0x8225DE78;
    if (!sampled && !draw) return;
    try {
        std::lock_guard lock(traceMutex);
        if (!enabled || writtenBytes >= maxBytes) return;
        // Repeated text draws can hide short video/material transitions from
        // power-of-two sampling. Keep a bounded sample of distinct draw state.
        static std::unordered_set<std::string> materials;
        uint8_t state[160];
        if (draw && materials.size() < 128 && copyGuest(base, renderContext + 16896, state, sizeof(state))) {
            std::string key(reinterpret_cast<const char*>(state), 40);
            key.append(reinterpret_cast<const char*>(state + 92), 4);
            key.append(reinterpret_cast<const char*>(state + 144), 2);
            key.append(reinterpret_cast<const char*>(&function), sizeof(function));
            sampled |= materials.insert(std::move(key)).second;
        }
        if (!sampled) return;
        ++sequence;
        std::ostringstream line;
        line << "{\"sequence\":" << sequence << ",\"function\":" << function << ",\"call\":" << call
             << ",\"ms\":" << (GetTickCount64() - epoch) << ",\"thread\":" << GetCurrentThreadId()
             << ",\"lr\":" << uint32_t(ctx.lr) << ",\"r3\":" << ctx.r3.u32 << ",\"r4\":" << ctx.r4.u32
             << ",\"r5\":" << ctx.r5.u32 << ",\"r6\":" << ctx.r6.u32
             << ",\"promptContext\":" << unsigned(DarkRecomp::Native::currentPromptRenderContext());
        chunk(line, base, "context", renderContext, 18000);
        const uint32_t program = word(base, renderContext + 16896);
        chunk(line, base, "program", program, 20);
        if (program) {
            chunk(line, base, "program_name", word(base, program + 4), 96);
            chunk(line, base, "program_constants", word(base, program + 12),
                  (std::min)(word(base, program + 16) & 255u, 16u) * 16);
        }
        const uint32_t matrixBase = word(base, renderContext + 8224);
        const uint32_t matrixIndex = word(base, renderContext + 8232);
        if (matrixBase && matrixIndex < 256 && uint64_t(matrixBase) + matrixIndex * 656ull + 80 <= 0x100000000ull)
            chunk(line, base, "modelview", matrixBase + matrixIndex * 656 + 16, 64);
        const uint32_t textureId = word(base, renderContext + 16904) >> 16;
        const uint32_t textureTable = word(base, renderContext + 17964);
        if (textureId && textureTable && uint64_t(textureTable) + (textureId + 1) * 4ull + 4 <= 0x100000000ull) {
            const uint32_t texture = word(base, textureTable + (textureId + 1) * 4);
            chunk(line, base, "texture0", texture, 192);
            line << ",\"texture_id\":" << textureId;
        }
        uint32_t descriptor = word(base, renderContext + 16512);
        const uint32_t storedId = function == 0x8225E2F0 ? ctx.r3.u32 : word(base, renderContext + 12564);
        if (!descriptor && !storedId) descriptor = renderContext + 12480;
        if (function == 0x8225CDD8) descriptor = ctx.r3.u32;
        if (descriptor) {
            chunk(line, base, "vertices", descriptor, 68);
            const uint32_t count = word(base, descriptor) >> 16;
            const uint32_t samples = (std::min)(count, 8u);
            chunk(line, base, "positions", word(base, descriptor + 4), samples * 12);
            chunk(line, base, "colors", word(base, descriptor + 52), samples * 4);
            uint8_t components = 0;
            if (copyGuest(base, descriptor + 40, &components, 1) && components <= 4)
                chunk(line, base, "texcoord0", word(base, descriptor + 8), samples * components * 4);
        }
        if (storedId) {
            line << ",\"stored_vb_id\":" << storedId;
            const uint32_t table = word(base, renderContext + 16636);
            if (table && storedId < 65536 && uint64_t(table) + (storedId + 1) * 4ull + 4 <= 0x100000000ull)
                chunk(line, base, "stored_vertex_resource", word(base, table + (storedId + 1) * 4), 108);
        }
        if (function == 0x8225E2F0) {
            line << ",\"stored_ib_id\":" << ctx.r4.u32;
            const uint32_t table = word(base, renderContext + 16636);
            if (table && ctx.r4.u32 < 65536 && uint64_t(table) + (ctx.r4.u32 + 1) * 4ull + 4 <= 0x100000000ull)
                chunk(line, base, "stored_index_resource", word(base, table + (ctx.r4.u32 + 1) * 4), 108);
        }
        if (function == 0x8225DBC8 && ctx.r4.u32 < 65535)
            chunk(line, base, "indices", ctx.r3.u32, (std::min)(ctx.r4.u32, 128u) * 6);
        if (function == 0x82241A68 || function == 0x82241940)
            chunk(line, base, "display", ctx.r3.u32, 4768);
        if (function == 0x82247FE8) chunk(line, base, "attributes", ctx.r3.u32, 160);
        if (function == 0x82257450) {
            chunk(line, base, "texture_prepare", ctx.r3.u32, 192);
            chunk(line, base, "container", ctx.r4.u32, 80);
            chunk(line, base, "container_vtable", word(base, ctx.r4.u32), 160);
            if (ctx.lr == 0x82255C8C) chunk(line, base, "image_info", ctx.r1.u32 + 240, 48);
        }
        if (function == 0x827A42D8 || function == 0x827A4530 || function == 0x8279B6B0) {
            line << ",\"preparing_texture\":" << preparingTexture;
            chunk(line, base, "image", ctx.r3.u32, 64);
            chunk(line, base, "image_vtable", word(base, ctx.r3.u32), 128);
            if (preparingTexture == 0x3158) {
                const uint32_t bytes = word(base, ctx.r3.u32 + 12);
                chunk(line, base, "pixels", word(base, ctx.r3.u32 + 8), bytes);
            }
        }
        line << "}\n";
        traceLog << line.str();
        traceLog.flush();
        if (!traceLog) enabled = false;
    } catch (...) {
        enabled = false;
        std::fputs("[RenderTrace] Capture disabled after host I/O failure; original AOT calls continue.\n", stderr);
    }
}

void captureVideo(uint32_t function, uint64_t call, uint8_t* base, uint32_t container, uint32_t localId,
                  uint32_t request, uint32_t caller) noexcept {
    if (!enabled.load(std::memory_order_relaxed) || (call > 4 && (call & (call - 1)))) return;
    try {
        std::lock_guard lock(traceMutex);
        if (!enabled || writtenBytes >= maxBytes) return;
        ++sequence;
        std::ostringstream line;
        line << "{\"sequence\":" << sequence << ",\"function\":" << function
             << ",\"call\":" << call << ",\"ms\":" << (GetTickCount64() - epoch)
             << ",\"lr\":" << caller << ",\"container_local_id\":" << localId;
        chunk(line, base, "context", renderContext, 18000);
        chunk(line, base, "video_container", container, 64);
        chunk(line, base, "video_request", request, 28);
        const uint32_t image = word(base, word(base, request));
        chunk(line, base, "video_destination", image, 48);
        // Bounded prefixes are raw evidence, not complete decoded frames.
        chunk(line, base, "video_destination_prefix", word(base, image + 8),
              (std::min)(word(base, image + 12), 128u * 1024));
        const uint32_t array = word(base, container + 56);
        if (array && localId / 3 < word(base, array + 4)) {
            const uint32_t table = word(base, array + 24);
            if (table && uint64_t(table) + (localId / 3) * 4ull + 4 <= 0x100000000ull) {
                const uint32_t video = word(base, table + (localId / 3) * 4);
                chunk(line, base, "video", video, 136);
                const uint32_t decoder = word(base, video + 96);
                chunk(line, base, "video_decoder", decoder, 232);
                const uint32_t codec = word(base, decoder + 120);
                chunk(line, base, "video_codec", codec, 96);
                chunk(line, base, "video_codec_vtable", word(base, codec), 96);
                const uint32_t frame = word(base, video + 80);
                if (frame && uint64_t(frame) + 108 <= 0x100000000ull) {
                    chunk(line, base, "video_frame", frame, 108);
                    chunk(line, base, "video_y_prefix", word(base, frame + 20),
                          (std::min)(word(base, frame + 24), 128u * 1024));
                    chunk(line, base, "video_uv_prefix", word(base, frame + 68),
                          (std::min)(word(base, frame + 72), 128u * 1024));
                }
            }
        }
        line << "}\n";
        traceLog << line.str(); traceLog.flush();
        if (!traceLog) enabled = false;
    } catch (...) {
        enabled = false;
        std::fputs("[RenderTrace] Video capture disabled after host I/O failure.\n", stderr);
    }
}

void captureImage(uint32_t function, uint8_t* base, uint32_t image, uint32_t mip) noexcept {
    if (!enabled || !image || !preparingTexture || mip) return;
    try {
        std::lock_guard lock(traceMutex);
        static std::unordered_set<uint32_t> captured;
        static uint64_t pixelBytes = 0;
        if (!enabled || writtenBytes >= maxBytes || captured.size() >= 192 ||
            !captured.insert(preparingTexture).second) return;
        ++sequence;
        std::ostringstream line;
        line << "{\"sequence\":" << sequence << ",\"function\":" << function
             << ",\"ms\":" << (GetTickCount64() - epoch) << ",\"preparing_texture\":" << preparingTexture
             << ",\"input_mip\":" << mip << ",\"resource_capture\":true";
        chunk(line, base, "image", image, 48);
        const uint32_t size = word(base, image + 12);
        if (size && size <= 1024 * 1024 && pixelBytes + size <= 6 * 1024 * 1024) {
            chunk(line, base, "pixels", word(base, image + 8), size);
            pixelBytes += size;
        }
        line << "}\n";
        traceLog << line.str(); traceLog.flush();
        if (!traceLog) enabled = false;
    } catch (...) {
        enabled = false;
        std::fputs("[RenderTrace] Image capture disabled after host I/O failure.\n", stderr);
    }
}

// Original engine conversion 82762328, called by stored-resource preparation
// at 82252C84. The 448-byte CPU descriptor is not the 68-byte immediate layout.
// Capture both sides of the original conversion without another engine call.
void captureStoredUpload(uint64_t call, const std::array<uint32_t, 8>& args,
                         uint8_t* base, bool after) noexcept {
    if (!enabled.load(std::memory_order_relaxed) || (call > 32 && (call & (call - 1)))) return;
    try {
        std::lock_guard lock(traceMutex);
        static uint64_t storedBytes = 0;
        if (!enabled || writtenBytes >= maxBytes || storedBytes >= 4 * 1024 * 1024) return;
        const uint64_t before = writtenBytes;
        ++sequence;
        std::ostringstream line;
        line << "{\"sequence\":" << sequence << ",\"function\":" << 0x82762328u
             << ",\"call\":" << call << ",\"ms\":" << (GetTickCount64() - epoch)
             << ",\"lr\":" << args[7] << ",\"phase\":\"" << (after ? "after" : "before")
             << "\",\"stored_upload\":true,\"resource_address\":" << args[6]
             << ",\"conversion_mask\":" << args[4] << ",\"r8_at_entry\":" << args[5];
        chunk(line, base, "stored_resource", args[6], 108, true);
        chunk(line, base, "stored_descriptor", args[0], 448, true);
        chunk(line, base, "converted_formats", args[2], 16, true);
        chunk(line, base, "conversion_constants", args[3], 160, true);
        uint8_t descriptor[448], formats[16], sizes[27];
        if (copyGuest(base, args[0], descriptor, sizeof(descriptor)) &&
            copyGuest(base, args[2], formats, sizeof(formats)) &&
            copyGuest(base, 0x82A3D31C, sizes, sizeof(sizes))) {
            uint32_t stride = 0;
            bool validFormats = true;
            for (uint8_t format : formats) {
                if (format >= sizeof(sizes)) { validFormats = false; break; }
                stride += sizes[format];
            }
            const uint32_t count = word(base, args[0] + 424);
            line << ",\"vertex_count\":" << count << ",\"converted_stride\":" << stride;
            if (after && validFormats && stride && stride <= 256 && count && count <= 16384 &&
                uint64_t(count) * stride <= 512 * 1024 && storedBytes + writtenBytes - before + uint64_t(count) * stride <= 4 * 1024 * 1024)
                chunk(line, base, "converted_vertices", args[1], count * stride, true);
            if (!after) for (unsigned slot = 0; slot < 16; ++slot) {
                const uint8_t format = descriptor[392 + slot];
                if (!format || format >= sizeof(sizes)) continue;
                const std::string label = "source_stream_" + std::to_string(slot);
                chunk(line, base, label.c_str(), word(base, args[0] + slot * 4),
                      (std::min)(count, 8u) * sizes[format], true);
            }
        }
        storedBytes += writtenBytes - before;
        line << "}\n";
        traceLog << line.str(); traceLog.flush();
        if (!traceLog) enabled = false;
    } catch (...) {
        enabled = false;
        std::fputs("[RenderTrace] Stored geometry capture disabled after host I/O failure.\n", stderr);
    }
}

void captureStoredIndices(uint64_t call, uint8_t* base, uint32_t resource, uint32_t destination,
                          uint32_t capacity, uint32_t produced, uint32_t caller) noexcept {
    if (!enabled || (call > 32 && (call & (call - 1)))) return;
    try {
        std::lock_guard lock(traceMutex);
        static uint64_t bytes = 0;
        if (!enabled || bytes >= 2 * 1024 * 1024) return;
        const auto before = writtenBytes;
        ++sequence;
        std::ostringstream line;
        line << "{\"sequence\":" << sequence << ",\"stored_indices\":true,\"call\":" << call
             << ",\"ms\":" << (GetTickCount64() - epoch) << ",\"lr\":" << caller
             << ",\"resource_address\":" << resource << ",\"capacity\":" << capacity
             << ",\"produced\":" << produced;
        chunk(line, base, "stored_resource", resource, 108, true);
        if (produced && produced == capacity && produced <= 65535 * 3 && produced % 3 == 0 &&
            bytes + writtenBytes - before + uint64_t(produced) * 2 <= 2 * 1024 * 1024)
            chunk(line, base, "converted_indices", destination, produced * 2, true);
        bytes += writtenBytes - before;
        line << "}\n"; traceLog << line.str(); traceLog.flush();
        if (!traceLog) enabled = false;
    } catch (...) { enabled = false; }
}

void captureVertexPreparation(bool conversion, uint64_t call, uint8_t* base, uint32_t descriptor,
                              const DarkRecomp::Native::EngineVertexDescriptor& expected,
                              DarkRecomp::Native::TransformComparison comparison, uint32_t count,
                              uint32_t source = 0, uint32_t device = 0,
                              uint32_t attributes = 0, uint32_t matrices = 0, uint32_t enabledCoordinates = 0) noexcept {
    if (!enabled) return;
    try {
        std::lock_guard lock(traceMutex);
        if (!enabled || writtenBytes >= maxBytes) return;
        bool sampled = call <= 4 || !(call & (call - 1));
        static std::unordered_set<std::string> states[2];
        auto& seen = states[unsigned(conversion)];
        const auto bytes = DarkRecomp::Native::encodeEngineVertexDescriptor(expected);
        if (count && seen.size() < 32)
            sampled |= seen.insert(std::string(reinterpret_cast<const char*>(bytes.data()), 24)).second;
        if (!sampled) return;
        ++sequence;
        std::ostringstream line;
        line << "{\"sequence\":" << sequence << (conversion ? ",\"conversion_constants\":true" : ",\"vertex_descriptor\":true")
             << ",\"call\":" << call << ",\"ms\":" << (GetTickCount64() - epoch)
             << ",\"lr\":" << (conversion ? 0x822490B8u : 0x82248E98u)
             << (conversion ? ",\"vector_count\":" : ",\"reserved_vectors\":") << count
             << ",\"enabled_coordinates\":" << enabledCoordinates << ",\"original_comparison\":\""
             << (comparison == DarkRecomp::Native::TransformComparison::equal ? "bit_exact" :
                 comparison == DarkRecomp::Native::TransformComparison::different ? "different" : "unavailable")
             << "\",\"native_descriptor\":[";
        for (size_t i = 0; i < bytes.size(); ++i) { if (i) line << ','; line << unsigned(bytes[i]); }
        line << ']';
        chunk(line, base, "vertex_descriptor_bytes", descriptor, 80, false, true);
        if (conversion && count) {
            chunk(line, base, "conversion_source", source, count * 16, false, true);
            chunk(line, base, "original_conversion_constants", device + 3136, count * 16, false, true);
        } else if (!conversion) {
            chunk(line, base, "descriptor_attributes", attributes, 96, false, true);
            chunk(line, base, "descriptor_matrix_pointers", matrices, 32, false, true);
            chunk(line, base, "mode_flags", 0x82A5CD88, 108, false, true);
            chunk(line, base, "mode_reservations", 0x82A5CDF4, 27, false, true);
        }
        line << "}\n"; traceLog << line.str(); traceLog.flush();
        if (!traceLog) enabled = false;
    } catch (...) { enabled = false; }
}

void captureTextureConstants(uint64_t call, uint8_t* base,
                             const DarkRecomp::Native::EngineTextureObservation& observation) noexcept {
    if (!enabled) return;
    try {
        std::lock_guard lock(traceMutex);
        if (!enabled || writtenBytes >= maxBytes) return;
        // Empty setup calls dominate the boot. Preserve bounded distinct
        // populated states as well as sparse empty-call samples.
        bool sampled = call <= 4 || !(call & (call - 1));
        static std::unordered_set<std::string> textureStates;
        if (observation.constants.vectorCount && textureStates.size() < 32) {
            std::string key(reinterpret_cast<const char*>(observation.input.modes.data()), 8);
            key += ':' + std::to_string(observation.input.componentMask) + ':' + std::to_string(observation.constants.vectorCount);
            for (const auto& stage : observation.constants.stages) key += stage.matrixColumns ? '1' : '0';
            key += observation.input.hasParameters ? '1' : '0';
            sampled |= textureStates.insert(std::move(key)).second;
        }
        if (!sampled) return;
        ++sequence;
        std::ostringstream line;
        line << "{\"sequence\":" << sequence << ",\"texture_constants\":true,\"call\":" << call
             << ",\"ms\":" << (GetTickCount64() - epoch) << ",\"lr\":" << 0x822490D4u
             << ",\"vector_count\":" << observation.constants.vectorCount
             << ",\"parameters_consumed\":" << observation.constants.parametersConsumed
             << ",\"preparation_enabled\":" << (observation.input.enabled ? "true" : "false")
             << ",\"has_parameters\":" << (observation.input.hasParameters ? "true" : "false")
             << ",\"component_mask\":" << observation.input.componentMask
             << ",\"original_comparison\":\""
             << (observation.comparison == DarkRecomp::Native::TransformComparison::equal ? "bit_exact" :
                 observation.comparison == DarkRecomp::Native::TransformComparison::different ? "different" : "unavailable")
             << "\",\"modes\":[";
        for (unsigned s = 0; s < 8; ++s) { if (s) line << ','; line << unsigned(observation.input.modes[s]); }
        line << ']';
        chunk(line, base, "texture_descriptor", observation.descriptorAddress, 80, false, true);
        if (observation.input.enabled) {
            chunk(line, base, "texture_attributes", observation.attributesAddress, 80, false, true);
            chunk(line, base, "texture_matrix_pointers", observation.matricesAddress, 32, false, true);
            for (unsigned s = 0; s < 8; ++s) if (observation.input.matrices[s]) {
                const auto label = "texture_matrix_" + std::to_string(s);
                chunk(line, base, label.c_str(), word(base, observation.matricesAddress + s * 4), 64, false, true);
            }
            if (observation.constants.parametersConsumed)
                chunk(line, base, "texture_parameters", word(base, observation.attributesAddress + 76),
                      observation.constants.parametersConsumed * 16, false, true);
        }
        if (observation.constants.vectorCount)
            chunk(line, base, "original_texture_constants", observation.deviceAddress + 2112, observation.constants.vectorCount * 16, false, true);
        line << "}\n"; traceLog << line.str(); traceLog.flush();
        if (!traceLog) enabled = false;
    } catch (...) { enabled = false; }
}

void captureStoredDraw(uint64_t call, uint8_t* base, const StoredRequest& request,
                       const DarkRecomp::Native::StoredDraw& owned) noexcept {
    if (!enabled || (call > 32 && (call & (call - 1)))) return;
    try {
        std::lock_guard lock(traceMutex);
        static uint64_t bytes = 0;
        if (!enabled || bytes >= 2 * 1024 * 1024) return;
        const auto before = writtenBytes;
        ++sequence;
        std::ostringstream line;
        line << "{\"sequence\":" << sequence << ",\"stored_draw\":true,\"call\":" << call
             << ",\"ms\":" << (GetTickCount64() - epoch) << ",\"lr\":" << request.caller
             << ",\"stored_vb_id\":" << request.vertices << ",\"stored_ib_id\":" << request.indices
             << ",\"first_index\":" << request.firstIndex << ",\"triangles\":" << request.triangles
             << ",\"owned_geometry_matched\":" << (owned ? "true" : "false")
             << ",\"promptContext\":" << unsigned(DarkRecomp::Native::currentPromptRenderContext());
        chunk(line, base, "context", renderContext, 18000, true);
        const uint32_t program = word(base, renderContext + 16896);
        chunk(line, base, "program", program, 20, true);
        if (program) chunk(line, base, "program_name", word(base, program + 4), 96, true);
        const uint32_t matrix = word(base, renderContext + 8224), index = word(base, renderContext + 8232);
        if (matrix && index < 256 && uint64_t(matrix) + index * 656ull + 80 <= 0x100000000ull)
            chunk(line, base, "modelview", matrix + index * 656 + 16, 64, true);
        // 82248C80 accesses the selected 656-byte payload through +644,
        // including optional texture matrices and the additional matrix pointer.
        if (matrix && index < 256 && uint64_t(matrix) + index * 656ull + 672 <= 0x100000000ull)
            chunk(line, base, "matrix_block", matrix + index * 656 + 16, 656, true);
        if (owned.transforms) {
            const auto& transform = *owned.transforms;
            line << ",\"native_transform_constants\":[" << std::setprecision(std::numeric_limits<float>::max_digits10);
            for (size_t r = 0; r < 8; ++r) {
                if (r) line << ',';
                line << '[';
                for (size_t c = 0; c < 4; ++c) { if (c) line << ','; line << transform.constants.vectors[r][c]; }
                line << ']';
            }
            line << "],\"original_transform_comparison\":\""
                 << (transform.originalComparison == DarkRecomp::Native::TransformComparison::equal ? "bit_exact" :
                     transform.originalComparison == DarkRecomp::Native::TransformComparison::different ? "different" : "unavailable") << '"';
            if (transform.deviceAddress && uint64_t(transform.deviceAddress) + 2048 <= 0x100000000ull)
            chunk(line, base, "original_transform_constants", transform.deviceAddress + 1920, 128, true);
        }
        line << ",\"bindings_captured\":" << (owned.vertexBindings ? "true" : "false");
        if (owned.vertexBindings) {
            const auto& binding = *owned.vertexBindings;
            const auto descriptor = DarkRecomp::Native::encodeEngineVertexDescriptor(binding.descriptor);
            chunk(line,base,"draw_vertex_descriptor",binding.descriptorAddress,80,true,false,descriptor.data());
            chunk(line,base,"draw_vertex_constants",binding.deviceAddress+1920,4096,true,false,binding.constantBytes.data());
        }
        if (owned) {
            line << ",\"vertex_count\":" << owned.vertices->vertexCount << ",\"stride\":" << owned.vertices->stride;
            chunk(line, base, "stored_vertex_resource", owned.vertices->address, 108, true);
            chunk(line, base, "stored_index_resource", owned.indices->address, 108, true);
            const uint32_t vertex = owned.indices->indices[owned.firstIndex];
            for (unsigned slot : {0u, 1u, 9u}) {
                std::array<float, 4> attribute;
                if (!DarkRecomp::Native::decodeStoredAttribute(*owned.vertices, vertex, slot, attribute)) continue;
                line << ",\"cpu_attribute_" << slot << "\":[" << std::setprecision(std::numeric_limits<float>::max_digits10);
                for (size_t i = 0; i < attribute.size(); ++i) { if (i) line << ','; line << attribute[i]; }
                line << ']';
            }
        }
        bytes += writtenBytes - before;
        line << "}\n"; traceLog << line.str(); traceLog.flush();
        if (!traceLog) enabled = false;
    } catch (...) { enabled = false; }
}
}

void DarkRecomp::Native::inspectNextEngineFrame() noexcept {
    if(enabled && requestedInspection.load(std::memory_order_relaxed)<16)++requestedInspection;
}
namespace {
struct OwnedWorldDump {
    unsigned inspection=0;
    uint64_t generation=0;
    size_t geometryBytes=0,imageBytes=0,metadataBytes=0,offset=0;
    std::unordered_set<const DarkRecomp::Native::StoredGeometry*> geometry;
    std::unordered_set<const DarkRecomp::ColorImage*> images;
    std::ofstream metadata,blobs;
    bool failed=false,truncated=false;
};
std::array<OwnedWorldDump,2>& ownedWorldDumps() {static std::array<OwnedWorldDump,2> dumps;return dumps;}
}
void DarkRecomp::Native::traceOwnedWorldDraw(const WorldDraw& draw,unsigned inspection,unsigned ordinal,bool effect) noexcept {
    // Two explicit host-frame inspections (8192 draws), or four effect probes
    // explicitly enabled by DARK_EFFECT_PROBE. Neither reads guest/GPU memory.
    if(!ownedEnabled.load(std::memory_order_relaxed) || !inspection || inspection>2)return;
    try {
        std::lock_guard lock(traceMutex);
        // Explicit effect probing gets a separate bounded budget, so a busy
        // world frame cannot consume it before the late composite is reached.
        auto& dump=ownedWorldDumps()[effect?1:0];
        if(dump.inspection!=inspection || dump.generation!=captureGeneration) {
            dump=OwnedWorldDump{};dump.inspection=inspection;dump.generation=captureGeneration;
            const auto stem=std::string(effect?"owned-effect-":"owned-inspection-")+std::to_string(inspection);
            dump.metadata.open(traceDirectory/(stem+".jsonl"),std::ios::binary|std::ios::trunc);
            dump.blobs.open(traceDirectory/(stem+".bin"),std::ios::binary|std::ios::trunc);
            dump.failed=!dump.metadata || !dump.blobs;
            std::fprintf(stderr,"[OwnedWorldDump] inspection=%u path=%s maxMiB=216 maxDraws=%u\n",
                inspection,(traceDirectory/(stem+".jsonl")).string().c_str(),effect?4u:8192u);
        }
        if(dump.failed)return;
        // Separate budgets preserve geometry evidence even when texture data
        // exceeds its allowance. Omitted resources are explicitly labelled.
        constexpr size_t geometryLimit=24*1024*1024,imageLimit=64*1024*1024,metadataLimit=128*1024*1024;
        auto truncate=[&](const char* reason) {
            if(!dump.truncated) {dump.metadata<<"{\"event\":\"truncated\",\"inspection\":"<<inspection
                <<",\"draw\":"<<ordinal<<",\"reason\":"<<std::quoted(reason)<<"}\n";dump.metadata.flush();dump.truncated=true;}
        };
        if(ordinal>=(effect?4u:8192u)){truncate("draw-limit");return;}
        if(dump.metadataBytes+65536>metadataLimit){truncate("metadata-budget");return;}
        std::ostringstream out;
        auto hex=[&](const void* source,size_t count) {
            constexpr char digits[]="0123456789abcdef";
            const auto* bytes=static_cast<const uint8_t*>(source);
            out<<'"';for(size_t i=0;i<count;++i)out<<digits[bytes[i]>>4]<<digits[bytes[i]&15];out<<'"';
        };
        auto numbers=[&](const auto& values) {
            out<<'[';bool first=true;for(auto value:values){if(!first)out<<',';first=false;out<<+value;}out<<']';
        };
        auto blob=[&](const void* source,size_t count) {
            out<<"{\"offset\":"<<dump.offset<<",\"bytes\":"<<count<<'}';
            if(count)dump.blobs.write(static_cast<const char*>(source),static_cast<std::streamsize>(count));
            dump.offset+=count;
        };
        auto geometry=[&](const std::shared_ptr<const StoredGeometry>& source) {
            if(!source){out<<"null";return;}
            out<<"{\"key\":"<<reinterpret_cast<uintptr_t>(source.get());
            if(dump.geometry.insert(source.get()).second) {
                out<<",\"address\":"<<source->address<<",\"id\":"<<source->id
                   <<",\"vertexCount\":"<<source->vertexCount<<",\"stride\":"<<source->stride
                   <<",\"conversionMask\":"<<source->conversionMask<<",\"maximumIndex\":"<<source->maximumIndex
                   <<",\"formats\":";numbers(source->formats);
                out<<",\"conversionConstantsBE\":";hex(source->conversionConstants.data(),source->conversionConstants.size());
                out<<",\"resourceBE\":";hex(source->resource.data(),source->resource.size());
                if(source->bytes()<=geometryLimit-dump.geometryBytes) {
                    out<<",\"verticesBE\":";blob(source->vertices.data(),source->vertices.size());
                    out<<",\"indicesLE16\":";blob(source->indices.data(),source->indices.size()*sizeof(uint16_t));
                    dump.geometryBytes+=source->bytes();
                } else out<<",\"omitted\":\"geometry-budget\"";
            }
            out<<'}';
        };
        out<<"{\"version\":1,\"scope\":"<<std::quoted(effect?"effect-series":"host-frame")<<",\"inspection\":"<<inspection<<",\"draw\":"<<ordinal
           <<",\"material\":"<<unsigned(draw.material)<<",\"program\":"<<std::quoted(draw.fragmentName)
           <<",\"fragmentFlags\":"<<draw.fragmentFlags<<",\"promptContext\":"<<unsigned(draw.promptContext)
           <<",\"attributesBE\":";
        hex(draw.attributes.data(),draw.attributes.size());
        out<<",\"viewport\":";numbers(draw.viewport);out<<",\"targets\":";numbers(draw.targets);
        out<<",\"surfaceBindings\":[";
        for(unsigned slot=0;slot<5;++slot) {
            if(slot)out<<',';
            const auto& binding=draw.surfaceBindings[slot];
            out<<"{\"layout\":"<<binding.layout<<",\"info\":"<<binding.info<<",\"completed\":"<<unsigned(binding.completed)
               <<",\"keyHex\":\""<<std::hex<<draw.surfaceKey(slot)<<std::dec<<"\"}";
        }
        out<<']';
        out<<",\"depthRangeLEFloat\":";hex(draw.depthRange.data(),sizeof(draw.depthRange));
        out<<",\"clipControl\":"<<draw.clipPlanes.control<<",\"clipMask\":"<<draw.clipPlanes.enabledMask();
        out<<",\"clipPlanesLEFloat\":";hex(draw.clipPlanes.planes.data(),sizeof(draw.clipPlanes.planes));
        out<<",\"constantsLEFloat\":";hex(draw.constants.vectors.data(),sizeof(draw.constants.vectors));
        out<<",\"referencesLE32\":";hex(draw.constants.references.data(),sizeof(draw.constants.references));
        out<<",\"fragmentConstantsLEFloat\":";hex(draw.fragmentConstants.data(),sizeof(draw.fragmentConstants));
        const auto& o=draw.options;
        out<<",\"options\":{\"weights\":"<<o.weights<<",\"positionConversion\":"<<unsigned(o.positionConversion)
           <<",\"normal\":"<<unsigned(o.normal)<<",\"tangents\":"<<unsigned(o.tangents)
           <<",\"normalizeNormal\":"<<unsigned(o.normalizeNormal)<<",\"vertexColor\":"<<unsigned(o.vertexColor)
           <<",\"modes\":";numbers(o.modes);out<<",\"coordinates\":";numbers(o.coordinates);
        out<<",\"conversions\":";numbers(o.conversions);out<<",\"matrices\":";numbers(o.matrices);out<<'}';
        out<<",\"firstIndex\":"<<draw.geometry.firstIndex<<",\"indexCount\":"<<draw.geometry.indexCount;
        out<<",\"vertices\":";geometry(draw.geometry.vertices);out<<",\"indices\":";geometry(draw.geometry.indices);
        out<<",\"textureMask\":"<<draw.textureMask<<",\"textureIds\":";numbers(draw.textureIds);
        out<<",\"textures\":[";
        for(unsigned slot=0;slot<16;++slot) {
            if(slot)out<<',';
            const auto& t=draw.textureObjects[slot];const auto& s=draw.samplers[slot];
            out<<"{\"object\":"<<t.object<<",\"storage\":"<<t.storage<<",\"width\":"<<t.width
               <<",\"height\":"<<t.height<<",\"format\":"<<t.format<<",\"exponent\":"<<t.exponent
               <<",\"faces\":"<<t.faces<<",\"mipLevels\":"<<t.mipLevels<<",\"firstMip\":"<<t.firstMip
               <<",\"sampler\":{\"valid\":"<<unsigned(s.valid)<<",\"minLinear\":"<<unsigned(s.minLinear)
               <<",\"magLinear\":"<<unsigned(s.magLinear)<<",\"mipLinear\":"<<unsigned(s.mipLinear)
               <<",\"baseOnly\":"<<unsigned(s.baseOnly)<<",\"lodValid\":"<<unsigned(s.lodValid)
               <<",\"address\":";numbers(s.address);
            out<<",\"anisotropy\":"<<unsigned(s.anisotropy)<<",\"minLevel\":"<<unsigned(s.minLevel)
               <<",\"maxLevel\":"<<unsigned(s.maxLevel)<<",\"border\":"<<unsigned(s.border)
               <<",\"biasLEFloat\":";hex(&s.bias,sizeof(s.bias));out<<"},\"image\":";
            const auto& image=draw.textures[slot];
            if(!image)out<<"null";
            else {
                out<<"{\"key\":"<<reinterpret_cast<uintptr_t>(image.get());
                if(dump.images.insert(image.get()).second) {
                    out<<",\"width\":"<<image->width<<",\"height\":"<<image->height<<",\"faces\":"<<image->faces
                       <<",\"sourceCodec\":"<<image->sourceCodec<<",\"promptOrigin\":"<<unsigned(image->promptOrigin)
                       <<",\"authoredMips\":"<<unsigned(image->authoredMips)<<",\"firstMip\":"<<image->firstMip;
                    const auto rgbaBytes=image->rgbaBytes();
                    const auto* rgba=image.get();
#if defined(_WIN32)
                    DarkRecomp::ColorImage decoded;
                    if(image->blocksOnly && rgbaBytes<=imageLimit-dump.imageBytes)
                        rgba=DarkRecomp::Native::expandWorldImage(*image,decoded)?&decoded:nullptr;
#endif
                    if(!rgba)out<<",\"omitted\":\"image-decode\"";
                    else if(rgbaBytes<=imageLimit-dump.imageBytes) {
                        out<<",\"levelsRGBA8\":[";blob(rgba->pixels.data(),rgba->pixels.size());
                        for(const auto& mip:rgba->mips){out<<',';blob(mip.data(),mip.size());}out<<']';
                        dump.imageBytes+=rgbaBytes;
                    } else out<<",\"omitted\":\"image-budget\"";
                }
                out<<'}';
            }
            out<<'}';
        }
        out<<"]}\n";
        const auto line=out.str();
        if(line.size()>metadataLimit-dump.metadataBytes){truncate("metadata-budget");return;}
        dump.metadata<<line;dump.metadataBytes+=line.size();
        dump.metadata.flush();dump.blobs.flush();
        if(!dump.metadata || !dump.blobs)dump.failed=true;
    } catch (...) {
        // Diagnostic failures must never affect draw acceptance or rendering.
    }
}
namespace {
struct HostFrameDump {
    unsigned inspection=0;
    uint64_t generation=0;
    size_t metadataBytes=0,gpuBytes=0;
    bool truncated=false;
    std::ofstream metadata,gpu;
};
HostFrameDump& hostFrameDump() {static HostFrameDump dump;return dump;}
template<class Values> void captureNumbers(std::ostream& out,const Values& values) {
    out<<'[';bool first=true;for(auto value:values){if(!first)out<<',';first=false;out<<+value;}out<<']';
}
void captureTargets(std::ostream& out,const DarkRecomp::Native::WorldSurfaceTargets& targets) {
    out<<",\"targets\":";captureNumbers(out,targets.targets);out<<",\"surfaceBindings\":[";
    for(unsigned slot=0;slot<5;++slot) {
        if(slot)out<<',';const auto& b=targets.surfaceBindings[slot];
        out<<"{\"layout\":"<<b.layout<<",\"info\":"<<b.info<<",\"completed\":"<<unsigned(b.completed)
           <<",\"keyHex\":\""<<std::hex<<targets.surfaceKey(slot)<<std::dec<<"\"}";
    }
    out<<']';
}
void captureTexture(std::ostream& out,const DarkRecomp::Native::WorldTexture& t) {
    out<<"{\"object\":"<<t.object<<",\"storage\":"<<t.storage<<",\"keyHex\":\""<<std::hex<<t.key()<<std::dec
       <<"\",\"width\":"<<t.width<<",\"height\":"<<t.height<<",\"format\":"<<t.format
       <<",\"faces\":"<<t.faces<<",\"mipLevels\":"<<t.mipLevels<<",\"firstMip\":"<<t.firstMip<<",\"exponent\":"<<t.exponent<<'}';
}
template<class Write> void hostRecord(unsigned inspection,Write write) noexcept {
    if(!ownedEnabled.load(std::memory_order_relaxed) || !inspection || inspection>2)return;
    try {
        std::lock_guard lock(traceMutex);
        auto& dump=hostFrameDump();
        if(dump.inspection!=inspection || dump.generation!=captureGeneration) {
            dump=HostFrameDump{};dump.inspection=inspection;dump.generation=captureGeneration;
            const auto stem="inspection-"+std::to_string(inspection);
            dump.metadata.open(traceDirectory/(stem+"-commands.jsonl"),std::ios::binary|std::ios::trunc);
            dump.gpu.open(traceDirectory/(stem+"-gpu.bin"),std::ios::binary|std::ios::trunc);
        }
        if(!dump.metadata || !dump.gpu)return;
        constexpr size_t metadataLimit=128*1024*1024;
        if(dump.metadataBytes+8192>metadataLimit) {
            if(!dump.truncated) {dump.metadata<<"{\"event\":\"truncated\",\"reason\":\"command-metadata-budget\"}\n";dump.metadata.flush();dump.truncated=true;}
            return;
        }
        std::ostringstream out;out<<"{\"version\":1,\"inspection\":"<<inspection;
        write(out,dump);out<<"}\n";
        const auto line=out.str();dump.metadata<<line;dump.metadataBytes+=line.size();
        dump.metadata.flush();dump.gpu.flush();
    } catch(...) { /* Diagnostic failure must not change rendering. */ }
}
}
void DarkRecomp::Native::traceWorldFrame(unsigned inspection,bool begin,uint64_t present,unsigned scale,unsigned commands,unsigned draws) noexcept {
    hostRecord(inspection,[&](auto& out,auto&) {
        out<<",\"event\":"<<std::quoted(begin?"begin":"end")<<",\"present\":"<<present<<",\"scale\":"<<scale
           <<",\"commands\":"<<commands<<",\"draws\":"<<draws;
        if(begin)out<<",\"scope\":\"complete-host-frame\",\"maxDraws\":8192,\"maxShadowPasses\":8,\"maxGpuBytes\":134217728";
    });
}
void DarkRecomp::Native::traceWorldClear(const WorldClear& c,unsigned inspection,unsigned command,unsigned attachments) noexcept {
    hostRecord(inspection,[&](auto& out,auto&) {
        out<<",\"event\":\"clear\",\"command\":"<<command<<",\"attachmentsCleared\":"<<attachments;
        captureTargets(out,c);out<<",\"viewport\":";captureNumbers(out,c.viewport);
        out<<",\"flags\":"<<c.flags<<",\"stencil\":"<<c.stencil<<",\"depth\":"<<c.depth<<",\"color\":";captureNumbers(out,c.color);
        out<<",\"rectangle\":";if(c.rectangle)captureNumbers(out,*c.rectangle);else out<<"null";
    });
}
void DarkRecomp::Native::traceWorldResolve(const WorldResolve& r,unsigned inspection,unsigned command,unsigned reason,const std::array<uint32_t,4>* copied) noexcept {
    hostRecord(inspection,[&](auto& out,auto&) {
        out<<",\"event\":\"resolve\",\"command\":"<<command<<",\"reason\":"<<reason;
        captureTargets(out,r);out<<",\"destination\":";captureTexture(out,r.destination);
        out<<",\"viewport\":";captureNumbers(out,r.viewport);out<<",\"rectangle\":";captureNumbers(out,r.rectangle);
        out<<",\"copied\":";if(copied)captureNumbers(out,*copied);else out<<"null";
        out<<",\"offset\":";captureNumbers(out,r.offset);out<<",\"flags\":"<<r.flags<<",\"stencil\":"<<r.stencil
           <<",\"depth\":"<<r.depth<<",\"face\":"<<r.face<<",\"mip\":"<<r.mip<<",\"exponent\":"<<r.exponent<<",\"color\":";captureNumbers(out,r.color);
    });
}
void DarkRecomp::Native::traceWorldPresent(const WorldTexture& t,unsigned inspection,unsigned command,unsigned reason) noexcept {
    hostRecord(inspection,[&](auto& out,auto&) {
        out<<",\"event\":\"present\",\"command\":"<<command<<",\"reason\":"<<reason<<",\"texture\":";captureTexture(out,t);
    });
}
void DarkRecomp::Native::traceWorldDrawResult(unsigned inspection,unsigned command,unsigned draw,unsigned reason,unsigned flags,unsigned textureMask,unsigned resolvedMask) noexcept {
    hostRecord(inspection,[&](auto& out,auto&) {
        out<<",\"event\":\"draw\",\"command\":"<<command<<",\"draw\":"<<draw<<",\"reason\":"<<reason
           <<",\"effectiveFragmentFlags\":"<<flags<<",\"textureMask\":"<<textureMask<<",\"resolvedTextureMask\":"<<resolvedMask;
    });
}
void DarkRecomp::Native::traceWorldGpu(unsigned inspection,unsigned command,unsigned draw,unsigned pass,std::string_view stage,std::string_view role,
    uint64_t key,unsigned slot,unsigned width,unsigned height,unsigned format,unsigned subresource,unsigned rowBytes,
    std::string_view encoding,const void* bytes,size_t size,std::string_view omitted) noexcept {
    hostRecord(inspection,[&](auto& out,auto& dump) {
        out<<",\"event\":\"gpu\",\"command\":"<<command<<",\"draw\":"<<draw<<",\"pass\":"<<pass<<",\"stage\":"<<std::quoted(stage)
           <<",\"role\":"<<std::quoted(role)<<",\"keyHex\":\""<<std::hex<<key<<std::dec<<"\",\"slot\":"<<slot
           <<",\"width\":"<<width<<",\"height\":"<<height<<",\"sourceFormat\":"<<format<<",\"subresource\":"<<subresource
           <<",\"rowBytes\":"<<rowBytes<<",\"encoding\":"<<std::quoted(encoding);
        constexpr size_t limit=128*1024*1024;
        if(!omitted.empty())out<<",\"omitted\":"<<std::quoted(omitted);
        else if(size>limit-dump.gpuBytes)out<<",\"omitted\":\"gpu-byte-budget\"";
        else {
            out<<",\"binary\":{\"offset\":"<<dump.gpuBytes<<",\"bytes\":"<<size<<'}';
            dump.gpu.write(static_cast<const char*>(bytes),static_cast<std::streamsize>(size));dump.gpuBytes+=size;
        }
    });
}
uint64_t sampleFrameQueue(uint32_t function,uint32_t caller) noexcept {
    if(!enabled.load(std::memory_order_relaxed))return 0;
    try {
        std::lock_guard lock(traceMutex);
        struct Sample {uint32_t function,caller,thread;uint64_t next;};
        static std::vector<Sample> samples;static uint64_t sequence=0;
        if(sequence>=8192)return 0;
        const auto thread=GetCurrentThreadId();const auto now=GetTickCount64();
        auto found=std::find_if(samples.begin(),samples.end(),[&](const auto& s){return s.function==function && s.caller==caller && s.thread==thread;});
        if(found==samples.end()) {
            if(samples.size()>=64)return 0;
            samples.push_back({function,caller,thread,now+1000});
        } else {if(now<found->next)return 0;found->next=now+1000;}
        return ++sequence;
    } catch(...) {return 0;}
}
void captureFrameQueue(uint64_t sequence,uint32_t function,bool returned,uint32_t manager,uint32_t frame,
                       uint32_t caller,PPCContext& ctx,uint8_t* base) noexcept {
    if(!sequence)return;
    const auto mode=_mm_getcsr();
    try {
        std::lock_guard lock(traceMutex);
        std::ostringstream out;
        out<<"{\"sequence\":"<<sequence<<",\"function\":"<<function<<",\"returned\":"<<(returned?"true":"false")
           <<",\"ms\":"<<(GetTickCount64()-epoch)<<",\"thread\":"<<GetCurrentThreadId()<<",\"caller\":"<<caller
           <<",\"manager\":"<<manager<<",\"frame\":"<<frame<<",\"result\":"<<ctx.r3.u32<<",\"manager_words\":[";
        for(unsigned n=0;n<18;++n){if(n)out<<',';out<<(manager?word(base,manager+n*4):0);}
        out<<"],\"groups\":[";
        const auto groups=frame?word(base,frame+1336):0;
        for(unsigned n=0;n<(std::min)(groups,32u);++n) {
            if(n)out<<',';out<<'[';
            for(unsigned w=0;w<10;++w){if(w)out<<',';out<<word(base,frame+56+n*40+w*4);}
            out<<']';
        }
        out<<"],\"frame_group_count\":"<<groups<<",\"frame_serial\":"<<(frame?word(base,frame+5560):0)
           <<",\"frame_capacity\":"<<(frame?word(base,frame+12):0)<<",\"frame_used\":"<<(frame?word(base,frame+1388):0)
           <<",\"frame_context\":"<<(frame?word(base,frame+5544):0)<<",\"view_count\":"<<(frame?word(base,frame+6588):0);
        if(caller==0x820E2834) {
            const auto owner=ctx.r31.u32,scene=word(base,owner+2788),vtable=word(base,scene);
            out<<",\"producer_owner\":"<<owner<<",\"producer_context\":"<<ctx.r26.u32<<",\"producer_flags\":[";
            for(unsigned n=0;n<9;++n){if(n)out<<',';out<<word(base,owner+2720+n*4);}
            out<<"],\"scene\":"<<scene<<",\"scene_vtable\":"<<vtable<<",\"scene_render\":"<<word(base,vtable+132)
               <<",\"scene_flags\":"<<word(base,scene+160);
        }
        out<<",\"stack_lr\":[";
        auto stack=ctx.r1.u32;
        for(unsigned n=0;n<16;++n) {
            const auto parent=word(base,stack);if(parent<=stack || uint64_t(parent)-stack>1024*1024)break;
            if(n)out<<',';out<<word(base,parent-8);stack=parent;
        }
        out<<"]}\n";
        std::ofstream file(traceDirectory/"frame-queues.jsonl",std::ios::binary|std::ios::app);file<<out.str();
    } catch(...) {}
    _mm_setcsr(mode);
}

void captureSceneGate(uint64_t sequence,uint32_t function,bool returned,uint32_t scene,uint32_t frame,
                      PPCContext& ctx,uint8_t* base) noexcept {
    if(!sequence)return;
    const auto mode=_mm_getcsr();
    try {
        std::lock_guard lock(traceMutex);
        std::ostringstream out;
        out<<"{\"sequence\":"<<sequence<<",\"function\":"<<function<<",\"returned\":"<<(returned?"true":"false")
           <<",\"ms\":"<<(GetTickCount64()-epoch)<<",\"thread\":"<<GetCurrentThreadId()
           <<",\"scene\":"<<scene<<",\"frame\":"<<frame<<",\"result\":"<<ctx.r3.u32<<",\"scene_words\":[";
        for(const auto offset:{0u,60u,68u,160u,252u,3660u,3668u,3672u,4960u}) {
            if(offset)out<<',';out<<word(base,scene+offset);
        }
        const auto clients=word(base,scene+3668),gui=word(base,scene+3672);
        const auto system=word(base,0x82A690F8),service=word(base,system+12);
        out<<"],\"clients\":["<<clients<<','<<word(base,clients+4)<<','<<word(base,clients+24)
           <<"],\"service\":["<<system<<','<<service<<','<<word(base,service+44)<<"],\"gui_words\":[";
        for(const auto offset:{0u,16u,24u,41768u,41772u,43192u,43216u}) {
            if(offset)out<<',';out<<word(base,gui+offset);
        }
        out<<"],\"groups\":[";
        const auto count=word(base,frame+1336);
        for(unsigned n=0;n<(std::min)(count,32u);++n){if(n)out<<',';out<<word(base,frame+60+n*40);}
        out<<"],\"used\":"<<word(base,frame+1388)<<",\"views\":"<<word(base,frame+6588)<<"}\n";
        std::ofstream file(traceDirectory/"scene-gates.jsonl",std::ios::binary|std::ios::app);file<<out.str();
    } catch(...) {}
    _mm_setcsr(mode);
}

void captureClientGate(uint64_t sequence,uint32_t function,bool returned,uint32_t client,uint32_t frame,
                       const std::array<uint32_t,6>& args,PPCContext& ctx,uint8_t* base) noexcept {
    if(!sequence)return;
    const auto mode=_mm_getcsr();
    try {
        std::lock_guard lock(traceMutex);
        const auto engine=word(base,client+600),vtable=word(base,engine);
        std::ostringstream out;
        out<<"{\"sequence\":"<<sequence<<",\"function\":"<<function<<",\"returned\":"<<(returned?"true":"false")
           <<",\"ms\":"<<(GetTickCount64()-epoch)<<",\"client\":"<<client<<",\"frame\":"<<frame
           <<",\"result\":"<<ctx.r3.u32<<",\"args\":[";
        for(unsigned n=0;n<args.size();++n){if(n)out<<',';out<<args[n];}
        out<<"],\"client_words\":[";
        for(const auto offset:{0u,112u,240u,484u,516u,520u,544u,600u,608u,3236u,7020u,8976u}) {
            if(offset)out<<',';out<<word(base,client+offset);
        }
        out<<"],\"engine\":"<<engine<<",\"engine_vtable\":"<<vtable<<",\"engine_render\":"<<word(base,vtable+156)
           <<",\"groups\":[";
        const auto count=frame?word(base,frame+1336):0;
        for(unsigned n=0;n<(std::min)(count,32u);++n){if(n)out<<',';out<<word(base,frame+60+n*40);}
        out<<"]}\n";
        std::ofstream file(traceDirectory/"client-gates.jsonl",std::ios::binary|std::ios::app);file<<out.str();
    }catch(...){}
    _mm_setcsr(mode);
}

bool DarkRecomp::Native::renderTraceEnabled() noexcept {return enabled.load(std::memory_order_relaxed);}
bool DarkRecomp::Native::worldCaptureEnabled() noexcept {return ownedEnabled.load(std::memory_order_relaxed);}
void DarkRecomp::Native::configureShadowCapture(const std::filesystem::path& directory) {
    std::lock_guard lock(traceMutex);
    if(directory.empty()) {
        ownedEnabled=false;++captureGeneration;hostFrameDump()=HostFrameDump{};
        for(auto& dump:ownedWorldDumps())dump=OwnedWorldDump{};
        return;
    }
    if(!std::filesystem::create_directory(directory))throw std::runtime_error("Shadow capture directory must be new");
    traceDirectory=directory;++captureGeneration;ownedEnabled=true;
    std::puts("[ShadowCapture] Two explicit host-frame captures enabled; guest startup tracing is disabled.");
}
void DarkRecomp::Native::configureRenderTrace(const std::filesystem::path& directory) {
    if (directory.empty()) return;
    // Refuse to overwrite existing evidence.
    if (!std::filesystem::create_directory(directory))
        throw std::runtime_error("Renderer trace directory must be new");
    traceDirectory = directory;
    ++captureGeneration;
    traceLog.open(directory / "events.jsonl", std::ios::binary);
    if (!traceLog) throw std::runtime_error("Cannot create renderer trace metadata");
    epoch = GetTickCount64();
    enabled = true;
    ownedEnabled = true;
    std::puts("[RenderTrace] Read-only engine captures enabled; original rendering functions remain active.");
}

void DarkRecomp::Native::traceMissingWorldTexture(uint8_t* base,uint32_t id,uint32_t object,uint32_t storage) noexcept {
    if(!enabled || !id || !object || !storage)return;
    try {
        std::lock_guard lock(traceMutex);
        static std::unordered_set<uint32_t> seen;
        if(seen.size()>=64 || !seen.insert(id).second)return;
        // Bounded source-resource evidence at the engine boundary. No command
        // buffer is inspected and no texture is synthesized for a missing draw.
        std::array<uint8_t,64> header{};std::vector<uint8_t> data(65536);
        if(!copyGuest(base,object,header.data(),header.size()))return;
        const auto name="world-texture-"+std::to_string(id);
        std::ofstream h(traceDirectory/(name+".header.bin"),std::ios::binary);
        h.write(reinterpret_cast<const char*>(header.data()),header.size());
        bool readable=copyGuest(base,storage,data.data(),data.size());
        if(readable){std::ofstream p(traceDirectory/(name+".pixels.bin"),std::ios::binary);p.write(reinterpret_cast<const char*>(data.data()),data.size());}
        std::ofstream meta(traceDirectory/"world-missing-textures.jsonl",std::ios::binary|std::ios::app);
        meta<<"{\"id\":"<<id<<",\"object\":"<<object<<",\"storage\":"<<storage<<",\"header_file\":\""<<name
            <<".header.bin\",\"pixel_prefix_bytes\":"<<(readable?data.size():0)<<"}\n";
    }catch(...){}
}

void DarkRecomp::Native::traceEngineVertexProgram(uint8_t* base, const EngineVertexProgramObservation& observation) noexcept {
    if (!enabled) return;
    try {
        std::lock_guard lock(traceMutex);
        static std::unordered_set<std::string> keys;
        const std::string key(reinterpret_cast<const char*>(observation.key.data()), sizeof(observation.key));
        if (!enabled || keys.size() >= 32 || !keys.insert(key).second) return;
        ++sequence;
        std::ostringstream line;
        line << "{\"sequence\":" << sequence << ",\"vertex_program\":true,\"ms\":" << (GetTickCount64() - epoch)
             << ",\"record_address\":" << observation.selection.recordAddress << ",\"binding_address\":" << observation.selection.bindingAddress
             << ",\"original_comparison\":\"" << (observation.comparison == TransformComparison::equal ? "bit_exact" :
                 observation.comparison == TransformComparison::different ? "different" : "unavailable") << "\",\"native_key\":[";
        for (unsigned i = 0; i < 6; ++i) { if (i) line << ','; line << observation.key[i]; }
        line << ']';
        EngineVertexBindingSnapshot binding;
        const bool bindings = snapshotEngineVertexBindings(base,binding);
        line << ",\"bindings_captured\":" << (bindings ? "true" : "false");
        if (bindings) {
            const auto descriptor = encodeEngineVertexDescriptor(binding.descriptor);
            chunk(line,base,"final_vertex_descriptor",binding.descriptorAddress,80,false,true,descriptor.data());
            chunk(line,base,"final_vertex_constants",binding.deviceAddress+1920,4096,false,true,binding.constantBytes.data());
        }
        chunk(line, base, "original_vertex_key", observation.keyAddress, 24, false, true);
        chunk(line, base, "program_source_context", renderContext + 16420, 840, false, true);
        chunk(line, base, "program_model_state", observation.source.matrixAddress + 640, 8, false, true);
        if (observation.source.input.palette)
            chunk(line, base, "program_declaration", observation.source.input.declarationAddress, 25, false, true);
        for (unsigned i = 0; i < observation.selection.visitedCount; ++i) {
            char label[48]; std::snprintf(label, sizeof(label), "program_cache_node_%u", i);
            chunk(line, base, label, observation.selection.visited[i].address, 48, false, true);
        }
        line << "}\n"; traceLog << line.str(); traceLog.flush();
        if (!traceLog) enabled = false;
    } catch (...) { enabled = false; }
}

#define TRACE_ORIGINAL(address) \
    extern "C" PPC_FUNC(__imp__sub_##address); \
    PPC_FUNC(sub_##address) { \
        DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::hot, DarkRecomp::Native::StallProfiler::Section::Guest, "sub_" #address, 0x##address, uint32_t(ctx.lr)); \
        static std::atomic<uint64_t> calls{0}; \
        if (enabled.load(std::memory_order_relaxed)) \
            capture(0x##address, ++calls, ctx, base); \
        __imp__sub_##address(ctx, base); \
    }

// Original 82168B98 is the actor gameplay HUD owner: health/ammo, ordinary
// use prompts and darkling portal choices (8216A958). Frontend window/menu
// rendering occurs outside this call. Restore the producer scope on every
// exit; render consumers use the context captured with their owned draws.
extern "C" PPC_FUNC(__imp__sub_82168B98);
PPC_FUNC(sub_82168B98) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_82168B98", 0x82168B98, uint32_t(ctx.lr));
    const DarkRecomp::Native::ScopedPromptRenderContext scope(DarkRecomp::Native::PromptRenderContext::Gameplay);
    __imp__sub_82168B98(ctx, base);
}

namespace {
// Observe the exact queue record already selected by the original guest,
// without a kernel query, permanent permission cache, or guest write. Keep
// memcpy out of the SEH function so optimized loads remain under its handler.
#if !defined(__APPLE__)
__declspec(noinline) void copyJobBytes(void* output, const void* input, size_t size) {
    std::memcpy(output, input, size);
}
#endif
bool jobBytes(uint8_t* base, uint64_t address, void* output, size_t size) {
    if (!base || !address || address >= 0x100000000ull || size > 0x100000000ull - address) return false;
#if defined(__APPLE__)
    return DarkRecomp::Native::readGuestMac(base,address,output,size);
#else
    __try {
        copyJobBytes(output, base + address, size);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION || GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
                ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
#endif
}
#if !defined(__APPLE__) && DARK_RUST_RESOURCE_WAIT
bool resourceWaitEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("DARK_RESOURCE_WAIT");
        return !value || std::strcmp(value, "original") != 0;
    }();
    return enabled;
}
struct ResourceWaitScope;
thread_local ResourceWaitScope* currentResourceWait = nullptr;
uint32_t resourceWaitSlot() {
    static thread_local const uint32_t slot = dark_resource_wait_register();
    return slot;
}
struct ResourceWaitScope {
    uint8_t* base;
    DarkResourceWaitToken token{};
    uintptr_t event;
    ResourceWaitScope* previous;
    explicit ResourceWaitScope(uint8_t* memory) : base(memory),
        event(dark_resource_wait_begin(&token, resourceWaitSlot())), previous(currentResourceWait) { currentResourceWait = this; }
    ~ResourceWaitScope() { currentResourceWait = previous; }
};
#endif
struct ResourceJobSnapshot {
    uint32_t type = 0, busyByte = 0;
    uint16_t id = 0, dependency = 0xffff;
    bool available = false, haveBusyByte = false;
};
uint32_t jobWord(const uint8_t* bytes) {
    uint32_t value;
    std::memcpy(&value, bytes, sizeof(value));
    return _byteswap_ulong(value);
}
uint16_t jobHalf(const uint8_t* bytes) {
    return uint16_t(uint16_t(bytes[0]) << 8 | bytes[1]);
}
ResourceJobSnapshot resourceJobSnapshot(uint8_t* base, uint32_t job, uint32_t queue = 0) {
    ResourceJobSnapshot result;
    uint8_t record[16];
    if (!jobBytes(base, job, record, sizeof(record))) return result;
    result.type = jobWord(record);
    result.dependency = jobHalf(record + 12);
    result.id = jobHalf(record + 14);
    result.available = true;
    uint8_t busyMap[4];
    if (queue && result.dependency != 0xffff && jobBytes(base, uint64_t(queue) + 12, busyMap, sizeof(busyMap))) {
        const uint32_t map = jobWord(busyMap);
        const uint64_t byte = uint64_t(map) + result.dependency;
        if (map && byte < 0x100000000ull) {
            result.busyByte = uint32_t(byte);
            result.haveBusyByte = true;
        }
    }
    return result;
}
const char* resourceJobFunction(uint32_t type, bool waiting = false) {
    switch (type) {
    case 0x0F3B857A: return waiting ? "resource job dependency owner sub_8222ED88 type=0x0F3B857A" : "resource job execute sub_8222ED88 type=0x0F3B857A";
    case 0x1BB10D66: return waiting ? "resource job dependency owner sub_8222CFA8 type=0x1BB10D66" : "resource job execute sub_8222CFA8 type=0x1BB10D66";
    case 0x6C9F0B2B: return waiting ? "resource job dependency owner sub_8222DB00 type=0x6C9F0B2B" : "resource job execute sub_8222DB00 type=0x6C9F0B2B";
    default: return waiting ? "resource job dependency owner (unknown type)" : "resource job execute sub_82232258 (unknown type)";
    }
}
}

// 8259DE30 begins the original manager frame; 8259CA10 initializes a new
// 48-byte VB. Neither reused manager nor reused VB addresses inherit context.
extern "C" PPC_FUNC(__imp__sub_8259DE30);
PPC_FUNC(sub_8259DE30) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_8259DE30", 0x8259DE30, uint32_t(ctx.lr));
    DarkRecomp::Native::resetQueuedPromptContexts(base, ctx.r3.u32);
    __imp__sub_8259DE30(ctx, base);
}
extern "C" PPC_FUNC(__imp__sub_8259C490);
PPC_FUNC(sub_8259C490) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_8259C490", 0x8259C490, uint32_t(ctx.lr));
    DarkRecomp::Native::retireQueuedPromptContexts(base, ctx.r3.u32);
    __imp__sub_8259C490(ctx, base);
}
extern "C" PPC_FUNC(__imp__sub_8259CA10);
PPC_FUNC(sub_8259CA10) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::hot, DarkRecomp::Native::StallProfiler::Section::Guest, "sub_8259CA10", 0x8259CA10, uint32_t(ctx.lr));
    const auto manager = ctx.r3.u32;
    const auto generation = DarkRecomp::Native::queuedPromptGeneration(base, manager);
    __imp__sub_8259CA10(ctx, base);
    DarkRecomp::Native::forgetQueuedPromptContext(base, manager, ctx.r3.u32, generation);
}
// Observe every original enqueue, including Menu, so a recycled/re-enqueued
// VB cannot retain a prior HUD owner. The original list may execute repeatedly
// in one frame, so contexts expire at its frame/allocation boundary.
extern "C" PPC_FUNC(__imp__sub_8259D098);
PPC_FUNC(sub_8259D098) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::hot, DarkRecomp::Native::StallProfiler::Section::Guest, "sub_8259D098", 0x8259D098, uint32_t(ctx.lr));
    const auto manager = ctx.r3.u32, draw = ctx.r4.u32;
    const auto context = DarkRecomp::Native::currentPromptRenderContext();
    const auto generation = DarkRecomp::Native::queuedPromptGeneration(base, manager);
    // Publish metadata before the original publishes its list node.
    DarkRecomp::Native::recordQueuedPromptContext(base, manager, draw, context, generation);
    DarkRecomp::Native::recordQueuedSubtitleContext(base, manager, draw,
        DarkRecomp::Native::currentSubtitleRenderContext(), generation);
    __imp__sub_8259D098(ctx, base);
}
extern "C" PPC_FUNC(__imp__sub_8259D3B8);
PPC_FUNC(sub_8259D3B8) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::hot, DarkRecomp::Native::StallProfiler::Section::Guest, "sub_8259D3B8", 0x8259D3B8, uint32_t(ctx.lr));
    const auto manager = ctx.r3.u32, pointers = ctx.r4.u32, count = ctx.r5.u32;
    const auto context = DarkRecomp::Native::currentPromptRenderContext();
    const auto generation = DarkRecomp::Native::queuedPromptGeneration(base, manager);
    std::vector<uint8_t> draws;
    auto drawAt = [&](uint32_t i) {
        const auto* bytes = draws.data() + size_t(i) * 4;
        return uint32_t(bytes[0]) << 24 | uint32_t(bytes[1]) << 16 | uint32_t(bytes[2]) << 8 | bytes[3];
    };
    bool captured = count <= 4096;
    try {
        if (captured) {
            draws.resize(size_t(count) * 4);
            captured = !count || copyGuest(base, pointers, draws.data(), draws.size());
        }
    } catch (...) { captured = false; }
    if (!captured) DarkRecomp::Native::resetQueuedPromptContexts(base, manager);
    else for (uint32_t i = 0; i < count; ++i) {
        DarkRecomp::Native::recordQueuedPromptContext(base, manager, drawAt(i), context, generation);
        DarkRecomp::Native::recordQueuedSubtitleContext(base, manager, drawAt(i),
            DarkRecomp::Native::currentSubtitleRenderContext(), generation);
    }
    __imp__sub_8259D3B8(ctx, base);
}
extern "C" PPC_FUNC(__imp__sub_825A24D0);
PPC_FUNC(sub_825A24D0) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_825A24D0", 0x825A24D0, uint32_t(ctx.lr));
    PromptManagerExecution execution{base, ctx.r3.u32, DarkRecomp::Native::queuedPromptGeneration(base, ctx.r3.u32)};
    ScopedPointer<PromptManagerExecution> scope(executingPromptManager, &execution);
    __imp__sub_825A24D0(ctx, base);
}
extern "C" PPC_FUNC(__imp__sub_82299EA0);
PPC_FUNC(sub_82299EA0) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::hot, DarkRecomp::Native::StallProfiler::Section::Guest, "sub_82299EA0", 0x82299EA0, uint32_t(ctx.lr));
    const auto context = executingPromptManager && executingPromptManager->base == base &&
        uint32_t(ctx.lr) == 0x825A2E18 ? DarkRecomp::Native::queuedPromptContext(base,
        executingPromptManager->manager, ctx.r3.u32, executingPromptManager->generation) : DarkRecomp::Native::PromptRenderContext::Menu;
    const DarkRecomp::Native::ScopedPromptRenderContext scope(context);
    const bool subtitle = executingPromptManager && executingPromptManager->base == base &&
        uint32_t(ctx.lr) == 0x825A2E18 && DarkRecomp::Native::queuedSubtitleContext(base,
        executingPromptManager->manager, ctx.r3.u32, executingPromptManager->generation);
    const DarkRecomp::Native::ScopedSubtitleRenderContext subtitleScope(subtitle);
#if !defined(__APPLE__)
    // Screen-space depth fog (native_layer.h): while a fog run is held, the
    // elements of a record are executed from here as the original executes
    // them, one 8225E2F0 each, except those the run is known to cover. The
    // manager only adds the returned element count to a statistic; a skipped
    // element changes nothing, and what its preparation would have bound is
    // bound again by the next element that is executed.
    const DarkRecomp::Native::ScreenFogQueuedElement* elements = nullptr;
    size_t elementCount = 0;
    if (uint32_t(ctx.lr) == 0x825A2E18 && !enabled && DarkRecomp::Native::enginePreviewEnabled() &&
        DarkRecomp::Native::screenFogEmitterBegin(base, ctx.r3.u32, elements, elementCount)) {
        const auto returnAddress = ctx.lr;
        for (size_t i = 0; i < elementCount; ++i) {
            const auto element = elements[i];
            if (!element.vertices || DarkRecomp::Native::screenFogEmitterSkip(element)) continue;
            DarkRecomp::Native::FastRepeatCheckState repeatCheck;
            if (const size_t batched = DarkRecomp::Native::screenFogEmitterTryRepeatBatch(
                    base, elements + i, elementCount - i, repeatCheck)) {
                i += batched - 1;
                continue;
            }
            ctx.r3.u64 = element.vertices; ctx.r4.u64 = element.indices;
            ctx.r5.u64 = element.triangles; ctx.r6.u64 = element.first;
            ctx.lr = 0x82299F14;
            sub_8225E2F0(ctx, base);
            if (repeatCheck.active) DarkRecomp::Native::screenFogEmitterVerifyRepeatCheck(base, repeatCheck);
            DarkRecomp::Native::screenFogEmitterExecuted();
        }
        DarkRecomp::Native::screenFogEmitterEnd();
        ctx.r3.u64 = elementCount;
        ctx.lr = returnAddress;
        return;
    }
#endif
    __imp__sub_82299EA0(ctx, base);
}

extern "C" PPC_FUNC(__imp__sub_8225DBC8);
PPC_FUNC(sub_8225DBC8) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::hot, DarkRecomp::Native::StallProfiler::Section::Guest, "sub_8225DBC8", 0x8225DBC8, uint32_t(ctx.lr));
    DarkRecomp::Native::EngineCpuScope profile(DarkRecomp::Native::EnginePhase::immediate);
    static std::atomic<uint64_t> calls{0};
    if (enabled) capture(0x8225DBC8, ++calls, ctx, base);
    DarkRecomp::Native::previewObserveTriangles(base, ctx.r3.u32, ctx.r4.u32);
    __imp__sub_8225DBC8(ctx, base);
}
TRACE_ORIGINAL(8225DD40)
extern "C" PPC_FUNC(__imp__sub_828AC000);
PPC_FUNC(sub_828AC000) {
    using DarkRecomp::Native::StallProfiler::Scope;
    using DarkRecomp::Native::StallProfiler::Section;
    ResourceJobSnapshot job;
    std::optional<Scope> owner, dependency;
    if (DarkRecomp::Native::StallProfiler::enabled() && uint32_t(ctx.lr) == 0x8222CD30) {
        // 8222CC48 selected this record under its original queue lock. The
        // 828A7CF0 tailcall changes only r4, preserving the exact r30/r31.
        job = resourceJobSnapshot(base, ctx.r30.u32, ctx.r31.u32);
        if (job.available) {
            owner.emplace(Section::Wait, resourceJobFunction(job.type, true), 0x828AC000,
                uint32_t(ctx.lr), job.id, "guest resource job ID");
            if (job.dependency != 0xffff)
                dependency.emplace(Section::Wait, "resource job dependency wait", 0x828AC000,
                    uint32_t(ctx.lr), job.dependency, "guest dependency job ID");
        }
    }
    Scope stallCall(Section::Wait, job.haveBusyByte ? "resource job dependency sleep" : "sub_828AC000",
        0x828AC000, uint32_t(ctx.lr), job.busyByte,
        job.haveBusyByte ? "guest dependency busy byte" : nullptr);
    // Original SDK Sleep wrapper; keep the wait and full original ABI intact.
    DarkRecomp::Native::EngineCpuScope profile(DarkRecomp::Native::EnginePhase::sleep,ctx.r13.u32==0x7FF00000);
#if !defined(__APPLE__)
    // The token predates the original predicate check, so a notification
    // between that check and arming cannot be lost. The guest still rechecks
    // its own busy byte after every return, including spurious wakeups.
#if DARK_RUST_RESOURCE_WAIT
    if (resourceWaitEnabled() && currentResourceWait && currentResourceWait->base == base &&
            currentResourceWait->event && resourceDependencyYieldEligible(uint32_t(ctx.lr),
                ctx.r3.u32, ctx.r4.u32, ctx.r13.u32, ctx.r31.u32, ctx.r30.u32)) {
        const int64_t timeout = -10000;
        DWORD result = WAIT_OBJECT_0;
        if (dark_resource_wait_arm(&currentResourceWait->token))
            result = DarkRecomp::Native::nativeTimedWait(
                reinterpret_cast<HANDLE>(currentResourceWait->event), FALSE, &timeout);
        dark_resource_wait_finish(&currentResourceWait->token);
        if (result != WAIT_FAILED) ctx.r3.u64 = 0; // Host wait performed; retain SDK ABI.
        static thread_local bool announced = false;
        if (!announced) {
            announced = true;
            std::fprintf(stderr, "[DependencyWait] Rust per-thread notifications active caller=8222CD30 fallbackMs=1 sdkDelayMs=%u slot=%u tid=%lu pcr=%08X\n",
                ctx.r3.u32, currentResourceWait->token.slot, GetCurrentThreadId(), ctx.r13.u32);
        }
    }
#endif
#endif
    __imp__sub_828AC000(ctx,base);
}
extern "C" PPC_FUNC(__imp__sub_8225DE78);
PPC_FUNC(sub_8225DE78) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_8225DE78", 0x8225DE78, uint32_t(ctx.lr));
    static std::atomic<uint64_t> calls{0};
    if(enabled)capture(0x8225DE78,++calls,ctx,base);
    // Packet fans/strips are expanded by the original into transient triangle
    // lists. Keep each chunk scoped to this call until its actual indexed draw.
    DarkRecomp::Native::DecodedDrawRequest request;
    ScopedPointer<DarkRecomp::Native::DecodedDrawRequest> scope(drawingDecodedGeometry,
        DarkRecomp::Native::enginePreviewEnabled()?&request:nullptr);
    __imp__sub_8225DE78(ctx,base);
}
extern "C" PPC_FUNC(__imp__sub_8225F320);
PPC_FUNC(sub_8225F320) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_8225F320", 0x8225F320, uint32_t(ctx.lr));
    // Only this caller submits the decoded output as triangle-list indices.
    // The original decoder still handles packet traversal, fans and strips;
    // no packet parsing or guest register changes are done by the preview.
    const bool observe = uint32_t(ctx.lr) == 0x8225E1A0 && DarkRecomp::Native::enginePreviewEnabled();
    const uint32_t indices = ctx.r4.u32, countAddress = ctx.r5.u32;
    const uint32_t capacity = observe ? word(base, countAddress) : 0;
    // Original 8225DE78 stores the mapped index-buffer byte offset at +84,
    // then passes half that value as DrawIndexed's first index at 8225E200.
    uint32_t byteOffset=0;
    const bool haveOffset=observe && drawingDecodedGeometry && ctx.r1.u32<=0xFFFFFFA8u &&
        copyGuest(base,ctx.r1.u32+84,&byteOffset,sizeof(byteOffset));
    __imp__sub_8225F320(ctx, base);
    if (observe) {
        const auto produced=word(base,countAddress);
        if(drawingDecodedGeometry)drawingDecodedGeometry->record(indices,haveOffset?capacity:0,
            produced,_byteswap_ulong(byteOffset));
        DarkRecomp::Native::previewObserveDecodedTriangles(base,indices,capacity,produced);
    }
}
extern "C" PPC_FUNC(__imp__sub_8225E218);
PPC_FUNC(sub_8225E218) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::hot, DarkRecomp::Native::StallProfiler::Section::Guest, "sub_8225E218", 0x8225E218, uint32_t(ctx.lr));
    DarkRecomp::Native::EngineCpuScope profile(DarkRecomp::Native::EnginePhase::stored);
    static std::atomic<uint64_t> calls{0};
    if (enabled) capture(0x8225E218, ++calls, ctx, base);
    // Whole-resource draw: the original uses r3 for both VB and IB and
    // submits at 8225E2E0 only after its existing readiness/binding checks.
    // This is the held-pistol path (resource 20, 4344 indices in the elevator
    // capture); it does not pass through the subset entry 8225E2F0.
    const auto request = StoredRequest::whole(ctx.r3.u32);
    ScopedPointer<const StoredRequest> scope(drawingGeometry,&request);
    __imp__sub_8225E218(ctx,base);
}
extern "C" PPC_FUNC(__imp__sub_8225E2F0);
PPC_FUNC(sub_8225E2F0) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::hot, DarkRecomp::Native::StallProfiler::Section::Guest, "sub_8225E2F0", 0x8225E2F0, uint32_t(ctx.lr));
    DarkRecomp::Native::EngineCpuScope profile(DarkRecomp::Native::EnginePhase::stored);
    static std::atomic<uint64_t> calls{0};
    if (enabled) capture(0x8225E2F0, ++calls, ctx, base);
    const StoredRequest request{ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32};
    ScopedPointer<const StoredRequest> scope(drawingGeometry, &request);
    __imp__sub_8225E2F0(ctx, base);
}
TRACE_ORIGINAL(8225E3C8)
TRACE_ORIGINAL(8225CDD8)
// Apply the live XR_ZFOG and model LOD settings after engine configuration.
extern "C" PPC_FUNC(__imp__sub_825E0998);
PPC_FUNC(sub_825E0998) {
    const uint32_t engine = ctx.r3.u32;
    __imp__sub_825E0998(ctx,base);
    if (enabled || !DarkRecomp::Native::enginePreviewEnabled()) return;
    static const bool disableDepthFog = [] {
        const char* value = std::getenv("DARK_DISABLE_DEPTH_FOG");
        return value && std::string_view(value) == "1";
    }();
    static const unsigned lodOffset = [] {
        const char* value = std::getenv("DARK_MODEL_LOD_OFFSET");
        char* end = nullptr;
        const unsigned long offset = value ? std::strtoul(value,&end,10) : 0;
        return offset && offset <= 2000 && end && !*end ? unsigned(offset) : 0u;
    }();
    if (disableDepthFog) {
        const uint32_t flags = PPC_LOAD_U32(engine + 228);
        std::fprintf(stderr, "[DistanceFog] disabled (original %u)\n", unsigned((flags >> 23) & 1));
        PPC_STORE_U32(engine + 228, flags & ~(1u << 23));
    }
    // 825E0998 reloads xr_lodscale from the game's configuration on every
    // call. Each view combines it with its own FOV. 825B9528 compares the
    // scaled distance with the mesh thresholds, so a smaller scale keeps
    // the more detailed mesh longer. Leave the camera and thresholds alone.
    const unsigned multiplier = DarkRecomp::Native::modelLodDistance();
    if (multiplier != 1) {
        float scale = std::bit_cast<float>(uint32_t(PPC_LOAD_U32(engine + 1216)));
        if (DarkRecomp::Native::extendModelLodScale(scale, multiplier)) {
            PPC_STORE_U32(engine + 1216, std::bit_cast<uint32_t>(scale));
            std::fprintf(stderr, "[ModelLOD] distance %ux (scale %g)\n", multiplier, double(scale));
        }
    }
    if (lodOffset) {
        const float previous = std::bit_cast<float>(uint32_t(PPC_LOAD_U32(engine + 92)));
        std::fprintf(stderr, "[ModelLOD] distance offset %u (original %g)\n", lodOffset, previous);
        PPC_STORE_U32(engine + 92, std::bit_cast<uint32_t>(float(lodOffset)));
    }
}
// Select the original per-view shadow-map Off path without touching saved settings.
void ApplyNativeShadowMapModeMidAsmHook(PPCRegister& mode) {
    static const bool disableShadowMaps = [] {
        const char* value = std::getenv("DARK_DISABLE_SHADOW_MAPS");
        return value && std::string_view(value) == "1";
    }();
    if (disableShadowMaps && !enabled && DarkRecomp::Native::enginePreviewEnabled()) {
        static bool reported = false;
        if (!reported) {
            std::fprintf(stderr, "[ShadowMapMode] per-view Off (original mode %u)\n", mode.u32);
            reported = true;
        }
        mode.u64 = 0;
    }
}
namespace {
struct ExposureSample {
    uint32_t engine = 0, view = 0;
    unsigned remaining = 0;
    double luminance = 0;
    bool active = false, reuse = false;
};
thread_local ExposureSample exposureSample;
}

void ApplyNativeBloomPassMidAsmHook(PPCRegister& requested, PPCRegister& engine, PPCRegister& view) {
    auto& sample = exposureSample;
    sample.active = sample.reuse = false;
    if (enabled || !DarkRecomp::Native::enginePreviewEnabled() || DarkRecomp::Native::graphicsSettings().bloom) {
        sample.remaining = 0;
        return;
    }
    requested.u64 = 0;
    static const bool sparse = [] {
        const char* value = std::getenv("DARK_SPARSE_EXPOSURE");
        return value && std::string_view(value) == "1";
    }();
    if (!sparse) return;
    if (sample.engine != engine.u32 || sample.view != view.u32) {
        sample.engine = engine.u32;
        sample.view = view.u32;
        sample.remaining = 0;
    }
    sample.active = true;
    sample.reuse = sample.remaining != 0;
}

void UsePreviousHistogramInputMidAsmHook(PPCRegister& requested) {
    if (!requested.u32) {
        exposureSample.remaining = 0;
        exposureSample.active = exposureSample.reuse = false;
    } else if (exposureSample.reuse) {
        requested.u64 = 0;
    }
}

bool ReuseMeasuredLuminanceMidAsmHook(PPCRegister& luminance, PPCRegister& zero,
                                     PPCRegister& renderContext, PPCRegister& savedContext) {
    if (!exposureSample.reuse) return false;
    luminance.f64 = exposureSample.luminance;
    zero.u64 = 0;
    // Both the histogram loop at 825E9A04 and the disabled path at
    // 825E9D04 restore r23 from stack+13148, also loaded into r24 at 825E950C.
    renderContext.u64 = savedContext.u64;
    --exposureSample.remaining;
    return true;
}

void RememberMeasuredLuminanceMidAsmHook(PPCRegister& luminance) {
    auto& sample = exposureSample;
    if (sample.active && !sample.reuse && std::isfinite(luminance.f64)) {
        sample.luminance = luminance.f64;
        sample.remaining = 3;
        static bool reported = false;
        if (!reported) {
            std::fprintf(stderr, "[Exposure] measuring luminance every fourth view, adapting every frame\n");
            reported = true;
        }
    }
}

void SelectNativeMaterialModeMidAsmHook(PPCRegister& requested, PPCRegister& supported) {
    static const unsigned mode = [] {
        const char* value = std::getenv("DARK_MATERIAL_MODE");
        return value && value[0] >= '1' && value[0] <= '9' && !value[1] ? unsigned(value[0] - '0') : 0u;
    }();
    if (mode && !enabled && DarkRecomp::Native::enginePreviewEnabled()) {
        const bool available = (supported.u32 & (1u << mode)) != 0;
        static thread_local uint32_t previousMask=~0u;
        if (previousMask!=supported.u32) {
            previousMask=supported.u32;
            std::fprintf(stderr, "[MaterialMode] original=%u requested=%u supported=%08X selected=%u\n",
                         requested.u32, mode, supported.u32, available ? mode : requested.u32);
        }
        if (available) requested.u64 = mode;
    }
}
#if !defined(__APPLE__)
// The velocity ("MotionMap") geometry pass feeds only the final composite's
// motion-blur input. With motion blur off, the composite permutation chosen
// for this logical frame does not sample it (graphicsFragmentFlags), so the
// emitter returns as it does for a model with nothing to draw. Both callers
// (825BDDA4, 825D0930) ignore its result. Motion blur on, renderer tracing
// and DARK_VELOCITY_PASS=1 keep the original call.
static const bool keepVelocityPass = [] {
    const char* value = std::getenv("DARK_VELOCITY_PASS");
    return value && *value == '1';
}();
extern "C" PPC_FUNC(__imp__sub_82276148);
PPC_FUNC(sub_82276148) {
    if (!keepVelocityPass && !enabled && DarkRecomp::Native::enginePreviewEnabled() &&
        !DarkRecomp::Native::previewMotionBlurEnabled()) {
        DarkRecomp::Native::recordSkippedMotionBatch();
        return;
    }
    __imp__sub_82276148(ctx, base);
}
#endif
extern "C" PPC_FUNC(__imp__sub_82252878);
PPC_FUNC(sub_82252878) {
    const auto resource=ctx.r3.u32,caller=uint32_t(ctx.lr);
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest,
        "sub_82252878", 0x82252878, caller, resource, "guest geometry resource");
    DarkRecomp::Native::StoredUpload upload;
    if (DarkRecomp::Native::enginePreviewEnabled()) {
        try { upload = DarkRecomp::Native::storedGeometryCache().begin(base, resource); }
        catch (...) { upload.failed = true; }
    }
    ScopedPointer<DarkRecomp::Native::StoredUpload> scope(preparingGeometry, &upload);
    {
        // Separate original conversion/allocation/provider work from the
        // native observer's cache capture and publication on this same call.
        DarkRecomp::Native::StallProfiler::Scope stallOriginal(DarkRecomp::Native::StallProfiler::Section::Guest,
            "sub_82252878 original preparation", 0x82252878, caller, resource, "guest geometry resource");
        __imp__sub_82252878(ctx, base);
    }
    if (upload.geometry) DarkRecomp::Native::storedGeometryCache().finish(std::move(upload), base);
}
// The original stored preparation can spend time in its graphics heap/holder
// helpers before it reaches the converted vertex/index observers. Observe
// those helpers only inside this preparation, preserving every original call
// and register effect; unrelated allocator calls keep their original path.
#define PROFILE_STORED_HELPER(address) \
    extern "C" PPC_FUNC(__imp__sub_##address); \
    PPC_FUNC(sub_##address) { \
        if (preparingGeometry) { \
            DarkRecomp::Native::StallProfiler::Scope stallHelper( \
                DarkRecomp::Native::StallProfiler::Section::Guest, "stored helper sub_" #address, \
                0x##address, uint32_t(ctx.lr), ctx.r3.u32, "guest graphics heap or holder"); \
            __imp__sub_##address(ctx, base); \
        } else __imp__sub_##address(ctx, base); \
    }
PROFILE_STORED_HELPER(8225FDA0)
PROFILE_STORED_HELPER(8225F8D0)
PROFILE_STORED_HELPER(8225FF00)
PROFILE_STORED_HELPER(82250098)
PROFILE_STORED_HELPER(82253688)
#undef PROFILE_STORED_HELPER
// The original resource job wait can execute queued work while it waits.
// Keep the complete original path and attribute it as guest work, so a long
// producer frame identifies the job rather than resembling a passive wait.
extern "C" PPC_FUNC(__imp__sub_821F1548);
PPC_FUNC(sub_821F1548) {
    DarkRecomp::Native::StallProfiler::Scope stallJob(DarkRecomp::Native::StallProfiler::Section::Guest,
        "guest resource job wait/execute", 0x821F1548, uint32_t(ctx.lr), ctx.r3.u32, "guest resource job ID");
    __imp__sub_821F1548(ctx, base);
#if !defined(__APPLE__)
}
extern "C" PPC_FUNC(__imp__sub_822322A8);
PPC_FUNC(sub_822322A8) {
#if DARK_RUST_RESOURCE_WAIT
    std::optional<ResourceWaitScope> resourceWait;
    if (resourceWaitEnabled()) resourceWait.emplace(base);
#endif
    // One job per call: original busy-byte clear and lock release precede return.
    __imp__sub_822322A8(ctx, base);
#if DARK_RUST_RESOURCE_WAIT
    if (resourceWaitEnabled()) dark_resource_wait_notify();
#endif
#endif
}
extern "C" PPC_FUNC(__imp__sub_82232258);
PPC_FUNC(sub_82232258) {
    using DarkRecomp::Native::StallProfiler::Scope;
    using DarkRecomp::Native::StallProfiler::Section;
    ResourceJobSnapshot job;
    std::optional<Scope> dependency;
    if (DarkRecomp::Native::StallProfiler::enabled()) {
        uint8_t pointer[4];
        if (jobBytes(base, ctx.r4.u32, pointer, sizeof(pointer)))
            job = resourceJobSnapshot(base, jobWord(pointer));
        if (job.available && job.dependency != 0xffff)
            dependency.emplace(Section::Guest, "resource job execution dependency", 0x82232258,
                uint32_t(ctx.lr), job.dependency, "guest dependency job ID");
    }
    Scope execution(Section::Guest, resourceJobFunction(ctx.r3.u32), 0x82232258,
        uint32_t(ctx.lr), job.id, job.available ? "guest resource job ID" : nullptr);
    __imp__sub_82232258(ctx, base);
}
extern "C" PPC_FUNC(__imp__sub_82762328);
PPC_FUNC(sub_82762328) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_82762328", 0x82762328, uint32_t(ctx.lr));
    const bool observe = enabled.load(std::memory_order_relaxed) && uint32_t(ctx.lr) == 0x82252C84;
    const std::array<uint32_t, 8> args{ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32,
                                       ctx.r7.u32, ctx.r8.u32, ctx.r22.u32, uint32_t(ctx.lr)};
    static std::atomic<uint64_t> calls{0};
    const uint64_t call = observe ? ++calls : 0;
    if (observe) captureStoredUpload(call, args, base, false);
    __imp__sub_82762328(ctx, base);
    if (observe) captureStoredUpload(call, args, base, true);
    if (args[7] == 0x82252C84 && preparingGeometry && preparingGeometry->geometry &&
        preparingGeometry->geometry->address == args[6])
        DarkRecomp::Native::storedGeometryCache().vertices(*preparingGeometry, base,
            args[0], args[1], args[2], args[3], args[4]);
}
extern "C" PPC_FUNC(__imp__sub_82899BF0);
PPC_FUNC(sub_82899BF0) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::hot, DarkRecomp::Native::StallProfiler::Section::Guest, "sub_82899BF0", 0x82899BF0, uint32_t(ctx.lr));
    const bool stored = uint32_t(ctx.lr) == 0x82252DD4;
    const uint32_t destination = ctx.r3.u32, bytes = ctx.r5.u32, resource = ctx.r22.u32;
    __imp__sub_82899BF0(ctx, base);
    if (!stored) return;
    if (preparingGeometry && preparingGeometry->geometry && preparingGeometry->geometry->address == resource)
        DarkRecomp::Native::storedGeometryCache().indices(*preparingGeometry, base, destination,
            bytes % 6 ? 0 : bytes / 2, bytes / 2);
    static std::atomic<uint64_t> calls{0};
    if (enabled) captureStoredIndices(++calls, base, resource, destination, bytes % 6 ? 0 : bytes / 2, bytes / 2, 0x82252DD4);
}
extern "C" PPC_FUNC(__imp__sub_82765410);
PPC_FUNC(sub_82765410) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_82765410", 0x82765410, uint32_t(ctx.lr));
    const bool stored = uint32_t(ctx.lr) == 0x8225342C;
    const uint32_t destination = ctx.r4.u32, countAddress = ctx.r5.u32, resource = ctx.r22.u32;
    const uint32_t capacity = stored ? word(base, countAddress) : 0;
    __imp__sub_82765410(ctx, base);
    if (!stored) return;
    const uint32_t produced = word(base, countAddress);
    if (preparingGeometry && preparingGeometry->geometry && preparingGeometry->geometry->address == resource)
        DarkRecomp::Native::storedGeometryCache().indices(*preparingGeometry, base, destination, capacity, produced);
    static std::atomic<uint64_t> calls{0};
    if (enabled) captureStoredIndices(++calls, base, resource, destination, capacity, produced, 0x8225342C);
}
extern "C" PPC_FUNC(__imp__sub_8224A2E8);
extern "C" PPC_FUNC(__imp__sub_8224DAE0);
#if defined(__APPLE__)
PPC_FUNC(sub_8224DAE0) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::hot, DarkRecomp::Native::StallProfiler::Section::Guest, "sub_8224DAE0", 0x8224DAE0, uint32_t(ctx.lr));
    DarkRecomp::Native::EngineCpuScope profile(DarkRecomp::Native::EnginePhase::descriptor);
    DarkRecomp::Native::EngineDescriptorObservation observation;
    const bool observe = uint32_t(ctx.lr) == 0x82248E98 &&
        enabled &&
#else
__declspec(noinline) static void observeDescriptor8224DAE0(PPCContext& ctx, uint8_t* base) {
    DarkRecomp::Native::EngineDescriptorObservation observation;
    const bool observe = uint32_t(ctx.lr) == 0x82248E98 &&
#endif
        DarkRecomp::Native::beginEngineDescriptorObservation(base, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, observation);
    __imp__sub_8224DAE0(ctx, base);
    if (observe) {
        DarkRecomp::Native::finishEngineDescriptorObservation(base, observation);
        static std::atomic<uint64_t> calls{0};
        if (enabled) captureVertexPreparation(false, ++calls, base, observation.descriptorAddress, observation.expected,
            observation.comparison, observation.expected.textureReservation, 0, 0,
            observation.attributesAddress, observation.matricesAddress, observation.input.enabledCoordinates);
    }
}
#if defined(__APPLE__)
extern "C" PPC_FUNC(__imp__sub_8224A0A8);
PPC_FUNC(sub_8224A0A8) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::hot, DarkRecomp::Native::StallProfiler::Section::Guest, "sub_8224A0A8", 0x8224A0A8, uint32_t(ctx.lr));
    DarkRecomp::Native::EngineCpuScope profile(DarkRecomp::Native::EnginePhase::conversion);
    DarkRecomp::Native::EngineConversionObservation observation;
    const bool observe = uint32_t(ctx.lr) == 0x822490B8 &&
        enabled &&
#else
PPC_FUNC(sub_8224DAE0) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::hot, DarkRecomp::Native::StallProfiler::Section::Guest, "sub_8224DAE0", 0x8224DAE0, uint32_t(ctx.lr));
    DarkRecomp::Native::EngineCpuScope profile(DarkRecomp::Native::EnginePhase::descriptor);
    if (enabled.load(std::memory_order_relaxed)) [[unlikely]] {
        observeDescriptor8224DAE0(ctx, base);
        return;
    }
    __imp__sub_8224DAE0(ctx, base);
}
extern "C" PPC_FUNC(__imp__sub_8224A0A8);
__declspec(noinline) static void observeConversion8224A0A8(PPCContext& ctx, uint8_t* base) {
    DarkRecomp::Native::EngineConversionObservation observation;
    const bool observe = uint32_t(ctx.lr) == 0x822490B8 &&
#endif
        DarkRecomp::Native::beginEngineConversionObservation(base, ctx.r3.u32, ctx.r4.u32, ctx.r6.u32, observation);
    __imp__sub_8224A0A8(ctx, base);
    if (observe) {
        DarkRecomp::Native::finishEngineConversionObservation(base, ctx.r3.u32, observation);
        static std::atomic<uint64_t> calls{0};
        if (enabled) captureVertexPreparation(true, ++calls, base, observation.descriptorAddress, observation.constants.descriptor,
            observation.comparison, observation.constants.vectorCount, observation.sourceAddress, observation.deviceAddress);
    }
}
#if defined(__APPLE__)
PPC_FUNC(sub_8224A2E8) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::hot, DarkRecomp::Native::StallProfiler::Section::Guest, "sub_8224A2E8", 0x8224A2E8, uint32_t(ctx.lr));
    DarkRecomp::Native::EngineCpuScope profile(DarkRecomp::Native::EnginePhase::textures);
    // Direct engine preparation boundary. The original still performs all
    // descriptor/device writes exactly once; host observation is read-only.
    DarkRecomp::Native::EngineTextureObservation observation;
    const bool observe = uint32_t(ctx.lr) == 0x822490D4 &&
        enabled &&
#else
PPC_FUNC(sub_8224A0A8) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::hot, DarkRecomp::Native::StallProfiler::Section::Guest, "sub_8224A0A8", 0x8224A0A8, uint32_t(ctx.lr));
    DarkRecomp::Native::EngineCpuScope profile(DarkRecomp::Native::EnginePhase::conversion);
    if (enabled.load(std::memory_order_relaxed)) [[unlikely]] {
        observeConversion8224A0A8(ctx, base);
        return;
    }
    __imp__sub_8224A0A8(ctx, base);
}
__declspec(noinline) static void observeTextures8224A2E8(PPCContext& ctx, uint8_t* base) {
    DarkRecomp::Native::EngineTextureObservation observation;
    const bool observe = uint32_t(ctx.lr) == 0x822490D4 &&
#endif
        DarkRecomp::Native::beginEngineTextureObservation(base, ctx.r3.u32, ctx.r4.u32, ctx.r6.u32, ctx.r7.u32, observation);
    __imp__sub_8224A2E8(ctx, base);
    if (observe) {
        DarkRecomp::Native::finishEngineTextureObservation(base, ctx.r3.u32, observation);
        static std::atomic<uint64_t> calls{0};
        if (enabled) captureTextureConstants(++calls, base, observation);
    }
}
#if !defined(__APPLE__)
PPC_FUNC(sub_8224A2E8) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::hot, DarkRecomp::Native::StallProfiler::Section::Guest, "sub_8224A2E8", 0x8224A2E8, uint32_t(ctx.lr));
    DarkRecomp::Native::EngineCpuScope profile(DarkRecomp::Native::EnginePhase::textures);
    // Direct engine preparation boundary. The original still performs all
    // descriptor/device writes exactly once; host observation is read-only.
    if (enabled.load(std::memory_order_relaxed)) [[unlikely]] {
        observeTextures8224A2E8(ctx, base);
        return;
    }
    __imp__sub_8224A2E8(ctx, base);
}
// The original indexed draw is not run in preview play (DARK_SKIP_XBOX_DRAW=0
// runs it again). After the observations below, all that call still does is
// flush the device's dirty state into the Xbox command stream and append the
// draw packet. This port never reads that stream, and all five callers ignore
// the result. An audit of every device and render-context word across 6.8
// million original draws (village route) found the call changes only: the
// dirty masks (device+0..39), which then stay set until the next original
// flush (clear, resolve, non-indexed draw); command-buffer bookkeeping
// (+48..56, +10908, +13224..13360, +14892..14908); and values the flush
// derives from the bound programs and depth state and that only the flush
// paths consume (+10528..10536, +10560 low bits, +10580, flag bytes
// +10941/10942, +11824). None of it is state the native capture reads.
// Renderer tracing and non-preview runs always keep the original call.
static const bool skipXboxDraw = [] {
    const char* value = std::getenv("DARK_SKIP_XBOX_DRAW");
    return !value || *value != '0';
}();
#endif
extern "C" PPC_FUNC(__imp__sub_82868FE8);
PPC_FUNC(sub_82868FE8) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::hot, DarkRecomp::Native::StallProfiler::Section::Guest, "sub_82868FE8", 0x82868FE8, uint32_t(ctx.lr));
    DarkRecomp::Native::EngineCpuScope profile(DarkRecomp::Native::EnginePhase::indexed);
#if defined(__APPLE__)
    const bool storedShape = drawingGeometry && drawingGeometry->matches(uint32_t(ctx.lr),
        ctx.r4.u32,ctx.r5.u32,ctx.r6.u32,ctx.r7.u32);
    // Count the real SDK draw intent before any native geometry/binding
    // snapshot. Unknown call shapes cannot disappear from completeness proof.
    DarkRecomp::Native::PreviewCaptureScope source(DarkRecomp::Native::enginePreviewEnabled() &&
        (DarkRecomp::Native::previewWorldActive() || storedShape),
        DarkRecomp::Native::FrameIntegrityReason::unsupported,{&ctx,base,ctx.r3.u32,RenderWitness::Kind::draw});
    if(!source.captureAllowed()){__imp__sub_82868FE8(ctx,base);return;}
    if (!ctx.r7.u32) source.empty();
    captureWorldBoundary(0x82868FE8,ctx,base);
    if (ctx.r7.u32 && uint32_t(ctx.lr)==0x8225DD38 && ctx.r4.u32==4 && !ctx.r5.u32) {
        const auto mode=_mm_getcsr();
        DarkRecomp::Native::previewObserveImmediateWorld(base,ctx.r3.u32,ctx.r30.u32,ctx.r7.u32,&source);
        _mm_setcsr(mode);
    }
    if(ctx.r7.u32 && drawingDecodedGeometry && uint32_t(ctx.lr)==0x8225E200) {
#else
    captureWorldBoundary(0x82868FE8,ctx,base);
    if (uint32_t(ctx.lr)==0x8225DD38 && ctx.r4.u32==4 && !ctx.r5.u32) {
        const auto mode=_mm_getcsr();
        DarkRecomp::Native::previewObserveImmediateWorld(base,ctx.r3.u32,ctx.r30.u32,ctx.r7.u32);
        _mm_setcsr(mode);
    }
    if(drawingDecodedGeometry && uint32_t(ctx.lr)==0x8225E200) {
#endif
        const auto indices=drawingDecodedGeometry->consume(uint32_t(ctx.lr),ctx.r4.u32,
            ctx.r5.u32,ctx.r6.u32,ctx.r7.u32);
        if(indices) {
            const auto mode=_mm_getcsr();
#if defined(__APPLE__)
            DarkRecomp::Native::previewObserveImmediateWorld(base,ctx.r3.u32,indices,ctx.r7.u32,&source);
#else
            DarkRecomp::Native::previewObserveImmediateWorld(base,ctx.r3.u32,indices,ctx.r7.u32);
#endif
            _mm_setcsr(mode);
        }
    }
    // Observe the engine's actual indexed call, after its early-out checks
    // and buffer binding. This does not interpret the Xbox command stream.
#if defined(__APPLE__)
    if (ctx.r7.u32 && storedShape) {
        DarkRecomp::Native::StoredDraw owned;
        const uint32_t device = ctx.r3.u32;
        if (DarkRecomp::Native::enginePreviewEnabled() && !word(base, renderContext + 16512) &&
            word(base, renderContext + 16532) == drawingGeometry->vertices && device &&
            word(base, renderContext + 15748) == device && uint64_t(device) + 12432 <= 0x100000000ull) {
            // 82868FE8 consumes the buffer bound at device+12428. Match
            // that object as well as the resource ID preserved at entry.
            try {
#if defined(__APPLE__)
                if (DarkMacStoredDrawIntoEnabled())
                    drawingGeometry->resolveInto(DarkRecomp::Native::storedGeometryCache(),base,uint32_t(ctx.lr),
                        ctx.r4.u32,ctx.r5.u32,ctx.r6.u32,ctx.r7.u32,word(base,renderContext+16532),word(base,device+12428),owned);
                else
#endif
                    owned = drawingGeometry->resolve(DarkRecomp::Native::storedGeometryCache(),base,uint32_t(ctx.lr),
                        ctx.r4.u32,ctx.r5.u32,ctx.r6.u32,ctx.r7.u32,word(base,renderContext+16532),word(base,device+12428));
            } catch (...) {}
            if (owned) {
                DarkRecomp::Native::EngineTransformSnapshot transform;
                if (enabled && DarkRecomp::Native::snapshotEngineTransforms(base, transform)) owned.transforms = transform;
                DarkRecomp::Native::captureEngineVertexBindings(base,owned.vertexBindings);
            }
        }
        static std::atomic<uint64_t> calls{0};
        if (enabled) {
            auto request=*drawingGeometry;request.triangles=ctx.r7.u32/3;
            captureStoredDraw(++calls, base, request, owned);
        }
        if (owned) {
            const auto floatingPointMode=_mm_getcsr();
            DarkRecomp::Native::previewObserveWorld(base,std::move(owned),&source);
            _mm_setcsr(floatingPointMode);
        } else source.rejected(DarkRecomp::Native::FrameIntegrityReason::capture);
#else
    if (drawingGeometry && drawingGeometry->matches(uint32_t(ctx.lr),ctx.r4.u32,ctx.r5.u32,ctx.r6.u32,ctx.r7.u32)) {
        const uint32_t device = ctx.r3.u32;
        if (!enabled && DarkRecomp::Native::nativeLayerMode() != DarkRecomp::Native::NativeLayerMode::off &&
            DarkRecomp::Native::enginePreviewEnabled() && !word(base, renderContext + 16512) &&
            word(base, renderContext + 16532) == drawingGeometry->vertices && device &&
            word(base, renderContext + 15748) == device && uint64_t(device) + 12432 <= 0x100000000ull) {
            const auto floatingPointMode=_mm_getcsr();
            if (DarkRecomp::Native::nativeLayerMode() == DarkRecomp::Native::NativeLayerMode::on) {
                const bool absorbed = DarkRecomp::Native::screenFogAbsorb(base,drawingGeometry->vertices,drawingGeometry->indices,ctx.r6.u32,ctx.r7.u32);
                DarkRecomp::Native::screenFogEmitterObserved(absorbed);
                if (absorbed) {
                    _mm_setcsr(floatingPointMode);
                    return;
                }
            }
            DarkRecomp::Native::nativeLayerObserveStoredDraw(base,*drawingGeometry,uint32_t(ctx.lr),
                ctx.r4.u32,ctx.r5.u32,ctx.r6.u32,ctx.r7.u32,word(base,renderContext+16532),word(base,device+12428));
            _mm_setcsr(floatingPointMode);
        } else {
            DarkRecomp::Native::StoredDraw owned;
            if (DarkRecomp::Native::enginePreviewEnabled() && !word(base, renderContext + 16512) &&
                word(base, renderContext + 16532) == drawingGeometry->vertices && device &&
                word(base, renderContext + 15748) == device && uint64_t(device) + 12432 <= 0x100000000ull) {
                try { owned = drawingGeometry->resolve(DarkRecomp::Native::storedGeometryCache(),base,uint32_t(ctx.lr),
                    ctx.r4.u32,ctx.r5.u32,ctx.r6.u32,ctx.r7.u32,word(base,renderContext+16532),word(base,device+12428)); } catch (...) {}
                if (owned) {
                    DarkRecomp::Native::EngineTransformSnapshot transform;
                    if (enabled && DarkRecomp::Native::snapshotEngineTransforms(base, transform)) owned.transforms = transform;
                    DarkRecomp::Native::captureEngineVertexBindings(base,owned.vertexBindings);
                }
            }
            static std::atomic<uint64_t> calls{0};
            if (enabled) {
                auto request=*drawingGeometry;request.triangles=ctx.r7.u32/3;
                captureStoredDraw(++calls, base, request, owned);
            }
            if (owned) {
                const auto floatingPointMode=_mm_getcsr();
                DarkRecomp::Native::previewObserveWorld(base,std::move(owned));
                _mm_setcsr(floatingPointMode);
            }
        }
#endif
    }
    // Task-59 bounded alternate-call evidence (profile-only). An indexed call
    // carrying a smoke tex0 (slot 0 id 1477/1371) that matches NEITHER the
    // immediate hook above NOR the stored hook above takes an unobserved
    // path. Log raw registers verbatim (meanings are shape-dependent; nothing
    // is interpreted): first occurrence per (caller,primitive,flag)
    // signature, 32 records total. Integer guest reads only, guest ABI and
    // host FP state preserved, original executes exactly once below.
    if(DarkRecomp::Native::profileEngineCpu) {
        const auto mode=_mm_getcsr();
        const uint32_t caller=uint32_t(ctx.lr);
        const bool immediateShape=(caller==0x8225DD38 && ctx.r4.u32==4 && !ctx.r5.u32);
        const bool storedShape=drawingGeometry && drawingGeometry->matches(caller,ctx.r4.u32,ctx.r5.u32,ctx.r6.u32,ctx.r7.u32);
        if(!immediateShape && !storedShape) {
            const uint32_t tex0=word(base,renderContext+16904)>>16;
            if(tex0==1477 || tex0==1371) {
                struct Signature {uint32_t caller=0,r4=0,r5=0,tex0=0;};
                static std::array<Signature,32> seen{};
                static unsigned used=0;
                // Dedicated mutex: the 32-record global bound must hold across
                // threads without multiplying per thread. Publication and
                // classification happen under one guard; the path is rare.
                static std::mutex alternateCallMutex;
                const Signature key{caller,ctx.r4.u32,ctx.r5.u32,tex0};
                std::lock_guard<std::mutex> alternateLock(alternateCallMutex);
                bool fresh=true;
                for(unsigned i=0;i<used;++i)
                    if(seen[i].caller==key.caller && seen[i].r4==key.r4 && seen[i].r5==key.r5 &&
                        seen[i].tex0==key.tex0){fresh=false;break;}
                if(fresh && used<seen.size()) {
                    seen[used]=key;
                    ++used;
                    // Candidate descriptor/bound words, verbatim (0 when
                    // unreadable); register meanings stay shape-dependent.
                    // The 4-byte bound read must fit the 32-bit space.
                    const uint32_t state0=word(base,renderContext+16512);
                    const uint64_t boundAddress=uint64_t(ctx.r3.u32)+12452;
                    const uint32_t boundW=boundAddress<=0xFFFFFFFCull?word(base,uint32_t(boundAddress)):0;
                    std::fprintf(stderr,"[AlternateIndexedCall] caller=%08X r3=%08X r4=%u r5=%u r6=%08X r7=%u r30=%08X tex0=%u state0=%08X boundW=%08X\n",
                        caller,ctx.r3.u32,ctx.r4.u32,ctx.r5.u32,ctx.r6.u32,ctx.r7.u32,ctx.r30.u32,tex0,state0,boundW);
                }
            }
        }
        _mm_setcsr(mode);
    }
#if defined(__APPLE__)
    // Finish before returning to guest execution, which can reach a frame
    // boundary. No successful draw remains outstanding at part.last.
    if (!ctx.r7.u32) source.empty();
    source.finish();
#else
    if (skipXboxDraw && !enabled && DarkRecomp::Native::enginePreviewEnabled()) return;
#endif
    __imp__sub_82868FE8(ctx, base);
}
extern "C" PPC_FUNC(__imp__sub_828630D8);
PPC_FUNC(sub_828630D8) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_828630D8", 0x828630D8, uint32_t(ctx.lr));
    captureWorldBoundary(0x828630D8,ctx,base);
    // The original constructs omitted rectangles, intersects viewport/scissor,
    // and rejects empty regions. Capture at its completed clipping boundary.
    const bool observe=DarkRecomp::Native::enginePreviewEnabled() &&
        (uint32_t(ctx.lr)==0x822419E8 || uint32_t(ctx.lr)==0x82239A00);
#if defined(__APPLE__)
    // The two proved callers publish only their completed nonempty clear at
    // the mid-hook. A new caller must not silently bypass source accounting.
    {
        DarkRecomp::Native::PreviewCaptureScope unknownClear(
            DarkRecomp::Native::enginePreviewEnabled() && DarkRecomp::Native::previewWorldActive() && !observe,
            DarkRecomp::Native::FrameIntegrityReason::capture,{&ctx,base,ctx.r3.u32,RenderWitness::Kind::clear});
        unknownClear.unknown(DarkRecomp::Native::FrameIntegrityReason::unsupported);
    }
#endif
    ScopedPointer<uint8_t> scope(clearingBase,observe?base:nullptr);
    __imp__sub_828630D8(ctx,base);
}
void ObserveEngineClearRegionMidAsmHook(PPCRegister& device,PPCRegister& flags,PPCRegister& color,
    PPCRegister& depth,PPCRegister& stencil,PPCRegister& left,PPCRegister& top,PPCRegister& right,PPCRegister& bottom) {
    if(!clearingBase)return;
    const auto mode=_mm_getcsr();
    DarkRecomp::Native::previewObserveClear(clearingBase,device.u32,flags.u32,color.u32,float(depth.f64),stencil.u32,
        {left.s32,top.s32,right.s32,bottom.s32});
    _mm_setcsr(mode);
}
extern "C" PPC_FUNC(__imp__sub_82865FD0);
PPC_FUNC(sub_82865FD0) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_82865FD0", 0x82865FD0, uint32_t(ctx.lr));
    captureWorldBoundary(0x82865FD0,ctx,base);
#if defined(__APPLE__)
    {
        // The stack argument is a capture read too; reserve observation before
        // evaluating it, without extending the lease across original code.
        DarkRecomp::Native::PreviewCaptureBoundary capture(DarkRecomp::Native::PreviewCaptureBoundaryKind::none);
        if(capture.captureAllowed()) {
            const auto mxcsr=_mm_getcsr();
            DarkRecomp::Native::previewObserveResolve(base,ctx.r3.u32,ctx.r4.u32,ctx.r5.u32,ctx.r6.u32,ctx.r7.u32,
                ctx.r10.u32,float(ctx.f1.f64),word(base,ctx.r1.u32+92),ctx.r9.u32,0);
            _mm_setcsr(mxcsr);
        }
    }
#else
    const auto mxcsr=_mm_getcsr();
    DarkRecomp::Native::previewObserveResolve(base,ctx.r3.u32,ctx.r4.u32,ctx.r5.u32,ctx.r6.u32,ctx.r7.u32,
        ctx.r10.u32,float(ctx.f1.f64),word(base,ctx.r1.u32+92),ctx.r9.u32,0);
    _mm_setcsr(mxcsr);
#endif
    __imp__sub_82865FD0(ctx,base);
}
extern "C" PPC_FUNC(__imp__sub_82867620);
// Original completed LUT emitters, after D3D's conversion for the display.
// Queue immutable state in command order, including menu/video-only frames.
extern "C" PPC_FUNC(__imp__sub_828709C0);
PPC_FUNC(sub_828709C0) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_828709C0", 0x828709C0, uint32_t(ctx.lr));
#if defined(__APPLE__)
    DarkRecomp::Native::previewObserveDisplayGamma(base,ctx.r4.u32,true,ctx.r3.u32);
#else
    DarkRecomp::Native::previewObserveDisplayGamma(base,ctx.r4.u32,true);
#endif
    __imp__sub_828709C0(ctx,base);
}
extern "C" PPC_FUNC(__imp__sub_828708E0);
PPC_FUNC(sub_828708E0) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_828708E0", 0x828708E0, uint32_t(ctx.lr));
#if defined(__APPLE__)
    DarkRecomp::Native::previewObserveDisplayGamma(base,ctx.r4.u32,false,ctx.r3.u32);
#else
    DarkRecomp::Native::previewObserveDisplayGamma(base,ctx.r4.u32,false);
#endif
    __imp__sub_828708E0(ctx,base);
}
PPC_FUNC(sub_82867620) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_82867620", 0x82867620, uint32_t(ctx.lr));
#if defined(__APPLE__)
    DarkRecomp::Native::PreviewCaptureBoundary boundary(DarkRecomp::Native::PreviewCaptureBoundaryKind::originalSdk);
    RenderWitness::SwapScope swap(ctx,base,ctx.r3.u32,ctx.r4.u32,ctx.lr,boundary.captureAllowed());
    if(boundary.captureAllowed())captureWorldBoundary(0x82867620,ctx,base);
    const auto mxcsr=_mm_getcsr();
    if(boundary.captureAllowed()&&DarkRecomp::Native::previewWorldActive()) {
        DarkRecomp::Native::previewObservePresent(base,ctx.r4.u32,ctx.r3.u32);
        DarkRecomp::Native::previewEndFrame(&boundary);
        swap.tailPublished();
        // World frames finish at the original SDK swap entry. Count this
        // producer stream separately from host presentation/queue retries.
        DarkRecomp::Native::StallProfiler::frameBoundary("guest");
    }
    _mm_setcsr(mxcsr);
    __imp__sub_82867620(ctx,base);
    bool published=false;
    const auto receipt=swap.finishNormal(ctx.r3.u64,published);
    boundary.returned(receipt,published);
#else
    captureWorldBoundary(0x82867620,ctx,base);
    const auto mxcsr=_mm_getcsr();
    if(DarkRecomp::Native::previewWorldActive()) {
        DarkRecomp::Native::previewObservePresent(base,ctx.r4.u32);
        DarkRecomp::Native::previewEndFrame();
        // World frames finish at the original SDK swap entry. Count this
        // producer stream separately from host presentation/queue retries.
        DarkRecomp::Native::StallProfiler::frameBoundary("guest"); DarkRecomp::Native::StallWatch::engineFrame();
    }
    _mm_setcsr(mxcsr);
    __imp__sub_82867620(ctx,base);
#endif
}
extern "C" PPC_FUNC(__imp__sub_82241A68);
PPC_FUNC(sub_82241A68) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_82241A68", 0x82241A68, uint32_t(ctx.lr));
    static std::atomic<uint64_t> calls{0};
    if (enabled) capture(0x82241A68, ++calls, ctx, base);
    // Before world submission takes over, the outer engine pageflip entry is
    // the existing frame terminator. This path also runs with preview disabled.
    // Boundaries are entry-to-entry: original pageflip/SDK waits remain counted.
#if defined(__APPLE__)
    const bool outerTerminator=!DarkRecomp::Native::previewWorldActive();
    DarkRecomp::Native::PreviewCaptureBoundary boundary(DarkRecomp::Native::PreviewCaptureBoundaryKind::outerPageFlip,outerTerminator);
    if(boundary.captureAllowed()&&outerTerminator) {
        DarkRecomp::Native::previewEndFrame(&boundary);
        DarkRecomp::Native::StallProfiler::frameBoundary("guest");
    }
    __imp__sub_82241A68(ctx, base);
    boundary.returned();
#else
    if(!DarkRecomp::Native::previewWorldActive()) {
        DarkRecomp::Native::previewEndFrame();
        DarkRecomp::Native::StallProfiler::frameBoundary("guest"); DarkRecomp::Native::StallWatch::engineFrame();
    }
    __imp__sub_82241A68(ctx, base);
#endif
}
TRACE_ORIGINAL(82241940)
TRACE_ORIGINAL(82247FE8)
// Original primary wrapper resolver used by both initial and incremental uploads.
static uint32_t uploadResource(uint8_t* base,uint32_t owner) {
    std::array<uint8_t,88> bytes{};
    if(!DarkRecomp::Native::copyRenderMemory(base,owner,bytes.data(),bytes.size()))return 0;
    auto be=[&](unsigned i){return uint32_t(bytes[i])<<24|uint32_t(bytes[i+1])<<16|uint32_t(bytes[i+2])<<8|bytes[i+3];};
    return be(84)?be(84):be(8)?owner+12:0;
}
struct ScopedImageUpload {
    uint32_t priorId=preparingTexture,priorFaces=preparingTextureFaces;
    DarkRecomp::Native::TextureUpload* prior=preparingImage;
    ScopedImageUpload(DarkRecomp::Native::TextureUpload& upload,unsigned faces) {
        preparingTexture=upload.id();preparingTextureFaces=faces;preparingImage=&upload;
    }
    ~ScopedImageUpload() {preparingTexture=priorId;preparingTextureFaces=priorFaces;preparingImage=prior;}
};
static void publishImageUpload(DarkRecomp::Native::TextureUpload& upload,uint8_t* base,uint32_t owner) {
    try {
        const auto resource=uploadResource(base,owner);
        if(auto image=upload.finish(resource))DarkRecomp::Native::previewPublishTexture(upload.id(),resource,std::move(image));
#if defined(__APPLE__)
        else {static std::atomic<unsigned> failures{};if(failures++<32)
            std::fprintf(stderr,"[EngineImageUpload] incomplete id=%u resource=%08X reason=%s\n",upload.id(),resource,upload.error()?upload.error():"missing completion");}
#else
        else {
            DarkRecomp::Native::previewTouchTextureGeneration(upload.id());
            static std::atomic<unsigned> failures{};
            if(failures++<32)
                std::fprintf(stderr,"[EngineImageUpload] incomplete id=%u resource=%08X reason=%s\n",upload.id(),resource,upload.error()?upload.error():"missing completion");
        }
#endif
    } catch(...) {}
}
// Direct refresh can overwrite pixels or recreate an embedded descriptor
// without entering the initial/incremental upload observers. Invalidate by ID
// before the original callback; queued commands retain their owned images.
extern "C" PPC_FUNC(__imp__sub_82256008);
PPC_FUNC(sub_82256008) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_82256008", 0x82256008, uint32_t(ctx.lr));
    if(DarkRecomp::Native::enginePreviewEnabled()) {
        std::array<uint8_t,2> id{};
        if(DarkRecomp::Native::copyRenderMemory(base,uint64_t(ctx.r3.u32)+168,id.data(),id.size()))
            DarkRecomp::Native::previewPrepareTexture(uint32_t(id[0])<<8|id[1]);
    }
    __imp__sub_82256008(ctx,base);
}
extern "C" PPC_FUNC(__imp__sub_82257450);
PPC_FUNC(sub_82257450) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_82257450", 0x82257450, uint32_t(ctx.lr));
    if (!enabled && !DarkRecomp::Native::enginePreviewEnabled()) { __imp__sub_82257450(ctx, base); return; }
    static std::atomic<uint64_t> calls{0};
    const uint32_t owner=ctx.r3.u32,metadata=word(base,owner+168);
    const unsigned faces=((metadata>>8)&255u)==1?6:1;
    DarkRecomp::Native::TextureUpload upload(metadata>>16,ctx.r10.u32,word(base,ctx.r1.u32+92),faces);
    ScopedImageUpload scope(upload,faces);
    DarkRecomp::Native::previewPrepareTexture(preparingTexture);
    capture(0x82257450, ++calls, ctx, base);
    __imp__sub_82257450(ctx, base);
    if(DarkRecomp::Native::enginePreviewEnabled())publishImageUpload(upload,base,owner);
}
extern "C" PPC_FUNC(__imp__sub_82258BA0);
PPC_FUNC(sub_82258BA0) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_82258BA0", 0x82258BA0, uint32_t(ctx.lr));
    if(!DarkRecomp::Native::enginePreviewEnabled()) {__imp__sub_82258BA0(ctx,base);return;}
    const uint32_t owner=ctx.r3.u32,metadata=word(base,owner+168),resource=uploadResource(base,owner);
    const unsigned faces=((metadata>>8)&255u)==1?6:1,count=ctx.r10.u32;
    if(!count) {__imp__sub_82258BA0(ctx,base);return;}
    const unsigned levels=((word(base,resource+44)>>6)&15)+1;
    std::shared_ptr<const DarkRecomp::ColorImage> seed;
    // The original caller supplies the previously skipped prefix length.
    // A CPU-cache eviction must not discard the untouched resident tail.
    if (count < levels) try {
#if defined(_WIN32)
        seed = DarkRecomp::Native::previewUploadSeed(metadata >> 16, resource);
#else
        seed = DarkRecomp::Native::previewCapturedTexture(metadata >> 16, resource);
#endif
        if (!seed) {
            auto tail = std::make_shared<DarkRecomp::ColorImage>();
            if (!DarkRecomp::Native::decodeWorldTextureImage(base, resource, *tail, count))
                seed = std::move(tail);
        }
    } catch (...) { /* Optional capture cannot prevent the original upload. */ }
    DarkRecomp::Native::TextureUpload upload(metadata>>16,levels,0,faces,std::move(seed),count);
    ScopedImageUpload scope(upload,faces);
    __imp__sub_82258BA0(ctx,base);
    publishImageUpload(upload,base,owner);
}
extern "C" PPC_FUNC(__imp__sub_828AE188);
PPC_FUNC(sub_828AE188) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_828AE188", 0x828AE188, uint32_t(ctx.lr));
    // Record owned CImage bytes before the original temporary endian swaps.
    // Offset queries also occur for skipped metadata, before the copy branch.
    const uint32_t caller=uint32_t(ctx.lr);
    if(preparingImage && DarkRecomp::Native::enginePreviewEnabled() && (caller==0x82257C18 || caller==0x82258F18)) {
        const auto mode=_mm_getcsr();
        const bool initial=caller==0x82257C18;
        preparingImage->record(base,ctx.r3.u32,ctx.r29.u32,initial?word(base,ctx.r1.u32+96):ctx.r14.u32,
            ctx.r5.u32,ctx.r4.u32,initial && word(base,ctx.r1.u32+132)!=0);
        _mm_setcsr(mode);
    }
    __imp__sub_828AE188(ctx,base);
}
extern "C" PPC_FUNC(__imp__sub_8226A7E0);
PPC_FUNC(sub_8226A7E0) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::hot, DarkRecomp::Native::StallProfiler::Section::Guest, "sub_8226A7E0", 0x8226A7E0, uint32_t(ctx.lr));
    const uint32_t caller=uint32_t(ctx.lr);
    const bool initial=caller==0x822581F0,incremental=caller==0x822594E0;
    auto* upload=preparingImage;
    const unsigned mip=upload && (initial || incremental)?word(base,ctx.r1.u32+(initial?120:100)):0;
    const unsigned face=upload && (initial || incremental)?word(base,ctx.r1.u32+(initial?104:112)):0;
    __imp__sub_8226A7E0(ctx,base);
    if(upload && (initial || incremental))upload->complete(mip,face);
}
struct PromptFetchScope {
    PromptFetchScope() { DarkRecomp::Native::previewBeginPromptCapture(0); }
    ~PromptFetchScope() { DarkRecomp::Native::previewEndPromptCapture(); }
};
// Final selector for VirtualXTC2: r3=container, r4=ACTUAL selected localId
// (after alternative-format selection), r5=mip; returns actual CImage.
// Bounded name is copied while the container is valid; fail closed. Unknown
// commits too so stale origins cannot survive and uploads demote.
extern "C" PPC_FUNC(__imp__sub_827A4130);
PPC_FUNC(sub_827A4130) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_827A4130", 0x827A4130, uint32_t(ctx.lr));
    const uint32_t container = ctx.r3.u32, actualIndex = ctx.r4.u32;
    __imp__sub_827A4130(ctx, base);
    const uint32_t image = ctx.r3.u32;
    notePromptResult(base, container, actualIndex, image, "XTC2");
}
// Older resolver: r3=container, r4=requested index; r3 returns selected index.
// Scoped capture for the 8279B6B0 path below; never used blindly elsewhere.
extern "C" PPC_FUNC(__imp__sub_8279A7A8);
PPC_FUNC(sub_8279A7A8) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_8279A7A8", 0x8279A7A8, uint32_t(ctx.lr));
    const uint32_t container = ctx.r3.u32;
    __imp__sub_8279A7A8(ctx, base);
    olderSelectedContainer = container;
    olderSelectedIndex = ctx.r3.u32;
    olderSelectedValid = true;
}
#if defined(__APPLE__)
#define TRACE_IMAGE_RETURN(address) \
    extern "C" PPC_FUNC(__imp__sub_##address); \
    PPC_FUNC(sub_##address) { \
        DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::hot, DarkRecomp::Native::StallProfiler::Section::Guest, "sub_" #address, 0x##address, uint32_t(ctx.lr)); \
        const uint32_t mip = ctx.r5.u32; \
        PromptFetchScope promptScope; \
        __imp__sub_##address(ctx, base); \
        static std::atomic<uint64_t> calls{0}; \
        if (enabled.load(std::memory_order_relaxed)) capture(0x##address, ++calls, ctx, base); \
        captureImage(0x##address, base, ctx.r3.u32, mip); \
        if (!preparingImage && preparingTextureFaces==1) DarkRecomp::Native::previewObserveImage(base, ctx.r3.u32, preparingTexture, mip); \
    }
#else
#define TRACE_IMAGE_RETURN(address) \
    extern "C" PPC_FUNC(__imp__sub_##address); \
    PPC_FUNC(sub_##address) { \
        DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_" #address, 0x##address, uint32_t(ctx.lr)); \
        const uint32_t mip = ctx.r5.u32; \
        PromptFetchScope promptScope; \
        __imp__sub_##address(ctx, base); \
        static std::atomic<uint64_t> calls{0}; \
        if (enabled.load(std::memory_order_relaxed)) capture(0x##address, ++calls, ctx, base); \
        captureImage(0x##address, base, ctx.r3.u32, mip); \
        if (!preparingImage && preparingTextureFaces==1) DarkRecomp::Native::previewObserveImage(base, ctx.r3.u32, preparingTexture, mip); \
    }
#endif
TRACE_IMAGE_RETURN(827A42D8)
TRACE_IMAGE_RETURN(827A4530)
extern "C" PPC_FUNC(__imp__sub_8279B6B0);
PPC_FUNC(sub_8279B6B0) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_8279B6B0", 0x8279B6B0, uint32_t(ctx.lr));
    const uint32_t container = ctx.r3.u32;
    const uint32_t mip = ctx.r5.u32;
    PromptFetchScope promptScope;
    olderSelectedValid = false;
    __imp__sub_8279B6B0(ctx, base);
    const uint32_t image = ctx.r3.u32;
    static std::atomic<uint64_t> calls{0};
    if (enabled) capture(0x8279B6B0, ++calls, ctx, base);
    captureImage(0x8279B6B0, base, image, mip);
    // Use the resolver's final selected index only when it belongs to this
    // container; requested r4 is NOT trusted after format selection. Unknown
    // commits invalidate stale origins and demote uploads via stickiness.
    if (olderSelectedValid && olderSelectedContainer == container) {
        const uint8_t origin = DarkRecomp::Prompts::resolveXtcOrigin(base, container, olderSelectedIndex);
        DarkRecomp::Native::previewCommitPromptOrigin(image, origin);
        if (preparingImage) preparingImage->notePromptOrigin(origin);
        DarkRecomp::Native::countPromptOriginAttempt(origin != 0);
        if (origin) {
            static std::atomic<unsigned> olderLogs{0};
            if (olderLogs++ < 8)
                std::fprintf(stderr, "[PromptOrigin] XTC container=%08X index=%u image=%08X origin=%u\n",
                    container, olderSelectedIndex, image, unsigned(origin));
        } else {
            static std::atomic<unsigned> olderRejects{0};
            if (olderRejects++ < 6)
                std::fprintf(stderr, "[PromptOriginReject] XTC/XTC container=%08X index=%u image=%08X\n",
                    container, olderSelectedIndex, image);
        }
    } else if (image) {
        // No valid resolver capture: explicitly invalidate so a reused image
        // address cannot inherit a previous fetch's origin.
        DarkRecomp::Native::previewCommitPromptOrigin(image, 0);
        if (preparingImage) preparingImage->notePromptOrigin(0);
        DarkRecomp::Native::countPromptOriginAttempt(false);
    }
    olderSelectedValid = false;
    if (!preparingImage && preparingTextureFaces==1) DarkRecomp::Native::previewObserveImage(base, image, preparingTexture, mip);
}

extern "C" PPC_FUNC(__imp__sub_8279DDC0);
PPC_FUNC(sub_8279DDC0) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_8279DDC0", 0x8279DDC0, uint32_t(ctx.lr));
    const uint32_t container = ctx.r3.u32, localId = ctx.r4.u32, request = ctx.r5.u32, caller = uint32_t(ctx.lr);
    __imp__sub_8279DDC0(ctx, base);
    DarkRecomp::Native::previewObserveVideo(base, container, localId);
    static std::atomic<uint64_t> calls{0};
    if (enabled) captureVideo(0x8279DDC0, ++calls, base, container, localId, request, caller);
}

extern "C" PPC_FUNC(__imp__sub_827A1990);
PPC_FUNC(sub_827A1990) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_827A1990", 0x827A1990, uint32_t(ctx.lr));
    const uint32_t container = ctx.r3.u32, localId = ctx.r4.u32, request = ctx.r5.u32, caller = uint32_t(ctx.lr);
    __imp__sub_827A1990(ctx, base);
    DarkRecomp::Native::previewObserveVideo(base, container, localId);
    static std::atomic<uint64_t> calls{0};
    if (enabled) captureVideo(0x827A1990, ++calls, base, container, localId, request, caller);
}

PPC_FUNC(sub_82793C48) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_82793C48", 0x82793C48, uint32_t(ctx.lr));
    const uint32_t output=ctx.r3.u32,device=ctx.r4.u32,x=ctx.r5.u32,y=ctx.r6.u32,caller=uint32_t(ctx.lr);
    __imp__sub_82793C48(ctx,base);
    if(!enabled.load(std::memory_order_relaxed))return;
    const auto mode=_mm_getcsr();
    static std::atomic<unsigned> reports{};
    if(reports.fetch_add(1,std::memory_order_relaxed)<64) {
        const auto target=word(base,device+8),vtable=word(base,target);
        std::fprintf(stderr,"[InputGuestAxis] caller=%08X device=%08X input=%u,%u converted=%d,%d target=%08X press=%08X release=%08X tag=%u\n",
                     caller,device,x,y,int32_t(word(base,output)),int32_t(word(base,output+4)),
                     target,word(base,vtable+48),word(base,vtable+52),word(base,device+20));
    }
    _mm_setcsr(mode);
}
extern "C" PPC_FUNC(__imp__sub_828AAAB8);
PPC_FUNC(sub_828AAAB8) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_828AAAB8", 0x828AAAB8, uint32_t(ctx.lr));
    const uint32_t user=ctx.r3.u32,output=ctx.r4.u32,caller=uint32_t(ctx.lr);
    __imp__sub_828AAAB8(ctx,base);
    if(!enabled.load(std::memory_order_relaxed) || ctx.r3.u32)return;
    const auto mode=_mm_getcsr();
    const auto right=word(base,output+12);
    static thread_local uint32_t previous=0;
    if(right!=previous) {
        previous=right;
        static std::atomic<unsigned> reports{};
        if(reports.fetch_add(1,std::memory_order_relaxed)<64)
            std::fprintf(stderr,"[InputGuestState] caller=%08X user=%u packet=%u right=%d,%d\n",
                         caller,user,word(base,output),int16_t(right>>16),int16_t(right));
    }
    _mm_setcsr(mode);
}

// Observe original free/ready-list transfers, without changing their event,
// lock, register, or list behavior. Paired records expose a blocked original.
#if defined(__APPLE__)
#define TRACE_FRAME_QUEUE(address,takesFrame) \
    extern "C" PPC_FUNC(__imp__sub_##address); \
    PPC_FUNC(sub_##address) { \
        DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::hot, DarkRecomp::Native::StallProfiler::Section::Guest, "sub_" #address, 0x##address, uint32_t(ctx.lr)); \
        const auto mode=_mm_getcsr(); \
        const uint32_t manager=ctx.r3.u32,frame=takesFrame?0:ctx.r4.u32,caller=uint32_t(ctx.lr); \
        const auto sequence=sampleFrameQueue(0x##address,caller); \
        captureFrameQueue(sequence,0x##address,false,manager,frame,caller,ctx,base); \
        _mm_setcsr(mode); \
        __imp__sub_##address(ctx,base); \
        captureFrameQueue(sequence,0x##address,true,manager,takesFrame?ctx.r3.u32:frame,caller,ctx,base); \
    }
#else
#define TRACE_FRAME_QUEUE(address,takesFrame) \
    extern "C" PPC_FUNC(__imp__sub_##address); \
    PPC_FUNC(sub_##address) { \
        DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_" #address, 0x##address, uint32_t(ctx.lr)); \
        const auto mode=_mm_getcsr(); \
        const uint32_t manager=ctx.r3.u32,frame=takesFrame?0:ctx.r4.u32,caller=uint32_t(ctx.lr); \
        const auto sequence=sampleFrameQueue(0x##address,caller); \
        captureFrameQueue(sequence,0x##address,false,manager,frame,caller,ctx,base); \
        _mm_setcsr(mode); \
        __imp__sub_##address(ctx,base); \
        captureFrameQueue(sequence,0x##address,true,manager,takesFrame?ctx.r3.u32:frame,caller,ctx,base); \
    }
#endif
TRACE_FRAME_QUEUE(825A3FD8,true)
TRACE_FRAME_QUEUE(825A43B0,true)
TRACE_FRAME_QUEUE(825A45A8,false)
TRACE_FRAME_QUEUE(825A46A0,false)
#if defined(__APPLE__)
#define TRACE_SCENE_GATE(address,frameReg) \
    extern "C" PPC_FUNC(__imp__sub_##address); \
    PPC_FUNC(sub_##address) { \
        DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::hot, DarkRecomp::Native::StallProfiler::Section::Guest, "sub_" #address, 0x##address, uint32_t(ctx.lr)); \
        const auto mode=_mm_getcsr();const uint32_t scene=ctx.r3.u32,frame=ctx.frameReg.u32; \
        const auto sequence=sampleFrameQueue(0x##address,uint32_t(ctx.lr)); \
        captureSceneGate(sequence,0x##address,false,scene,frame,ctx,base);_mm_setcsr(mode); \
        __imp__sub_##address(ctx,base); \
        captureSceneGate(sequence,0x##address,true,scene,frame,ctx,base); \
    }
#else
#define TRACE_SCENE_GATE(address,frameReg) \
    extern "C" PPC_FUNC(__imp__sub_##address); \
    PPC_FUNC(sub_##address) { \
        DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_" #address, 0x##address, uint32_t(ctx.lr)); \
        const auto mode=_mm_getcsr();const uint32_t scene=ctx.r3.u32,frame=ctx.frameReg.u32; \
        const auto sequence=sampleFrameQueue(0x##address,uint32_t(ctx.lr)); \
        captureSceneGate(sequence,0x##address,false,scene,frame,ctx,base);_mm_setcsr(mode); \
        __imp__sub_##address(ctx,base); \
        captureSceneGate(sequence,0x##address,true,scene,frame,ctx,base); \
    }
#endif
TRACE_SCENE_GATE(820C5548,r4)
TRACE_SCENE_GATE(820FADE8,r4)
TRACE_SCENE_GATE(820FACE0,r4)
TRACE_SCENE_GATE(820F9818,r4)
TRACE_SCENE_GATE(820C5618,r4)
TRACE_SCENE_GATE(820C4470,r5)
TRACE_SCENE_GATE(820FA490,r4)
#if defined(__APPLE__)
#define TRACE_CLIENT_GATE(address,hasFrame) \
    extern "C" PPC_FUNC(__imp__sub_##address); \
    PPC_FUNC(sub_##address) { \
        DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::hot, DarkRecomp::Native::StallProfiler::Section::Guest, "sub_" #address, 0x##address, uint32_t(ctx.lr)); \
        const auto mode=_mm_getcsr();const uint32_t client=ctx.r3.u32,frame=hasFrame?ctx.r4.u32:0; \
        const std::array<uint32_t,6> args{ctx.r3.u32,ctx.r4.u32,ctx.r5.u32,ctx.r6.u32,ctx.r7.u32,ctx.r8.u32}; \
        const auto sequence=sampleFrameQueue(0x##address,uint32_t(ctx.lr)); \
        captureClientGate(sequence,0x##address,false,client,frame,args,ctx,base);_mm_setcsr(mode); \
        __imp__sub_##address(ctx,base); \
        captureClientGate(sequence,0x##address,true,client,frame,args,ctx,base); \
    }
#else
#define TRACE_CLIENT_GATE(address,hasFrame) \
    extern "C" PPC_FUNC(__imp__sub_##address); \
    PPC_FUNC(sub_##address) { \
        DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_" #address, 0x##address, uint32_t(ctx.lr)); \
        const auto mode=_mm_getcsr();const uint32_t client=ctx.r3.u32,frame=hasFrame?ctx.r4.u32:0; \
        const std::array<uint32_t,6> args{ctx.r3.u32,ctx.r4.u32,ctx.r5.u32,ctx.r6.u32,ctx.r7.u32,ctx.r8.u32}; \
        const auto sequence=sampleFrameQueue(0x##address,uint32_t(ctx.lr)); \
        captureClientGate(sequence,0x##address,false,client,frame,args,ctx,base);_mm_setcsr(mode); \
        __imp__sub_##address(ctx,base); \
        captureClientGate(sequence,0x##address,true,client,frame,args,ctx,base); \
    }
#endif
TRACE_CLIENT_GATE(8249B238,true)
TRACE_CLIENT_GATE(8249A208,true)
TRACE_CLIENT_GATE(823F79C0,false)
// Original cinematic synchronization messages, bounded independently of frame
// sampling so a single readiness notification cannot disappear between frames.
void captureCinematicSync(uint64_t sequence,uint32_t function,bool returned,uint32_t object,
                          const std::array<uint32_t,12>& message,uint32_t caller,
                          PPCContext& ctx,uint8_t* base) noexcept {
    if(!sequence)return;
    const auto mode=_mm_getcsr();
    try {
        std::lock_guard lock(traceMutex);
        std::ostringstream out;
        out<<"{\"sequence\":"<<sequence<<",\"function\":"<<function<<",\"returned\":"<<(returned?"true":"false")
           <<",\"ms\":"<<(GetTickCount64()-epoch)<<",\"thread\":"<<GetCurrentThreadId()<<",\"object\":"<<object
           <<",\"caller\":"<<caller<<",\"result\":"<<ctx.r3.u32<<",\"message\":[";
        for(unsigned n=0;n<message.size();++n){if(n)out<<',';out<<message[n];}
        out<<"],\"words\":[";
        for(const auto offset:{0u,360u,364u,368u,592u,636u,640u,644u,648u,652u,656u,664u}) {
            if(offset)out<<',';out<<word(base,object+offset);
        }
        const auto events=word(base,object+664);
        out<<"],\"event_count\":"<<word(base,events+4)<<",\"stack_lr\":[";
        auto stack=ctx.r1.u32;
        for(unsigned n=0;n<16;++n) {
            const auto parent=word(base,stack);if(parent<=stack || uint64_t(parent)-stack>1024*1024)break;
            if(n)out<<',';out<<word(base,parent-8);stack=parent;
        }
        out<<"]}\n";
        std::ofstream file(traceDirectory/"cinematic-sync.jsonl",std::ios::binary|std::ios::app);file<<out.str();
    }catch(...){}
    _mm_setcsr(mode);
}
#if defined(__APPLE__)
#define TRACE_CINEMATIC_SYNC(address,isMessage) \
    extern "C" PPC_FUNC(__imp__sub_##address); \
    PPC_FUNC(sub_##address) { \
        DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::hot, DarkRecomp::Native::StallProfiler::Section::Guest, "sub_" #address, 0x##address, uint32_t(ctx.lr)); \
        const auto mode=_mm_getcsr();const uint32_t object=ctx.r3.u32,caller=uint32_t(ctx.lr); \
        static std::atomic<uint64_t> count{0}; \
        uint64_t sequence=enabled.load(std::memory_order_relaxed)?count.fetch_add(1,std::memory_order_relaxed)+1:0; \
        if(sequence>4096)sequence=0; \
        std::array<uint32_t,12> message{}; \
        if(sequence && isMessage)for(unsigned n=0;n<message.size();++n)message[n]=word(base,ctx.r4.u32+n*4); \
        captureCinematicSync(sequence,0x##address,false,object,message,caller,ctx,base);_mm_setcsr(mode); \
        __imp__sub_##address(ctx,base); \
        captureCinematicSync(sequence,0x##address,true,object,message,caller,ctx,base); \
    }
#else
#define TRACE_CINEMATIC_SYNC(address,isMessage) \
    extern "C" PPC_FUNC(__imp__sub_##address); \
    PPC_FUNC(sub_##address) { \
        DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_" #address, 0x##address, uint32_t(ctx.lr)); \
        const auto mode=_mm_getcsr();const uint32_t object=ctx.r3.u32,caller=uint32_t(ctx.lr); \
        static std::atomic<uint64_t> count{0}; \
        uint64_t sequence=enabled.load(std::memory_order_relaxed)?count.fetch_add(1,std::memory_order_relaxed)+1:0; \
        if(sequence>4096)sequence=0; \
        std::array<uint32_t,12> message{}; \
        if(sequence && isMessage)for(unsigned n=0;n<message.size();++n)message[n]=word(base,ctx.r4.u32+n*4); \
        captureCinematicSync(sequence,0x##address,false,object,message,caller,ctx,base);_mm_setcsr(mode); \
        __imp__sub_##address(ctx,base); \
        captureCinematicSync(sequence,0x##address,true,object,message,caller,ctx,base); \
    }
#endif
TRACE_CINEMATIC_SYNC(826EC0B8,true)
TRACE_CINEMATIC_SYNC(826EBEE8,false)
TRACE_CINEMATIC_SYNC(826EBCD0,false)
extern "C" PPC_FUNC(__imp__sub_827DA190);
PPC_FUNC(sub_827DA190) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Audio, "sub_827DA190", 0x827DA190, uint32_t(ctx.lr));
    auto* stats = DarkRecomp::Native::activeAudioRefill;
    DarkRecomp::Native::AudioRefillTimer timer(stats ? &stats->streamTicks : nullptr,
                                              stats ? &stats->maxStreamTicks : nullptr);
    const auto stream = ctx.r3.u32;
    const uint64_t before = stats ? PPC_LOAD_U64(stream + 152) : 0;
    if (!enabled.load(std::memory_order_relaxed)) {
        __imp__sub_827DA190(ctx,base);
        if (stats) {
            ++stats->streams;
            const uint64_t after = PPC_LOAD_U64(stream + 152);
            if (after >= before) stats->guestFrames += after - before;
            stats->unchangedStreams += after == before;
        }
        return;
    }
    const auto mode=_mm_getcsr();const auto object=ctx.r3.u32,node=word(base,object+36),id=word(base,node+64);
    const auto sequence=(enabled.load(std::memory_order_relaxed) && id>=35 && id<=39)
        ?sampleFrameQueue(0x827DA190,id):0;
    if(sequence)try {
        std::lock_guard lock(traceMutex);std::ostringstream out;
        out<<"{\"sequence\":"<<sequence<<",\"ms\":"<<(GetTickCount64()-epoch)<<",\"object\":"<<object<<",\"id\":"<<id
           <<",\"node\":"<<node<<",\"node_flags\":"<<word(base,node+72)<<",\"words\":[";
        for(unsigned n=0;n<80;++n){if(n)out<<',';out<<word(base,object+n*4);}
        const auto group=word(base,object+120),count=word(base,group),records=word(base,group+8);
        out<<"],\"group\":["<<group<<','<<count<<','<<word(base,group+4)<<','<<records<<"],\"records\":[";
        for(unsigned n=0;n<(std::min)(count,8u);++n) {
            if(n)out<<',';const auto record=records+n*96,context=word(base,record+64);
            out<<"{\"staged\":[";
            for(unsigned w=0;w<24;++w){if(w)out<<',';out<<word(base,record+w*4);}
            out<<"],\"live\":[";
            for(unsigned w=0;w<16;++w){if(w)out<<',';out<<word(base,context+w*4);}
            out<<"]}";
        }
        out<<"]}\n";
        std::ofstream file(traceDirectory/"cinematic-stream.jsonl",std::ios::binary|std::ios::app);file<<out.str();
    }catch(...){}
    _mm_setcsr(mode);__imp__sub_827DA190(ctx,base);
}
extern "C" PPC_FUNC(__imp__sub_82496BA0);
PPC_FUNC(sub_82496BA0) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_82496BA0", 0x82496BA0, uint32_t(ctx.lr));
    const auto mode=_mm_getcsr();const uint32_t client=ctx.r3.u32;
    const auto sequence=sampleFrameQueue(0x82496BA0,uint32_t(ctx.lr));
    if(sequence)try {
        std::lock_guard lock(traceMutex);
        const auto list=word(base,client+848),count=word(base,list+4),data=word(base,list+24);
        if(count) {
            const auto sound=word(base,client+784),vtable=word(base,sound);
            std::ostringstream out;
            out<<"{\"sequence\":"<<sequence<<",\"ms\":"<<(GetTickCount64()-epoch)<<",\"client\":"<<client
               <<",\"sound\":"<<sound<<",\"sound_vtable\":"<<vtable<<",\"sound_ready_function\":"<<word(base,vtable+132)
               <<",\"count\":"<<count<<",\"entries\":[";
            for(unsigned n=0;n<(std::min)(count,16u);++n) {
                if(n)out<<',';const auto entry=data+n*40;
                out<<"{\"id\":"<<word(base,entry)<<",\"ready\":"<<(word(base,entry+36)>>24)<<",\"arrays\":[";
                for(unsigned a=0;a<4;++a) {
                    if(a)out<<',';const auto array=word(base,entry+8+a*8),size=word(base,array+4),values=word(base,array+24);
                    out<<"{\"count\":"<<size<<",\"values\":[";
                    for(unsigned j=0;j<(std::min)(size,16u);++j){if(j)out<<',';out<<word(base,values+j*4);}
                    out<<"]}";
                }
                out<<"],\"animation_methods\":[";
                const auto array=word(base,entry+16),size=word(base,array+4),values=word(base,array+24);
                for(unsigned j=0;j<(std::min)(size,16u);++j) {
                    if(j)out<<',';const auto object=word(base,values+j*4),table=word(base,object);
                    out<<'['<<object<<','<<table<<','<<word(base,table+124)<<']';
                }
                out<<"]}";
            }
            out<<"]}\n";
            std::ofstream file(traceDirectory/"cinematic-pending.jsonl",std::ios::binary|std::ios::app);file<<out.str();
        }
    }catch(...){}
    _mm_setcsr(mode);__imp__sub_82496BA0(ctx,base);
}
extern "C" PPC_FUNC(__imp__sub_823075F8);
extern "C" PPC_FUNC(__imp__sub_827F15E0);
PPC_FUNC(sub_827F15E0) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Audio, "sub_827F15E0", 0x827F15E0, uint32_t(ctx.lr));
    const auto mode=_mm_getcsr();const auto sound=ctx.r3.u32,id=ctx.r4.u32,caller=uint32_t(ctx.lr);
    static std::atomic<uint32_t> count{0};
    const bool record=enabled.load(std::memory_order_relaxed) && caller==0x82496C5C && count.fetch_add(1)<1024;
    uint32_t node=0;std::array<uint32_t,24> words{};
    if(record) {
        node=word(base,sound+2564)&~1u;
        for(unsigned depth=0;node && depth<64;++depth) {
            const auto key=word(base,node+64);if(key==id)break;
            node=word(base,node+(key<id?4:0))&~1u;
        }
        if(node)for(unsigned n=0;n<words.size();++n)words[n]=word(base,node+n*4);
    }
    _mm_setcsr(mode);__imp__sub_827F15E0(ctx,base);
    if(!record)return;const auto originalMode=_mm_getcsr();
    try {
        std::lock_guard lock(traceMutex);
        std::ofstream file(traceDirectory/"cinematic-sound-ready.jsonl",std::ios::binary|std::ios::app);
        file<<"{\"ms\":"<<(GetTickCount64()-epoch)<<",\"sound\":"<<sound<<",\"id\":"<<id
            <<",\"result\":"<<ctx.r3.u32<<",\"node\":"<<node<<",\"words\":[";
        for(unsigned n=0;n<words.size();++n){if(n)file<<',';file<<words[n];}
        file<<"]}\n";
    }catch(...){}
    _mm_setcsr(originalMode);
}
PPC_FUNC(sub_823075F8) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_823075F8", 0x823075F8, uint32_t(ctx.lr));
    const auto mode=_mm_getcsr();
    const uint32_t state=ctx.r3.u32,tick=ctx.r4.u32,caller=uint32_t(ctx.lr);
    const double fraction=ctx.f1.f64;
    const auto sequence=sampleFrameQueue(0x823075F8,caller);
    std::array<uint32_t,4> values{};
    if(sequence)for(unsigned n=0;n<4;++n)values[n]=word(base,state+152+n*4);
    _mm_setcsr(mode);
    __imp__sub_823075F8(ctx,base);
    if(!sequence)return;
    const auto originalMode=_mm_getcsr();
    try {
        std::lock_guard lock(traceMutex);
        std::ofstream file(traceDirectory/"player-fade.jsonl",std::ios::binary|std::ios::app);
        file<<"{\"sequence\":"<<sequence<<",\"ms\":"<<(GetTickCount64()-epoch)<<",\"state\":"<<state
            <<",\"caller\":"<<caller<<",\"tick\":"<<tick<<",\"fraction\":"<<fraction
            <<",\"start_tick\":"<<values[0]<<",\"from_color\":"<<values[1]<<",\"to_color\":"<<values[2]
            <<",\"duration\":"<<int16_t(values[3]>>16)<<",\"result\":"<<ctx.r3.u32<<"}\n";
    }catch(...){}
    _mm_setcsr(originalMode);
}
extern "C" PPC_FUNC(__imp__sub_825A3298);
PPC_FUNC(sub_825A3298) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_825A3298", 0x825A3298, uint32_t(ctx.lr));
    const auto mode=_mm_getcsr();const uint32_t frame=ctx.r3.u32,caller=uint32_t(ctx.lr);
    const auto sequence=sampleFrameQueue(0x825A3298,caller);
    captureFrameQueue(sequence,0x825A3298,false,0,frame,caller,ctx,base);_mm_setcsr(mode);
    __imp__sub_825A3298(ctx,base);
    captureFrameQueue(sequence,0x825A3298,true,0,frame,caller,ctx,base);
}
// Original825E91D8 builds eight histogram callbacks. Their native GPU query
// results feed the original exposure calculation through825DD950's float array.
// Preserve the originals' allocator/query lifecycle and all PPC register effects.
extern "C" PPC_FUNC(__imp__sub_825DD940);
extern "C" PPC_FUNC(__imp__sub_825DD948);
extern "C" PPC_FUNC(__imp__sub_825DD950);
PPC_FUNC(sub_825DD940) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_825DD940", 0x825DD940, uint32_t(ctx.lr));
    const auto mode=_mm_getcsr();const auto id=word(base,ctx.r6.u32);
    _mm_setcsr(mode);__imp__sub_825DD940(ctx,base);
    const auto returnedMode=_mm_getcsr();
#if defined(__APPLE__)
    DarkRecomp::Native::previewBeginHistogram(id-0x80000000u,{&ctx,base,0,RenderWitness::Kind::query});
#else
    DarkRecomp::Native::previewBeginHistogram(id-0x80000000u);
#endif
    _mm_setcsr(returnedMode);
}
PPC_FUNC(sub_825DD948) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_825DD948", 0x825DD948, uint32_t(ctx.lr));
    __imp__sub_825DD948(ctx,base);const auto mode=_mm_getcsr();
#if defined(__APPLE__)
    DarkRecomp::Native::previewEndHistogram({&ctx,base,0,RenderWitness::Kind::query});_mm_setcsr(mode);
#else
    DarkRecomp::Native::previewEndHistogram();_mm_setcsr(mode);
#endif
}
PPC_FUNC(sub_825DD950) {
    DarkRecomp::Native::StallProfiler::Scope stallCall(DarkRecomp::Native::StallProfiler::Section::Guest, "sub_825DD950", 0x825DD950, uint32_t(ctx.lr));
    const auto mode=_mm_getcsr();const auto data=ctx.r6.u32;
    const auto first=word(base,data),count=word(base,data+4),output=word(base,data+8);
    _mm_setcsr(mode);__imp__sub_825DD950(ctx,base);
    const auto returnedMode=_mm_getcsr();
    if(first==0x80000000u && count==8 && output && uint64_t(output)+32<=0x100000000ull) {
        std::array<uint64_t,8> samples{};bool complete=true;
        for(unsigned i=0;i<8;++i)complete=DarkRecomp::Native::previewReadHistogram(i,samples[i]) && complete;
        if(complete) {
            static std::atomic<unsigned> reports{};const bool report=reports.fetch_add(1)<8;
            if(report)std::fprintf(stderr,"[EngineHistogram] originalFirst=%g nativeSamples=",std::bit_cast<float>(word(base,output)));
            for(unsigned i=0;i<8;++i) {
                PPC_STORE_U32(output+i*4,std::bit_cast<uint32_t>(float(samples[i])));
                if(report)std::fprintf(stderr,"%s%llu",i?",":"",static_cast<unsigned long long>(samples[i]));
            }
            if(report)std::fputc('\n',stderr);
        }
    }
    _mm_setcsr(returnedMode);
}

extern "C" PPC_FUNC(__imp__sub_827646F0);
// CXR_Model_Flare's original callback normalizes this count by its query
// patch area. Xbox GetData cannot measure the native depth buffer, so bracket
// the original colorless patch and publish the last completed GPU result.
// Keep the guest query lifecycle and register effects, including its fallback
// while the first asynchronous native measurement is still unavailable.
PPC_FUNC(sub_827646F0) {
    const uint32_t id=ctx.r4.u32;
    const auto originalMode=_mm_getcsr();
#if defined(__APPLE__)
    DarkRecomp::Native::previewBeginFlare(id,{&ctx,base,0,RenderWitness::Kind::query});_mm_setcsr(originalMode);
    __imp__sub_827646F0(ctx,base);
    const auto returnedMode=_mm_getcsr();
    DarkRecomp::Native::previewEndFlare({&ctx,base,0,RenderWitness::Kind::query});
#else
    DarkRecomp::Native::previewBeginFlare(id);_mm_setcsr(originalMode);
    __imp__sub_827646F0(ctx,base);
    const auto returnedMode=_mm_getcsr();
    DarkRecomp::Native::previewEndFlare();
#endif
    uint64_t samples=0;
    const bool measured=DarkRecomp::Native::previewReadFlare(id,samples);
    if(measured)ctx.f1.f64=double(float(samples));
    _mm_setcsr(returnedMode);
}
