// The CO-OP menu's "Select a Mode" screen (title screen > CO-OP), made for PCs:
//  - OFFLINE (couch co-op, every pad a player of its own: platform/input.cpp) gets a monitor with two gamepads as
//    its icon, and its line says "one PC";
//  - LOCAL (the Switch's local wireless play) is LAN play between PCs: label "LAN", a two-PC network icon, and its
//    own line (the ldn service runs over the PC's network: services/ldn.cpp);
//  - ONLINE is greyed out and cannot be chosen (A plays the game's "not available" sound).
// No game data is stored: the icons are drawn here in the colours of the player's own icons, and the text is the
// player's own text with these lines put in place (same length or shorter, English only), when the game reads it.
#pragma once
#include <filesystem>

#include "common/common.h"

namespace core {
class Memory;
}
namespace kernel {
class Kernel;
}

namespace hle::coop_menu {

// Hooks the mode screen's A handler (main, 4.0.1).
void Install(core::Memory& mem, kernel::Kernel& kernel, u64 main_base);
// After a RomFS read: the icons (UI/screenlayout/30_online_parts) and the text (mes_system_eng, mes_Tips_eng).
void PatchRomfsRead(const std::filesystem::path& host, u64 off, u8* dst, size_t n);

} // namespace hle::coop_menu
