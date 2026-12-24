// Recomp Achievements (RecompLauncher): the game reports events to the launcher through its rl-achievements library
// (external/RecompAchievements, compiled in when it is there). Started outside RecompLauncher, nothing happens.
// docs/achievements.md lists the events.
#pragma once
#include "common/common.h"

namespace hle::achievements {

// Once, when the game starts. `save_dir`: the folder with account\save00. `savepoints`: the game's
// DATA/DataSavePoint.bin (the story's checkpoints). `casual`: empty, or why this session's unlocks cannot count as
// ranked ("debug", "mods").
void Start(const fs::path& save_dir, const fs::path& savepoints, const std::string& casual);

} // namespace hle::achievements
