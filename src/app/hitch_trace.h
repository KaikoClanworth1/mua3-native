#pragma once

namespace app {
// Test aid, MUA3_HITCH_STACKS=<ms>: when the game has presented nothing for that long in the middle of play, logs where
// every thread is, what it waits for and how much it ran meanwhile (hitch_trace.cpp).
void StartHitchTrace();
} // namespace app
