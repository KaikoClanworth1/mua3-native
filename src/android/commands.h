// Test aid on Android: scripted input, the same command lines as the PC's mua3_cmd.txt (src/app/main.cpp), so a
// fight can be played without a finger and without adb in the way of the measurement.
//
// The file mua3_cmd.txt in the app's folder is read, deleted and run line by line:
//   press <BUTTON>[+BUTTON...] [hold_ms]   tap buttons on player 1
//   stick <lx> <ly> [hold_ms]              tilt the left stick (rstick: the right one), -32767..32767
//   wait <ms>
//   shot <file.bmp>                        save the next presented game frame
//   fight <seconds>                        play a fight for that long (walk, attacks, abilities, camera)
//   stop                                   end a running script
// A new file replaces a script that is still running. Only read when MUA3_COMMANDS=1.
#pragma once
#include <functional>
#include <string>

#include "core/hle/hid.h"

namespace android::commands {

// Starts the reader thread (once). `shot` saves the next game frame to a path.
void Start(std::function<void(const std::string&)> shot);
// Adds the script's buttons and sticks to player 1's pad. Returns true while a script holds something.
bool Fill(hle::hid::PadInput& pad);

} // namespace android::commands
