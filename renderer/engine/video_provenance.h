#pragma once
#include <array>
#include <cstdint>
#include <vector>

namespace DarkRecomp::Native {
enum class VideoDrawEvidence { none, video, unknown };
struct VideoOwnerProvenance {
    uint32_t owner = 0, ownerType = 0, texturePair = 0;
};
// Only validated original container selections enter this bounded registry.
// It retains identities, not guest pointers or decoded image ownership. A
// stale identity can exclude a frame but can never certify it as gameplay.
class VideoProvenanceRegistry {
    std::vector<VideoOwnerProvenance> owners_;
    bool overflow_ = false;
public:
    bool observe(VideoOwnerProvenance owner) {
        if (!owner.owner || (owner.ownerType != 0x82097CF8 && owner.ownerType != 0x82097E38) ||
            !(owner.texturePair >> 16) || !(owner.texturePair & 0xffff)) return false;
        for (const auto& previous : owners_)
            if (previous.owner == owner.owner && previous.ownerType == owner.ownerType &&
                previous.texturePair == owner.texturePair) return true;
        if (owners_.size() >= 64) { overflow_ = true; return false; }
        owners_.push_back(owner);
        return true;
    }
    template<class TextureId, class ValidateOwner>
    VideoDrawEvidence classify(uint32_t mask, const std::array<TextureId, 16>& textureIds,
                               ValidateOwner&& validateOwner) const {
        bool unknown = overflow_;
        for (const auto& owner : owners_) {
            bool used = false;
            for (unsigned slot = 0; slot != 16; ++slot)
                if ((mask & (1u << slot)) && textureIds[slot] &&
                    (textureIds[slot] == owner.texturePair >> 16 ||
                     textureIds[slot] == (owner.texturePair & 0xffff))) used = true;
            if (!used) continue;
            if (validateOwner(owner)) return VideoDrawEvidence::video;
            unknown = true;
        }
        return unknown ? VideoDrawEvidence::unknown : VideoDrawEvidence::none;
    }
};
}
