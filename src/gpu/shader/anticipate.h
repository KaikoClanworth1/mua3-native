#pragma once
// Programs the game set up (nvnProgramSetShaders; MUA3 sets up all of them at boot): the renderer's shader cache looks
// each one up, so a program it has never seen (some are built at runtime, not in the game files) compiles before its
// first draw instead of making that draw wait.
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "common/common.h"

namespace gpu::shader {

// Any thread: `data` is nvnProgramSetShaders' {code address, control pointer} pairs.
void AnticipatePrograms(std::span<const u64> data);

// Any thread: the game opened a movie (the first cutscene or level is coming): background shader work for the
// driver stops (it competes with that load for the disk and CPU). GameLoading() reads it.
void NoteGameLoading();
bool GameLoading();

// Any thread: the game read a stage area file (STAGE/STxxx/STxxx_yy.pld) from its start. The stage is its folder
// (ST010 ...): the shader cache records which programs each stage uses (stages.txt) and prepares them when it loads.
void NoteStage(const std::string& stage);
// The latest stage ("" before the first) and a number that changes whenever the stage does.
std::pair<u32, std::string> CurrentStage();
u32 StageSeq(); // (that number alone, without a lock)

// The shader cache (GPU thread): the GPU addresses of the program headers queued since the last call (each once per
// call; a program set up again later is queued again).
std::vector<u64> TakeAnticipated();

} // namespace gpu::shader
