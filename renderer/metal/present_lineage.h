#pragma once
#include <array>
#include <cstdint>

namespace DarkRecomp::MetalPresentLineage {
// Scalar allocation identities are issued only for renderer-owned allocations.
// They are not Objective-C addresses and cannot be reused after a resize.
struct Resource {
    uint64_t allocation = 0, key = 0, version = 0;
    uint32_t width = 0, height = 0, format = 0;
};
enum Reason : uint64_t {
    identity = 1ull << 0, partOrder = 1ull << 1, encodeFailure = 1ull << 2,
    noPresent = 1ull << 3, multiplePresents = 1ull << 4, staleColor = 1ull << 5,
    incompleteCopy = 1ull << 6, resourceUnknown = 1ull << 7, alias = 1ull << 8,
    targetOverwrite = 1ull << 9, counterOverflow = 1ull << 10,
    sourceAssociation = 1ull << 11,
    undefinedHistory = 1ull << 12, currentWriterMissing = 1ull << 13, staleResolve = 1ull << 14,
};
enum DefinitionKind : uint32_t { unknownDefinition, nativeClear, originalClear, definedGrowthCopy };
enum DefinitionLoss : uint64_t {
    missingInitialization = 1, unknownLoadStore = 2, unknownGrowthParent = 4,
    initializationFailed = 8, allocationMismatch = 16,
};
struct Definition {
    uint32_t kind = 0;
    uint64_t allocation = 0, epoch = 0, frameId = 0, resourceVersion = 0;
    bool wholeDefined = false;
    uint64_t invalidationReasons = 0;
};
struct Writer {
    uint64_t epoch = 0, frameId = 0, intervalOccurrence = 0;
    uint64_t producerTid = 0, context = 0, base = 0;
    uint32_t device = 0;
    uint64_t resourceVersion = 0, acceptedColorDraws = 0;
    uint32_t colorWriteMask = 0;
};
enum ResolveReason : uint64_t {
    unknownSource = 1, unknownDestination = 2, notEncoded = 4, notFullCopy = 8,
    copyAlias = 16, historyMissing = 32, writerMissing = 64, scopeMismatch = 128, versionMismatch = 256,
};
struct Resolve {
    uint64_t epoch = 0, frameId = 0, intervalOccurrence = 0;
    bool encoded = false, fullCopy = false;
    uint64_t reasons = 0;
    std::array<uint32_t, 4> region{};
    std::array<uint32_t, 2> offset{};
    uint32_t face = 0, mip = 0;
};
struct RawParent {
    Resource source;
    Definition definition;
    Writer writer;
    Resolve resolve;
    uint64_t sourceColorClears = 0, sourceColorDraws = 0;
};
struct Proof {
    uint32_t schema = 2;
    bool enabled = false, sealed = false, complete = false;
    uint64_t epoch = 0, frameId = 0, reasons = 0;
    uint64_t intervalOccurrence = 0, producerTid = 0, context = 0, base = 0, terminalSwapOccurrence = 0;
    uint32_t device = 0;
    uint64_t colorClearCommands = 0, colorDrawCommands = 0, resolveCommands = 0, presentCommands = 0;
    // Counts belonging to the immutable source snapshot actually presented.
    uint64_t sourceColorClears = 0, sourceColorDraws = 0;
    Resource source, resolved, target;
    Definition definition;
    Writer writer;
    Resolve resolve;
    RawParent rawParent;
    uint32_t presentObject = 0, presentStorage = 0, presentFormat = 0;
};
struct Stamp {
    // Counters are current original source work, never historical/native init.
    uint64_t epoch = 0, frameId = 0, colorClears = 0, colorDraws = 0;
    Resource source, resolved;
    Definition definition;
    Writer writer;
    Resolve resolve;
    RawParent rawParent;
};
inline bool resourceKnown(const Resource &r) noexcept {
    return r.allocation && r.version && r.width && r.height && r.format;
}
// The source snapshot is deliberately copied at resolve. Subsequent writes or
// recycling of the source cannot relabel bytes already copied to another owner.
class Frame {
public:
    void begin(uint64_t epoch, uint64_t frame) noexcept {
        value_ = {}; value_.enabled = epoch != 0; value_.epoch = epoch; value_.frameId = frame;
        open_ = true; parts_ = 0;
        if (!epoch || !frame) fail(identity);
    }
    void part(uint64_t epoch, uint64_t frame, bool first) noexcept {
        if (!open_ || value_.sealed || first != (parts_ == 0)) fail(partOrder);
        if (epoch != value_.epoch || frame != value_.frameId) fail(identity);
        increment(parts_);
    }
    void owner(uint64_t interval, uint64_t tid, uint64_t context, uint64_t base,
               uint32_t device, bool known, uint64_t terminal) noexcept {
        if (!known || !interval || !tid || !context || !base || !device) fail(sourceAssociation);
        if (parts_ == 1) {
            value_.intervalOccurrence = interval; value_.producerTid = tid; value_.context = context;
            value_.base = base; value_.device = device;
        } else if (interval != value_.intervalOccurrence || tid != value_.producerTid ||
                   context != value_.context || base != value_.base || device != value_.device)
            fail(sourceAssociation);
        if (terminal) value_.terminalSwapOccurrence = terminal;
    }
    void command(uint64_t interval, uint64_t ordinal, uint64_t issues,
                 uint32_t device, bool kindMatches, bool deviceIndependent) noexcept {
        if (issues || !ordinal || interval != value_.intervalOccurrence || !kindMatches ||
            (!deviceIndependent && !device) ||
            (device && device != value_.device)) fail(sourceAssociation);
    }
    void fail(uint64_t reason) noexcept { value_.reasons |= reason; }
    bool defined(const Definition &d, const Resource &r) const noexcept {
        return resourceKnown(r) && d.wholeDefined && !d.invalidationReasons &&
            d.kind >= nativeClear && d.kind <= definedGrowthCopy && d.allocation == r.allocation &&
            d.epoch == value_.epoch && d.frameId && d.frameId <= value_.frameId &&
            d.resourceVersion && d.resourceVersion <= r.version;
    }
    void initialize(Stamp &stamp, const Resource &resource, DefinitionKind kind,
                    bool encoded, bool knownParent = true) noexcept {
        stamp = {};
        stamp.definition = {uint32_t(kind), resource.allocation, value_.epoch, value_.frameId,
                            resource.version, false, 0};
        if (!encoded) stamp.definition.invalidationReasons |= initializationFailed;
        if (!knownParent) stamp.definition.invalidationReasons |= unknownGrowthParent;
        if (!resourceKnown(resource)) stamp.definition.invalidationReasons |= allocationMismatch;
        if (!value_.epoch || !value_.frameId || !open_)
            stamp.definition.invalidationReasons |= missingInitialization;
        stamp.definition.wholeDefined = !stamp.definition.invalidationReasons;
    }
    void invalidate(Stamp &stamp, uint64_t reason) noexcept {
        stamp.definition.wholeDefined = false;
        stamp.definition.invalidationReasons |= reason;
        stamp.writer = {}; stamp.colorDraws = 0;
    }
    void color(Stamp &stamp, const Resource &resource, bool fullClear, bool clear,
               uint32_t colorMask = 0) noexcept {
        increment(clear ? value_.colorClearCommands : value_.colorDrawCommands);
        if (stamp.epoch != value_.epoch || stamp.frameId != value_.frameId) {
            stamp.epoch = value_.epoch; stamp.frameId = value_.frameId;
            stamp.colorClears = stamp.colorDraws = 0; stamp.writer = {};
        }
        if (fullClear) {
            initialize(stamp, resource, originalClear, true);
            stamp.epoch = value_.epoch; stamp.frameId = value_.frameId; stamp.colorClears = 1;
            return;
        }
        if (clear) {
            increment(stamp.colorClears);
            // Contribution survival through a later partial clear is not
            // inferred from a bounding box. A following real draw can renew it.
            stamp.writer = {}; stamp.colorDraws = 0;
            return;
        }
        if (stamp.writer.epoch != value_.epoch || stamp.writer.frameId != value_.frameId) {
            stamp.writer = {value_.epoch, value_.frameId, value_.intervalOccurrence,
                value_.producerTid, value_.context, value_.base, value_.device, resource.version, 0, 0};
        }
        increment(stamp.colorDraws); increment(stamp.writer.acceptedColorDraws);
        stamp.writer.resourceVersion = resource.version;
        stamp.writer.colorWriteMask |= colorMask;
    }
    void resolve(Stamp &destination, const Stamp &source, const Resource &sourceResource,
                 const Resource &destinationResource, Resolve copy) noexcept {
        increment(value_.resolveCommands);
        copy.epoch = value_.epoch; copy.frameId = value_.frameId;
        copy.intervalOccurrence = value_.intervalOccurrence;
        if (!resourceKnown(sourceResource)) copy.reasons |= unknownSource;
        if (!resourceKnown(destinationResource)) copy.reasons |= unknownDestination;
        if (!copy.encoded) copy.reasons |= notEncoded;
        if (!copy.fullCopy) copy.reasons |= notFullCopy;
        if (sourceResource.allocation == destinationResource.allocation) copy.reasons |= copyAlias;
        if (!defined(source.definition, sourceResource)) copy.reasons |= historyMissing;
        if (!currentWriter(source.writer)) copy.reasons |= writerMissing;
        if (source.writer.resourceVersion != sourceResource.version ||
            source.writer.resourceVersion <= source.definition.resourceVersion) copy.reasons |= versionMismatch;
        if (source.writer.intervalOccurrence != value_.intervalOccurrence) copy.reasons |= scopeMismatch;
        destination = {};
        destination.rawParent = {sourceResource, source.definition, source.writer, copy,
            source.epoch == value_.epoch && source.frameId == value_.frameId ? source.colorClears : 0,
            source.epoch == value_.epoch && source.frameId == value_.frameId ? source.colorDraws : 0};
        destination.resolved = destinationResource;
        if (copy.reasons) return;
        destination.epoch = value_.epoch; destination.frameId = value_.frameId;
        destination.source = sourceResource; destination.definition = source.definition;
        destination.writer = source.writer; destination.resolve = copy;
        destination.colorClears = destination.rawParent.sourceColorClears;
        destination.colorDraws = destination.rawParent.sourceColorDraws;
    }
    void present(const Stamp &stamp, const Resource &resolvedResource, const Resource &target,
                 bool fullCopy, uint32_t object, uint32_t storage, uint32_t format) noexcept {
        increment(value_.presentCommands);
        if (value_.presentCommands != 1) fail(multiplePresents);
        if (!defined(stamp.definition, stamp.source)) fail(undefinedHistory);
        if (!currentWriter(stamp.writer)) fail(currentWriterMissing);
        if (stamp.resolve.epoch != value_.epoch || stamp.resolve.frameId != value_.frameId ||
            stamp.resolve.intervalOccurrence != value_.intervalOccurrence || !stamp.resolve.encoded ||
            !stamp.resolve.fullCopy || stamp.resolve.reasons) fail(staleResolve);
        if (!fullCopy) fail(incompleteCopy);
        if (!resourceKnown(stamp.source) || !resourceKnown(resolvedResource) || !resourceKnown(target) ||
            stamp.resolved.allocation != resolvedResource.allocation ||
            stamp.resolved.version != resolvedResource.version ||
            stamp.resolved.key != resolvedResource.key) fail(resourceUnknown);
        if (stamp.source.allocation == resolvedResource.allocation ||
            target.allocation == resolvedResource.allocation || target.allocation == stamp.source.allocation)
            fail(alias);
        if (value_.presentCommands == 1) {
            value_.source = stamp.source; value_.resolved = resolvedResource; value_.target = target;
            const bool current = stamp.resolve.epoch == value_.epoch && stamp.resolve.frameId == value_.frameId;
            value_.sourceColorClears = current ? stamp.colorClears : 0;
            value_.sourceColorDraws = current ? stamp.colorDraws : 0;
            value_.definition = stamp.definition; value_.writer = stamp.writer; value_.resolve = stamp.resolve;
            value_.rawParent = stamp.rawParent;
            value_.presentObject = object; value_.presentStorage = storage; value_.presentFormat = format;
        }
    }
    void overwrittenTarget() noexcept { if (value_.presentCommands) fail(targetOverwrite); }
    void terminal(uint32_t frontbuffer, bool complete) noexcept {
        if (!complete || !value_.terminalSwapOccurrence || !frontbuffer ||
            frontbuffer != value_.presentObject) fail(sourceAssociation);
    }
    void seal() noexcept {
        if (!value_.presentCommands) fail(noPresent);
        if (!open_ || !parts_) fail(partOrder);
        value_.sealed = true; open_ = false;
        value_.complete = value_.enabled && !value_.reasons && value_.sourceColorDraws &&
            value_.definition.wholeDefined && value_.writer.acceptedColorDraws &&
            value_.resolve.encoded && value_.resolve.fullCopy && !value_.resolve.reasons &&
            value_.presentCommands == 1 && value_.resolveCommands;
        if (!value_.complete) { value_.definition = {}; value_.writer = {}; value_.resolve = {}; }
    }
    const Proof &snapshot() const noexcept { return value_; }
private:
    bool currentWriter(const Writer &w) const noexcept {
        return w.epoch == value_.epoch && w.frameId == value_.frameId && w.frameId &&
            w.intervalOccurrence == value_.intervalOccurrence && w.intervalOccurrence &&
            w.producerTid == value_.producerTid && w.producerTid && w.context == value_.context &&
            w.context && w.base == value_.base && w.base && w.device == value_.device && w.device &&
            w.resourceVersion && w.acceptedColorDraws && (w.colorWriteMask & 14u) &&
            !(w.colorWriteMask & ~15u);
    }
    void increment(uint64_t &v) noexcept {
        if (v == UINT64_MAX) fail(counterOverflow); else ++v;
    }
    Proof value_;
    uint64_t parts_ = 0;
    bool open_ = false;
};
} // namespace DarkRecomp::MetalPresentLineage
