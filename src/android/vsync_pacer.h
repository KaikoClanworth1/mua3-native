// Frame pacing by the screen's own refresh signal (Android's Choreographer), for a frame rate capped below the
// game's own (cool mode, 30 fps).
//
// A timer cannot do this evenly: the Fold 7's screen refreshes 0.54 % faster than it reports (16.576 ms, not
// 16.667), so a 33.33 ms timer drifts against it and one frame in about 170 is shown twice. Waiting for the
// refresh signal gives every frame the same number of refreshes.
#pragma once

namespace android::vsync_pacer {

// Starts the thread that receives the refresh signal and makes hle::LimitFrameRate wait on it.
void Start();

} // namespace android::vsync_pacer
