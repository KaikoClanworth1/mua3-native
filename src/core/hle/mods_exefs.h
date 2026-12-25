// Exefs mods: IPS patches of the game's main code (mods\<mod>\exefs\<build id>.ips), docs/mods.md.
#pragma once
#include <span>

#include "common/common.h"

namespace core {
class Memory;
}
namespace cpu {
class CoreFactory;
}

namespace hle::mods {

// Called when main is loaded, after the port's own patches and before any guest code runs. For the enabled mods
// (mods\order.txt) with IPS patches of this build of main: writes their records into guest memory (main at `base`,
// text = [0, text_size)), and when any record changes code, loads the patch module for exactly this set of patches
// (mods\.exefs\<key>\module.dll, built first if missing: recomp.exe --module and the C++ tools) and hands its table to
// `cpu`. A set whose code cannot be built is not applied: its mods are left out whole. Results: mods.log.
void ApplyExefs(core::Memory& mem, cpu::CoreFactory& cpu, u64 base, u64 text_size, u64 image_size, std::span<const u8> build_id,
                const fs::path& game_dir);

// Another start of the game is building the patch module for this mods folder right now.
bool BuildRunning();

} // namespace hle::mods
