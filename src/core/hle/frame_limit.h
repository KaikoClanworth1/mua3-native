// The FPS limit (mua3.ini [video] fps_limit): caps the game below its own frame rate.
#pragma once

namespace hle {

// Called once per game frame, after the frame is handed to the display (nvnQueuePresentTexture). With no limit, or
// one at or above the game's frame rate (its own limiter paces it then), this is a compare; otherwise it waits for
// the frame's deadline, kept on a steady grid from the previous ones.
void LimitFrameRate();

// A platform's own pacing of the capped frames (Android: the screen's refresh signal). The pacer gets the frame
// period in seconds and returns once the frame may go on; false means it cannot pace now and the timer does.
void SetFramePacer(bool (*wait)(double period_seconds));

} // namespace hle
