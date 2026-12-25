// Where Microsoft's C++ tools and clang-cl are on this PC. One search for the setup (which builds the game with them)
// and the game (which builds code mods with them): two searches disagreed on a PC whose Build Tools waited for a restart.
#pragma once
#include <string>
#include <vector>

#include "common/common.h"

namespace common {

// One Visual Studio / Build Tools install, as vswhere lists it.
struct VsInstance {
    fs::path path;
    std::string product; // Microsoft.VisualStudio.Product.BuildTools, ...Community, ...
    int major = 0;       // installationVersion: 18 = Visual Studio 2026
    bool cpp = false;    // has the C++ x64 tools
    // for those with the C++ tools
    fs::path vcvars;     // ...\VC\Auxiliary\Build\vcvars64.bat (empty: not there)
    std::string version; // cl.exe version, e.g. "19.51.36248"
    int minor = -1;      // 51 for 19.51
};
fs::path VsInstallerDir();
// Every install, also the ones Visual Studio calls incomplete (a restart or a repair is pending): their compiler works.
std::vector<VsInstance> ListVisualStudio();
// The one with the newest usable compiler (index into `all`), or -1.
int NewestCpp(const std::vector<VsInstance>& all);
// clang-cl: MUA3_CLANG (a path, or "0" for none), else LLVM's, else the one of vcvars' Visual Studio. Empty: none.
fs::path FindClangCl(const fs::path& vcvars);

} // namespace common
