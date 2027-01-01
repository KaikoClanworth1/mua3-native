#pragma once
#include <span>
#include <string>

#include "common/common.h"

namespace core {

class Memory;
struct Config;

// Game-specific code patches for known builds (verified by build id and original instruction words), applied
// to a module image after it is written to guest memory and before it runs.
// The screen shape the game draws for when it is wider than 16:9 (width / height), else 0.
float GameAspect();
// Gives the game's own frame limiter this rate (live). False at the game's original 30 fps, where it is left alone.
bool SetGameFrameLimit(Memory& mem, int fps);

void ApplyGamePatches(Memory& mem, const std::string& module, u64 base, std::span<const u8> build_id, const Config& cfg);

} // namespace core
