#pragma once
#include <array>
#include <cstdint>

namespace DarkRecomp::Native {
// Client draw distance, in world units. Zero (Original) keeps the game's own
// ranges, which most levels leave unlimited. Otherwise generic client-rendered
// objects and physics objects outside this range are culled. For objects
// spanning the range, use the nearest point on their world bounds. The
// level's own ranges still apply. Characters, pickups and engine
// paths always keep the game's ranges. Settings without a saved value use
// kDefaultDrawDistance (Near), which roughly halves world draws in large open
// views such as the Chapter 2 village seen from above.
inline constexpr unsigned kMaximumDrawDistance = 65535;
inline constexpr unsigned kDefaultDrawDistance = 1500;
constexpr bool validDrawDistance(unsigned units) noexcept { return units <= kMaximumDrawDistance; }
unsigned drawDistanceSetting() noexcept;
bool setDrawDistanceSetting(unsigned units) noexcept;

// Model mesh transitions are independent of object culling. 1 keeps the
// game's scale, 2 and 4 keep higher detail at greater distances for this run.
bool setModelLodDistance(unsigned multiplier) noexcept;
unsigned modelLodDistance() noexcept;
bool extendModelLodScale(float& scale, unsigned multiplier) noexcept;

// The original client render context (82498C48) holds one enable bit and one
// squared range per object category. Generic objects use bit 0x10 and the
// first range, physics objects bit 0x02 and the fourth; 0x20 means any range.
inline constexpr uint32_t kClientRangeGeneric = 0x10, kClientRangeObject = 0x02, kClientRangeAny = 0x20;
// Pure: shorten the generic and object ranges to `units` (squared), keeping a
// shorter enabled range. Zero leaves everything unchanged.
void applyDrawDistance(uint32_t& flags, float& genericSquared, float& objectSquared, unsigned units) noexcept;

struct ClientDrawBounds {
    std::array<float, 3> origin, minimum, maximum;
};
bool nearbyLargeSurface(const ClientDrawBounds& bounds, const std::array<float, 3>& camera,
                        unsigned units, float authoredRange, float originDistanceSquared) noexcept;
}
