// Test aid: set heroes' levels in the running game (debug only, see debug_hero.cpp).
#pragma once
#include <string>

namespace app::debug_hero {

// mua3_cmd.txt `herolevel <all|hero id> <level> [xp|set]` (only with [debug] stage_select=1 or MUA3_DEBUG_STAGE=1):
//   xp  (default) the hero's XP total becomes one point below <level>'s threshold: the game's own level-up (stats,
//       ability unlocks) runs at the next XP the hero earns;
//   set the level and the XP total are written directly (the stored stats stay as they were).
// The running game copies its heroes out of the save data when it first reads the save (boot), so in a running game
// this changes only what a later load reads; MUA3_DEBUG_HEROLEVEL below is the way that works for a test run.
// Seen in runner runs (Elektra): `set` shows the level (Lv. 40) in the hero screen, with level-1 stats and no new ability
// slots (abilities unlock through the game's own level-up); `xp` shows the XP total, the level-up not yet seen.
// Only in guest memory: nothing is written to disk here (the game's own autosave may save it later). Logs what it
// changed, or why it refused.
void Command(const std::string& line);
// MUA3_DEBUG_HEROLEVEL=<level>[:xp|:set] (default set; debug mode only): a background thread waits until the save's
// hero tables are in memory (the title screen) and runs `herolevel all <level> <mode>` once, so the next CONTINUE
// loads the heroes at that level. For test runs that start through the title (the runner's chapter starts).
// With it, MUA3_DEBUG_TEAM=<id>,<id>,<id>,<id> sets the party in the same bytes (save +0x4d9b0 of each copy: 4 hero
// ids, then their count 4), only where those bytes look like a party and every id has a hero record.
void StartAuto();

} // namespace app::debug_hero
