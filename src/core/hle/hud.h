// PC SETTINGS > HUD: parts of the game's in-play display left out of the frame (see hud.cpp).
#pragma once
#include "common/common.h"

namespace core {
class Memory;
} // namespace core
namespace kernel {
class Kernel;
}

namespace hle::hud {
// The parts, as bits of core::Config::hud_off (append only: menu rows and mua3.ini's [hud] keys go by this order)
enum Part : u32 { kMinimap, kBossBars, kEnemyBars, kTeamPanel, kRings, kOutlines, kPartCount };
inline constexpr const char* kPartKeys[kPartCount] = {"minimap",        "boss_health_bars", "enemy_health_bars", "team_panel",
                                                      "character_rings", "coop_outlines"};
void Install(core::Memory& mem, kernel::Kernel& kernel, u64 main_base, u32 off);
// live: the parts left out
void Set(u32 off);
bool Off(Part part);

// The renderer's share, for the two parts that are not 2D elements:
// - the pixel program of the outline around a hero or enemy; its colour (c3[0]) is the player's in co-op, white else.
inline constexpr u64 kOutlinePs = 0xd0afce4f94d18fdfull;
// - the lighting pass's table of unlit ground decals: kDecals entries of 7 float4 rows. Makes the characters' rings and
//   their direction arrows in it transparent; returns how many it found.
inline constexpr u32 kDecals = 2048, kDecalRows = 7;
u32 HideRings(float* table);
} // namespace hle::hud
