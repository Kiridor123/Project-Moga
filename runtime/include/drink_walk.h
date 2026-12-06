// Walk While Drinking (Monster Hunter World/Rise style) for Project Moga (MH3 Recomp).
// Allows moving smoothly on land and underwater while drinking any beverage
// (potions, mega potions, cool/hot drinks, antidotes, dash juice, demondrug,
// armorskin, immunizer, max/ancient potions, etc.) and during the post-drink
// flex animation, with split-body animation (legs walk/kick while upper body drinks).
#pragma once

#include <cstdint>

struct CpuContext;

namespace DrinkWalk {

bool IsEnabled() noexcept;
void SetEnabled(bool enabled) noexcept;

// Called once per logic step from PlayerTurnPort (0x80260304) for each field player
// right before yaw/pitch turning and collision update.
void Step(CpuContext* ctx, uint32_t plw);

// Queried per bone node inside AnmObjChrBlend::GetResult (0x800606BC).
// Returns true when `channelSet` is actively in split-body drink-walk mode and
// `node` is a lower-body leg bone (LL-*/LR-*), outputting `legBlend` in (0, 1].
bool QueryLowerBodyBlend(uint32_t channelSet, uint32_t node, float& legBlend) noexcept;

} // namespace DrinkWalk
