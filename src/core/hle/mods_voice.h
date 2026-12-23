// Mods' own talking lines (SOUND/Stream_Voice/<sound id, 8 hex digits>.ktss): the game reads its lines from one package,
// Stream_Voice.ktsl2stbin, by the offsets in Stream_Voice.ktsl2asbin. The lines are laid behind the package's end and
// their entries in the list point there. On the Switch and in emulators the "Voice Loader" module does this.
#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "common/common.h"

namespace hle::mods {

struct VoiceLine {
    std::string name; // the file's name
    std::filesystem::path host;
    u64 size = 0;
    u64 off = 0; // set by PlaceVoices: where the file goes in the package (0: not used)
};

// Points the list's entries (asbin, changed in place) at the lines, placed from package_size on. Returns the package's
// new size. log: one line per file that can't be used, and why.
u64 PlaceVoices(std::vector<u8>& asbin, u64 package_size, std::vector<VoiceLine>& lines, std::vector<std::string>& log);

} // namespace hle::mods
