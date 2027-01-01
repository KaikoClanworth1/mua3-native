// The FPS limit (mua3.ini [video] fps_limit): caps the game below its own frame rate.
#pragma once
#include "common/common.h"

namespace core {
class Memory;
}
namespace kernel {
class Kernel;
}

namespace hle {

// Called once per game frame, after the frame is handed to the display (nvnQueuePresentTexture). With no limit, or
// one at or above the game's frame rate (its own limiter paces it then), this is a compare; otherwise it waits for
// the frame's deadline, kept on a steady grid from the previous ones.
void LimitFrameRate();

// Game frames handed to the display so far.
u64 PresentCount();

// Above 30 fps: the game waits for its renderer instead of dropping frames it has computed (frame_limit.cpp).
void InstallShowEveryFrame(core::Memory& mem, kernel::Kernel& kernel, u64 main_base, int fps_target);

} // namespace hle
