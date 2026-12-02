#pragma once
#include <array>
#include <cstdint>
#include <type_traits>

namespace DarkRecomp::Native {
// Diagnostic scalars only: no guest pointers are dereferenced, and no image,
// geometry or GPU-resource ownership is added. Mutable only before publication.
enum class WorldTextureCaptureStatus : uint8_t {
    notDeclared, boundObjectNull, snapshotFailed, uploadPrefixInvalid,
    uploadPrefixUnstable, firstMipInvalid, bindingUnstable, published
};
constexpr const char* worldTextureCaptureStatusName(WorldTextureCaptureStatus status) noexcept {
    switch(status) {
        case WorldTextureCaptureStatus::notDeclared:return "notDeclared";
        case WorldTextureCaptureStatus::boundObjectNull:return "boundObjectNull";
        case WorldTextureCaptureStatus::snapshotFailed:return "snapshotFailed";
        case WorldTextureCaptureStatus::uploadPrefixInvalid:return "uploadPrefixInvalid";
        case WorldTextureCaptureStatus::uploadPrefixUnstable:return "uploadPrefixUnstable";
        case WorldTextureCaptureStatus::firstMipInvalid:return "firstMipInvalid";
        case WorldTextureCaptureStatus::bindingUnstable:return "bindingUnstable";
        case WorldTextureCaptureStatus::published:return "published";
    }
    return "unknown";
}
struct WorldTextureCaptureTrace {
    struct Slot {
        WorldTextureCaptureStatus status=WorldTextureCaptureStatus::notDeclared;
        bool descriptorKnown=false;
        uint32_t completedBoundObject=0;
        uint32_t object=0,storage=0,width=0,height=0,format=0,faces=0,mipLevels=0,firstMip=0;
        int32_t exponent=0;
        uint64_t key() const noexcept {return uint64_t(object)<<32|storage;}
    };
    static constexpr uint32_t schema=1;
    std::array<Slot,16> slots{};
};
static_assert(std::is_trivially_copyable_v<WorldTextureCaptureTrace>);
static_assert(sizeof(WorldTextureCaptureTrace)<=1024);
}
