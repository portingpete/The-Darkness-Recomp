#pragma once
#include "runtime/native/render_frame_witness.h"
#include "renderer/metal/present_lineage.h"
#include <cstdio>

namespace DarkRecomp::RenderFrameMetrics {
inline unsigned long long q(uint64_t value) noexcept { return static_cast<unsigned long long>(value); }
inline const char* b(bool value) noexcept { return value ? "true" : "false"; }
inline void owner(FILE* file, const Native::RenderFrameWitness::Owner& value) {
    std::fprintf(file, "{\"native_thread_id\":%llu,\"context\":%llu,\"base\":%llu,\"device\":%u}",
        q(value.producerTid), q(value.context), q(value.base), value.device);
}
inline void safety(FILE* file, const Native::FrameLifecycle& value) {
    std::fprintf(file, "{\"schema\":2,\"frame_id\":%llu,\"first_sequence\":%llu,\"last_sequence\":%llu,"
        "\"first_completed_sequence\":%llu,\"completed_sequence\":%llu,\"application\":%u,\"client\":%u,\"player\":%u,"
        "\"known\":%s,\"identity_consistent\":%s,\"update_fresh\":%s,\"updating\":%s,"
        "\"preloading\":%s,\"pending_callback\":%s,\"client_inactive\":%s,\"client_gui\":%s,\"client_gui_owner\":%s,"
        "\"player_ready\":%s,\"video_provenance_known\":%s,\"contains_video\":%s,\"crossed_blocked_update\":%s}",
        q(value.frameId), q(value.firstSequence), q(value.lastSequence), q(value.firstCompletedSequence),
        q(value.completedSequence), value.application, value.client, value.localPlayerId,
        b(value.known), b(value.identityConsistent), b(value.updateFresh), b(value.updating),
        b(value.preloading), b(value.pendingCallback), b(value.clientInactive), b(value.clientGui), b(value.clientGuiOwner),
        b(value.playerReady), b(value.videoProvenanceKnown), b(value.containsVideo), b(value.crossedBlockedUpdate));
}
inline void source(FILE* file, const Native::RenderFrameWitness::Part& value, uint32_t observedParts) {
    std::fprintf(file, "{\"schema\":%u,\"epoch\":%llu,\"frame_id\":%llu,\"interval_occurrence\":%llu,"
        "\"swap_occurrence\":%llu,\"owner\":", value.version, q(value.sourceEpoch), q(value.sourceFrameId),
        q(value.intervalOccurrence), q(value.terminalSwapOccurrence));
    owner(file, value.owner);
    std::fprintf(file, ",\"known\":%s,\"complete\":%s,\"sealed\":%s,\"issues\":%llu,\"part_index\":%u,"
        "\"part_count\":%u,\"observed_parts\":%u,\"sdk_caller\":%llu,\"frontbuffer\":%u,"
        "\"semantic_identity_first\":%llu,\"semantic_identity_last\":%llu,\"semantic_identity_exhausted\":%s,\"counts\":{",
        b(value.associationKnown()), b(value.complete()), b(value.sealed), q(value.issues),
        value.partIndex, value.partCount, observedParts, q(value.swapCaller), value.frontbuffer,
        q(value.semanticIdentityFirst), q(value.semanticIdentityLast), b(value.semanticIdentityExhausted));
    const auto& c = value.counts;
    std::fprintf(file, "\"started\":%llu,\"finished\":%llu,\"accepted\":%llu,\"safe_empty\":%llu,"
        "\"rejected\":%llu,\"outcome_unknown\":%llu,\"outstanding\":%llu,\"commands\":%llu,"
        "\"deviceful\":%llu,\"device_independent\":%llu,\"unknown\":%llu,\"mixed\":%llu,\"late\":%llu,"
        "\"video_started\":%llu,\"video_finished\":%llu,\"video_outstanding\":%llu,\"world_draws\":%llu,"
        "\"present_commands\":%llu},\"semantic_safety\":",
        q(c.started), q(c.finished), q(c.accepted), q(c.safeEmpty), q(c.rejected), q(c.outcomeUnknown),
        q(c.outstanding), q(c.commands), q(c.deviceful), q(c.deviceIndependent), q(c.unknown), q(c.mixed),
        q(c.late), q(c.videoStarted), q(c.videoFinished), q(c.videoOutstanding), q(c.worldDraws), q(c.presentCommands));
    safety(file, value.semanticSafety);
    std::fputc('}', file);
}
inline void resource(FILE* file, const MetalPresentLineage::Resource& value) {
    std::fprintf(file, "{\"allocation\":%llu,\"key\":%llu,\"version\":%llu,\"width\":%u,\"height\":%u,\"format\":%u}",
        q(value.allocation), q(value.key), q(value.version), value.width, value.height, value.format);
}
inline void definition(FILE* file, const MetalPresentLineage::Definition& value) {
    std::fprintf(file, "{\"kind\":%u,\"allocation\":%llu,\"epoch\":%llu,\"frame_id\":%llu,"
        "\"resource_version\":%llu,\"whole_defined\":%s,\"invalidation_reasons\":%llu}",
        value.kind, q(value.allocation), q(value.epoch), q(value.frameId), q(value.resourceVersion),
        b(value.wholeDefined), q(value.invalidationReasons));
}
inline void writer(FILE* file, const MetalPresentLineage::Writer& value) {
    std::fprintf(file, "{\"epoch\":%llu,\"frame_id\":%llu,\"interval_occurrence\":%llu,\"owner\":",
        q(value.epoch), q(value.frameId), q(value.intervalOccurrence));
    owner(file, {value.producerTid, value.context, value.base, value.device});
    std::fprintf(file, ",\"resource_version\":%llu,\"accepted_color_draws\":%llu,\"color_write_mask\":%u}",
        q(value.resourceVersion), q(value.acceptedColorDraws), value.colorWriteMask);
}
inline void resolve(FILE* file, const MetalPresentLineage::Resolve& value) {
    std::fprintf(file, "{\"epoch\":%llu,\"frame_id\":%llu,\"interval_occurrence\":%llu,"
        "\"encoded\":%s,\"full_copy\":%s,\"reasons\":%llu,"
        "\"region\":[%u,%u,%u,%u],\"offset\":[%u,%u],\"face\":%u,\"mip\":%u}",
        q(value.epoch), q(value.frameId), q(value.intervalOccurrence), b(value.encoded), b(value.fullCopy),
        q(value.reasons), value.region[0], value.region[1], value.region[2], value.region[3],
        value.offset[0], value.offset[1], value.face, value.mip);
}
inline void rawParent(FILE* file, const MetalPresentLineage::RawParent& value) {
    std::fputs("{\"source\":", file); resource(file, value.source);
    std::fputs(",\"definition\":", file); definition(file, value.definition);
    std::fputs(",\"writer\":", file); writer(file, value.writer);
    std::fputs(",\"resolve\":", file); resolve(file, value.resolve);
    std::fprintf(file, ",\"source_color_clears\":%llu,\"source_color_draws\":%llu}",
        q(value.sourceColorClears), q(value.sourceColorDraws));
}
inline void lineage(FILE* file, const MetalPresentLineage::Proof& value) {
    std::fprintf(file, "{\"schema\":%u,\"enabled\":%s,\"sealed\":%s,\"complete\":%s,\"epoch\":%llu,"
        "\"frame_id\":%llu,\"interval_occurrence\":%llu,\"swap_occurrence\":%llu,\"owner\":",
        value.schema, b(value.enabled), b(value.sealed), b(value.complete), q(value.epoch), q(value.frameId),
        q(value.intervalOccurrence), q(value.terminalSwapOccurrence));
    owner(file, {value.producerTid, value.context, value.base, value.device});
    std::fprintf(file, ",\"reasons\":%llu,\"counts\":{\"color_clears\":%llu,\"color_draws\":%llu,"
        "\"resolves\":%llu,\"presents\":%llu},\"source_color_clears\":%llu,\"source_color_draws\":%llu,\"source\":",
        q(value.reasons), q(value.colorClearCommands), q(value.colorDrawCommands), q(value.resolveCommands),
        q(value.presentCommands), q(value.sourceColorClears), q(value.sourceColorDraws));
    resource(file, value.source);
    std::fputs(",\"resolved\":", file); resource(file, value.resolved);
    std::fputs(",\"target\":", file); resource(file, value.target);
    std::fprintf(file, ",\"present_object\":%u,\"present_storage\":%u,\"present_format\":%u",
        value.presentObject, value.presentStorage, value.presentFormat);
    std::fputs(",\"definition\":", file); definition(file, value.definition);
    std::fputs(",\"writer\":", file); writer(file, value.writer);
    std::fputs(",\"resolve\":", file); resolve(file, value.resolve);
    std::fputs(",\"raw_parent\":", file); rawParent(file, value.rawParent);
    std::fputc('}', file);
}
inline void body(FILE* file, const Native::RenderFrameWitness::BodyReceipt& value) {
    const auto& t = value.terminal;
    std::fprintf(file, "{\"type\":\"render_swap_receipt\",\"schema\":%u,\"epoch\":%llu,\"frame_id\":%llu,"
        "\"interval_occurrence\":%llu,\"swap_occurrence\":%llu,\"owner\":",
        value.version, q(t.sourceEpoch), q(t.sourceFrameId), q(t.intervalOccurrence), q(t.swapOccurrence));
    owner(file, t.owner);
    std::fprintf(file, ",\"sdk_caller\":%llu,\"frontbuffer\":%u,\"terminal_issues\":%llu,\"issues\":%llu,"
        "\"complete\":%s,\"tail_published\":%s,\"normal_return\":%s,\"return_known\":%s,"
        "\"vd_swap_count\":%u,\"vd_swap_caller\":%llu,\"vd_swap_device\":%u,\"vd_swap_frontbuffer\":%u,"
        "\"raw_return_r3\":%llu}\n",
        q(t.caller), t.frontbuffer, q(t.issues), q(value.issues), b(value.complete()), b(value.tailPublished),
        b(value.normalReturn), b(value.returnKnown), value.vdSwapCount, q(value.vdSwapCaller),
        value.vdSwapDevice, value.vdSwapFrontbuffer, q(value.rawReturnR3));
}
} // namespace DarkRecomp::RenderFrameMetrics
