#pragma once
#include "renderer/metal/engine_preview_metal.h"
#include "runtime/native/graphics_settings.h"
#include "runtime/native/frame_integrity.h"
#include "render_frame_metrics.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <vector>

#ifndef DARK_PGO_BUILD_MODE
#define DARK_PGO_BUILD_MODE "OFF"
#endif
#ifndef DARK_PGO_PROFILE_SHA256
#define DARK_PGO_PROFILE_SHA256 "none"
#endif
#ifndef DARK_PGO_BUILD_INSTRUMENTED
#define DARK_PGO_BUILD_INSTRUMENTED 0
#endif

namespace DarkRecomp {
// Count completed guest-frame handoffs, never repeated display copies. Detailed
// rows are opt-in and fully buffered so disk flushes cannot pace each frame.
class MacFrameMetrics {
public:
    using Clock = std::chrono::steady_clock;
    static double milliseconds(Clock::time_point start) {
        return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    }
private:
    FILE *file_ = nullptr;
    std::vector<char> buffer_;
    uint32_t width_, height_;
    const uint64_t integrityEpoch_ = Native::integrityCollectionEpoch();
    uint64_t frames_ = 0, worldFrames_ = 0, gameplayFrames_ = 0;
    Clock::time_point previous_{}, reportStart_ = Clock::now();
    bool havePrevious_ = false;
    static void stateLookup(FILE* file, const MetalStateLookupInfo& value) {
        std::fprintf(file, "\"state_lookup_cache\":{\"schema\":%u,\"requested\":%s,"
                          "\"depth_requests\":%llu,\"depth_hits\":%llu,\"depth_slow_requests\":%llu,"
                          "\"depth_confirmed_updates\":%llu,\"sampler_requests\":%llu,"
                          "\"sampler_primary_hits\":%llu,\"sampler_secondary_hits\":%llu,"
                          "\"sampler_slow_requests\":%llu,\"sampler_confirmed_updates\":%llu,"
                          "\"depth_last_applied_frame\":%llu,\"sampler_last_applied_frame\":%llu,"
                          "\"last_applied_frame\":%llu,\"completed_frames\":%llu,"
                          "\"encoding_frame\":%llu,\"frame_open\":%s}",
            value.schema, value.requested ? "true" : "false",
            RenderFrameMetrics::q(value.depthRequests), RenderFrameMetrics::q(value.depthHits),
            RenderFrameMetrics::q(value.depthSlowRequests), RenderFrameMetrics::q(value.depthConfirmedUpdates),
            RenderFrameMetrics::q(value.samplerRequests), RenderFrameMetrics::q(value.samplerPrimaryHits),
            RenderFrameMetrics::q(value.samplerSecondaryHits), RenderFrameMetrics::q(value.samplerSlowRequests),
            RenderFrameMetrics::q(value.samplerConfirmedUpdates), RenderFrameMetrics::q(value.depthLastAppliedFrame),
            RenderFrameMetrics::q(value.samplerLastAppliedFrame), RenderFrameMetrics::q(value.lastAppliedFrame),
            RenderFrameMetrics::q(value.completedFrames), RenderFrameMetrics::q(value.encodingFrame),
            value.frameOpen ? "true" : "false");
    }
    static void proof(FILE* file, const char* key, const Native::FrameIntegrityProof& value) {
        const auto& c = value.counts;
        std::fprintf(file, "\"%s\":{\"epoch\":%llu,\"frame_id\":%llu,\"known\":%s,\"sealed\":%s,"
                          "\"cancelled\":%s,\"complete\":%s,\"reasons\":%llu,\"counts\":{"
                          "\"attempted\":%llu,\"accepted\":%llu,\"safe_empty\":%llu,\"fallback\":%llu,"
                          "\"rejected\":%llu,\"unknown\":%llu,\"outstanding\":%llu}}",
            key, static_cast<unsigned long long>(value.epoch), static_cast<unsigned long long>(value.frameId),
            value.known ? "true" : "false", value.sealed ? "true" : "false", value.cancelled ? "true" : "false",
            value.complete() ? "true" : "false", static_cast<unsigned long long>(value.reasons),
            static_cast<unsigned long long>(c.attempted), static_cast<unsigned long long>(c.accepted),
            static_cast<unsigned long long>(c.safeEmpty), static_cast<unsigned long long>(c.fallback),
            static_cast<unsigned long long>(c.rejected), static_cast<unsigned long long>(c.unknown),
            static_cast<unsigned long long>(c.outstanding));
    }
public:
    MacFrameMetrics(const std::filesystem::path &path, uint32_t width, uint32_t height,
                    uint32_t scale, const Native::GraphicsSettings &settings, bool engineProfile,
                    const MetalDisplayPrecisionInfo &precision, const MetalStateLookupInfo &lookup)
        : width_(width), height_(height) {
        if (path.empty())
            return;
        size_t bufferMiB = 1;
        if (const char *value = std::getenv("DARK_MAC_FRAME_LOG_BUFFER_MIB"); value && *value) {
            if (std::strcmp(value, "16") == 0)
                bufferMiB = 16;
            else if (std::strcmp(value, "1") != 0)
                throw std::runtime_error("DARK_MAC_FRAME_LOG_BUFFER_MIB must be 1 or 16.");
        }
        buffer_.resize(bufferMiB * 1024 * 1024);
        file_ = std::fopen(path.c_str(), "wx");
        if (!file_)
            throw std::runtime_error("Cannot create new performance log: " + path.string());
        if (std::setvbuf(file_, buffer_.data(), _IOFBF, buffer_.size()) != 0) {
            std::fclose(file_);
            file_ = nullptr;
            throw std::runtime_error("Cannot configure performance log buffer: " + path.string());
        }
#if defined(DARK_NATIVE_INPUT_FINGERPRINT)
        constexpr const char *fingerprint = DARK_NATIVE_INPUT_FINGERPRINT;
#else
        constexpr const char *fingerprint = "unavailable";
#endif
        const auto requested = [](const char *name) {
            const char *value = std::getenv(name);
            return value && std::strcmp(value, "1") == 0 ? "true" : "false";
        };
        const auto gpuProfilingRequested = [] {
            const char *value = std::getenv("DARK_METAL_PROFILE_GPU");
            if (!value || !*value || *value == '-') return false;
            char *end = nullptr;
            const auto interval = std::strtoull(value, &end, 10);
            return interval > 0 && end && !*end;
        }();
        std::fprintf(file_, "{\"type\":\"run\",\"platform\":\"macos-arm64\","
                           "\"render_width\":%u,\"render_height\":%u,\"scale\":%u,"
                           "\"guest_width\":%u,\"guest_height\":%u,\"fps_limit\":%u,\"vsync\":%s,"
                           "\"engine_profile\":%s,\"source_fingerprint\":\"%s\",\"gameplay_gate\":\"guest_lifecycle_v2\","
                           "\"lifecycle_observation_scope\":\"guarded_packet_prewait_v1\","
                           "\"render_frame_gate\":\"original_sdk_render_v2\","
                           "\"frame_log_buffer\":{\"bytes\":%zu,\"setvbuf_succeeded\":true},"
                           "\"observer_system_fenv\":{\"schema\":1,\"requested\":%s,\"selected\":%s},"
                           "\"build_optimization\":{\"pgo_mode\":\"%s\",\"profile_sha256\":\"%s\",\"instrumented\":%s},"
                           "\"display_precision\":{\"mode\":\"%s\",\"target_format\":%u,\"calibrated_format\":%u},"
                           "\"frame_integrity_gate\":\"source_encode_v1\",\"integrity_epoch\":%llu,"
                           "\"experiments\":{\"native_rsq_requested\":%s,\"native_alpha_always_requested\":%s,"
                           "\"native_bc_requested\":%s,\"optimize_textures_requested\":%s,\"coalesce_queries_requested\":%s,"
                           "\"omit_unused_depth_requested\":%s,\"profile_geometry_requested\":%s,"
                           "\"inspect_requested\":%s,\"retain_depth_color_requested\":%s,\"contract_off_helpers_requested\":%s,"
                           "\"batch_guest_reads_requested\":%s,\"guest_read_span_cache_requested\":%s,"
                           "\"extra_metadata_leases_requested\":%s,\"calibration_dontcare_requested\":%s,"
                           "\"adjacent_clear_fusion_requested\":%s,\"stored_draw_into_requested\":%s,"
                           "\"thread_runtime_diagnostics_requested\":%s,\"frame_producer_qos_requested\":%s,"
                           "\"world_snapshot_cpu_requested\":%s,"
                           "\"main_world_cpu_requested\":%s,"
                           "\"missing_texture_trace_requested\":%s,"
                           "\"inactive_helper_binds_requested\":%s,"
                           "\"guest_thread_dispatch_trace_requested\":%s,"
                           "\"application_thread_qos_requested\":%s,"
                           "\"fixed_small_guest_copies_requested\":%s,\"cached_full_read_wrapper_requested\":%s,"
                           "\"vertex_constant_arena_requested\":%s,\"vertex_constant_arena_cache_requested\":%s,"
                           "\"compact_fragment_bank_requested\":%s,\"native_display_mrt_requested\":%s,"
                           "\"original10_display_mrt_requested\":%s,"
                           "\"present_blit_requested\":%s,"
                           "\"vertex_prefix64_requested\":%s,"
                           "\"vertex_prefix128_requested\":%s,"
                           "\"logical_bloom_dirty_requested\":%s,"
                           "\"display_fetch_requested\":%s,"
                           "\"preclear_stencil_discard_requested\":%s,"
                           "\"in_encoder_stencil_clear_requested\":%s,"
                           "\"in_encoder_partial_stencil_clear_requested\":%s,"
                           "\"render_thread_qos_requested\":%s,"
                           "\"sparse_world_bank_reset_requested\":%s,"
                           "\"world_control_block_cache_requested\":%s,"
                           "\"command_timeline_requested\":%s,"
                           "\"gpu_profiling_requested\":%s,\"trace_present_formats_requested\":%s},\"graphics\":{"
                           "\"fullscreen_requested\":%s,\"anisotropy_levels\":%u,\"bloom\":%s,\"motion_blur\":%s,\"antialiasing\":%u,\"brightness_percent\":%u},",
                     width, height, scale, width / scale, height / scale, settings.frameRateLimit,
                     settings.verticalSync ? "true" : "false", engineProfile ? "true" : "false", fingerprint,
                     buffer_.size(),
                     requested("DARK_MAC_OBSERVER_SYSTEM_FENV"),
                     Native::RenderFrameWitness::systemFenvEnabled() ? "true" : "false",
                     DARK_PGO_BUILD_MODE, DARK_PGO_PROFILE_SHA256,
                     DARK_PGO_BUILD_INSTRUMENTED ? "true" : "false",
                     precision.mode == MetalDisplayPrecision::Original10 ? "original10" : "compatibility8",
                     precision.targetFormat, precision.calibratedFormat,
                     static_cast<unsigned long long>(integrityEpoch_),
                     requested("DARK_METAL_NATIVE_RSQ"), requested("DARK_METAL_NATIVE_ALPHA_ALWAYS"),
                     requested("DARK_METAL_NATIVE_BC"), requested("DARK_METAL_OPTIMIZE_TEXTURES"),
                     requested("DARK_METAL_COALESCE_QUERIES"),
                     requested("DARK_METAL_OMIT_UNUSED_DEPTH"),
                     requested("DARK_METAL_PROFILE_GEOMETRY"),
                     requested("DARK_METAL_INSPECT"),
                     requested("DARK_METAL_RETAIN_DEPTH_COLOR"),
                     requested("DARK_METAL_CONTRACT_OFF_HELPERS"),
                     requested("DARK_MAC_BATCH_GUEST_READS"),
                     requested("DARK_MAC_GUEST_READ_SPAN_CACHE"),
                     requested("DARK_MAC_EXTRA_METADATA_LEASES"),
                     requested("DARK_METAL_CALIBRATION_DONTCARE"),
                     requested("DARK_METAL_ADJACENT_CLEAR_FUSION"),
                     requested("DARK_MAC_STORED_DRAW_INTO"),
                     requested("DARK_MAC_PROFILE_THREAD_RUNTIME"),
                     requested("DARK_MAC_FRAME_PRODUCER_QOS"),
                     requested("DARK_MAC_PROFILE_WORLD_SNAPSHOT_CPU"),
                     requested("DARK_MAC_PROFILE_MAIN_WORLD_CPU"),
                     requested("DARK_MAC_TRACE_MISSING_TEXTURE"),
                     requested("DARK_METAL_SKIP_INACTIVE_HELPER_BINDS"),
                     requested("DARK_MAC_TRACE_GUEST_THREAD_DISPATCH"),
                     requested("DARK_MAC_APPLICATION_THREAD_QOS"),
                     requested("DARK_MAC_FIXED_SMALL_GUEST_COPIES"),
                     requested("DARK_MAC_CACHED_FULL_READ_WRAPPER"),
                     requested("DARK_METAL_VERTEX_CONSTANT_ARENA"),
                     requested("DARK_METAL_VERTEX_CONSTANT_ARENA_CACHE"),
                     requested("DARK_METAL_COMPACT_FRAGMENT_BANK"),
                     requested("DARK_METAL_NATIVE_DISPLAY_MRT"),
                     requested("DARK_METAL_ORIGINAL10_DISPLAY_MRT"),
                     requested("DARK_METAL_PRESENT_BLIT"),
                     requested("DARK_METAL_VERTEX_PREFIX64"),
                     requested("DARK_METAL_VERTEX_PREFIX128"),
                     requested("DARK_METAL_LOGICAL_BLOOM_DIRTY"),
                     requested("DARK_METAL_DISPLAY_FETCH"),
                     requested("DARK_METAL_PRECLEAR_STENCIL_DISCARD"),
                     requested("DARK_METAL_IN_ENCODER_STENCIL_CLEAR"),
                     requested("DARK_METAL_IN_ENCODER_PARTIAL_STENCIL_CLEAR"),
                     requested("DARK_MAC_RENDER_THREAD_QOS"),
                     requested("DARK_MAC_SPARSE_WORLD_BANK_RESET"),
                     requested("DARK_MAC_WORLD_CONTROL_BLOCK_CACHE"),
                     requested("DARK_METAL_TRACE_COMMAND_TIMELINE"),
                     gpuProfilingRequested ? "true" : "false", requested("DARK_METAL_TRACE_PRESENT_FORMATS"),
                     settings.fullscreen ? "true" : "false",
                     settings.anisotropyLevels, settings.bloom ? "true" : "false", settings.motionBlur ? "true" : "false",
                     unsigned(settings.antialiasing), settings.brightnessPercent);
        stateLookup(file_, lookup);
        std::fputs("}\n", file_);
    }
    ~MacFrameMetrics() { finish(); }
    MacFrameMetrics(const MacFrameMetrics &) = delete;
    MacFrameMetrics &operator=(const MacFrameMetrics &) = delete;
    bool enabled() const { return file_ != nullptr; }
    void frame(uint64_t id, bool world, bool gui, bool gameplay, double pump, double queue, double render, double present,
               const MetalFrameTimings &metal, const Native::FrameLifecycle& lifecycle,
               const Native::FrameIntegrityProof& source, const Native::FrameIntegrityProof& encoded,
               bool lifecycleEligible, bool nativeUiSafe, const Native::RenderFrameWitness::SourceReceipt& renderSource,
               const EnginePreviewMetal& renderer) {
        ++frames_;
        worldFrames_ += world;
        gameplayFrames_ += gameplay;
        const auto now = Clock::now();
        const double interval = havePrevious_ ? std::chrono::duration<double, std::milli>(now - previous_).count() : 0;
        previous_ = now;
        havePrevious_ = true;
        if (!file_)
            return;
        const auto stamp = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
        std::fprintf(file_, "{\"type\":\"frame\",\"frame_id\":%llu,\"timestamp_ns\":%lld,"
                           "\"render_width\":%u,\"render_height\":%u,\"world\":%s,\"gui_active\":%s,\"gameplay\":%s,"
                           "\"lifecycle_eligible\":%s,\"elapsed_ms\":%.6f,"
                           "\"cpu_pump_ms\":%.6f,\"queue_wait_ms\":%.6f,\"cpu_render_ms\":%.6f,"
                           "\"present_ms\":%.6f,\"gpu_ms\":%.6f,\"completed_gpu_frame\":%llu,"
                           "\"gpu_wait_ms\":%.6f,\"drawable_wait_ms\":%.6f,\"gpu_completion_records_dropped\":%llu,"
                           "\"lifecycle_schema\":2,\"guest_frame_id\":%llu,\"lifecycle_known\":%s,"
                           "\"lifecycle_observation_scope_version\":%u,\"lifecycle_prewait_candidates_used\":%llu,"
                           "\"lifecycle_postwait_fallbacks\":%llu,\"lifecycle_postwait_fallback_reasons\":%llu,"
                           "\"lifecycle_first_sequence\":%llu,\"lifecycle_sequence\":%llu,"
                           "\"lifecycle_first_completed_sequence\":%llu,\"lifecycle_completed_sequence\":%llu,"
                           "\"lifecycle_application\":%u,\"lifecycle_client\":%u,\"lifecycle_player\":%u,"
                           "\"lifecycle_identity_consistent\":%s,\"lifecycle_update_fresh\":%s,\"lifecycle_updating\":%s,\"lifecycle_update_overlap\":%s,"
                           "\"lifecycle_preloading\":%s,\"lifecycle_pending_callback\":%s,"
                           "\"lifecycle_client_inactive\":%s,\"lifecycle_client_gui\":%s,\"lifecycle_client_gui_owner\":%s,"
                           "\"lifecycle_player_ready\":%s,\"lifecycle_crossed_blocked_update\":%s,"
                           "\"video_provenance_known\":%s,\"video_active\":%s,\"integrity_schema\":1,",
                     static_cast<unsigned long long>(id), static_cast<long long>(stamp), width_, height_,
                     world ? "true" : "false", gui ? "true" : "false", gameplay ? "true" : "false",
                     lifecycleEligible ? "true" : "false",
                     interval, pump, queue, render, present, metal.gpuMilliseconds,
                     static_cast<unsigned long long>(metal.completedFrameId), metal.cpuWaitMilliseconds,
                     metal.drawableWaitMilliseconds,
                     static_cast<unsigned long long>(metal.droppedCompletionRecords),
                     static_cast<unsigned long long>(lifecycle.frameId), lifecycle.known ? "true" : "false",
                     lifecycle.observationScopeVersion,
                     static_cast<unsigned long long>(lifecycle.preWaitCandidatesUsed),
                     static_cast<unsigned long long>(lifecycle.postWaitFallbacks),
                     static_cast<unsigned long long>(lifecycle.postWaitFallbackReasons),
                     static_cast<unsigned long long>(lifecycle.firstSequence),
                     static_cast<unsigned long long>(lifecycle.lastSequence),
                     static_cast<unsigned long long>(lifecycle.firstCompletedSequence),
                     static_cast<unsigned long long>(lifecycle.completedSequence),
                     lifecycle.application, lifecycle.client, lifecycle.localPlayerId,
                     lifecycle.identityConsistent ? "true" : "false", lifecycle.updateFresh ? "true" : "false",
                     lifecycle.updating ? "true" : "false",
                     lifecycle.overlappedUpdate ? "true" : "false",
                     lifecycle.preloading ? "true" : "false", lifecycle.pendingCallback ? "true" : "false",
                     lifecycle.clientInactive ? "true" : "false", lifecycle.clientGui ? "true" : "false",
                     lifecycle.clientGuiOwner ? "true" : "false", lifecycle.playerReady ? "true" : "false",
                     lifecycle.crossedBlockedUpdate ? "true" : "false",
                     lifecycle.videoProvenanceKnown ? "true" : "false", lifecycle.containsVideo ? "true" : "false");
        std::fprintf(file_, "\"integrity_epoch\":%llu,", static_cast<unsigned long long>(integrityEpoch_));
        proof(file_, "source_integrity", source);
        std::fputc(',', file_);
        proof(file_, "encode_integrity", encoded);
        std::fputc(',', file_);
        proof(file_, "completed_integrity", metal.completedIntegrity);
        std::fprintf(file_, ",\"native_ui_safe\":%s,\"source_render_witness\":", nativeUiSafe ? "true" : "false");
        RenderFrameMetrics::source(file_, renderSource.snapshot(), renderSource.observedParts());
        std::fputs(",\"render_lineage\":", file_);
        RenderFrameMetrics::lineage(file_, renderer.presentLineage());
        std::fprintf(file_, ",\"render_swap_receipts_dropped\":%llu",
            RenderFrameMetrics::q(Native::RenderFrameWitness::droppedBodyReceipts()));
        std::fprintf(file_, ",\"gpu_success\":%s,", metal.gpuSucceeded ? "true" : "false");
        stateLookup(file_, renderer.stateLookupInfo());
        std::fputs("}\n", file_);
    }
    void renderSwapReceipt(const Native::RenderFrameWitness::BodyReceipt& receipt) {
        if (file_) RenderFrameMetrics::body(file_, receipt);
    }
    void gpu(const MetalFrameTimings &metal) {
        if (!file_ || !metal.completedFrameId)
            return;
        const auto stamp = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
        std::fprintf(file_, "{\"type\":\"gpu\",\"frame_id\":%llu,\"timestamp_ns\":%lld,\"gpu_ms\":%.6f,"
                           "\"integrity_schema\":1,\"integrity_epoch\":%llu,\"gpu_success\":%s,",
                     static_cast<unsigned long long>(metal.completedFrameId), static_cast<long long>(stamp),
                     metal.gpuMilliseconds, static_cast<unsigned long long>(integrityEpoch_),
                     metal.gpuSucceeded ? "true" : "false");
        proof(file_, "encode_integrity", metal.completedIntegrity);
        std::fputs("}\n", file_);
    }
    void report() {
        const auto now = Clock::now();
        const double seconds = std::chrono::duration<double>(now - reportStart_).count();
        std::fprintf(stderr, "[FrameRate] render=%ux%u seconds=%.3f uniqueFrames=%llu worldFrames=%llu fps=%.2f worldFps=%.2f qualifiedGameplayFrames=%llu qualifiedGameplayFps=%.2f\n",
                     width_, height_, seconds, static_cast<unsigned long long>(frames_),
                     static_cast<unsigned long long>(worldFrames_), frames_ / seconds, worldFrames_ / seconds,
                     static_cast<unsigned long long>(gameplayFrames_), gameplayFrames_ / seconds);
        frames_ = worldFrames_ = gameplayFrames_ = 0;
        reportStart_ = now;
        if (file_)
            std::fflush(file_);
    }
    void finish() {
        if (file_) {
            std::fprintf(file_, "{\"type\":\"render_witness_status\",\"schema\":1,\"dropped_body_receipts\":%llu}\n",
                RenderFrameMetrics::q(Native::RenderFrameWitness::droppedBodyReceipts()));
            std::fclose(file_);
            file_ = nullptr;
        }
    }
};
}
