// Mods: loose game files that replace or add to the game's RomFS (docs/mods.md).
//
// Every folder in mods\ (next to mua3.exe) is one mod. Its RomFS files are found in any of the layouts players get
// mods in: <mod>\romfs\..., <mod>\010060700AC50000\romfs\..., <mod>\atmosphere\contents\010060700AC50000\romfs\...,
// <mod>\contents\010060700AC50000\romfs\..., or the RomFS folders (DATA, UI, ...) straight in <mod>. A whole
// emulator mod folder (mods\010060700AC50000\<mod>\romfs) counts as one mod per subfolder. Code patches: exefs\ next
// to romfs\, or atmosphere\exefs_patches\<name>\.
// mods\order.txt holds the load order (top to bottom, later mods win) and which mods are off ('-' in front).
// The RomFS layer (services/fs.cpp) merges the enabled mods once, when the game first opens its RomFS: changes
// apply at the next launch.
#pragma once
#include <string>
#include <string_view>
#include <vector>

#include "common/common.h"

namespace hle::mods {

constexpr const char* kTitleId = "010060700AC50000";

struct Mod {
    std::string name;    // folder name as listed in order.txt (for the emulator layout: the subfolder's name)
    fs::path folder;     // mods\<name> (or mods\010060700AC50000\<name>)
    fs::path romfs;      // the folder holding its RomFS files; empty: none found
    std::string layout;  // which layout it was found in, for the log
    bool enabled = true;
    std::vector<fs::path> ips;            // exefs\*.ips: patches of the game's code / data (core/hle/mods_exefs.cpp)
    std::vector<fs::path> modules;        // exefs\\subsdk0..9: code modules of the mod's own, which its .ips calls
    std::vector<std::string> unsupported; // parts that cannot apply natively (cheats, text patches, exefs files)
    // filled in by the RomFS layer at launch
    bool loaded = false;
    int overrides = 0, addons = 0;
    // filled in by the exefs layer at launch: the mod's IPS records written into the game (0: none, or refused)
    int patched = 0;
    // None of the mod's files are used this launch (`romfs` is empty then), and why, for the player: its code patch could
    // not be built, or it needs a mod that is left out
    std::string left_out;
    // Something to load: RomFS files or IPS patches. (A mod list should say "no game files" only when this is false.)
    bool HasFiles() const { return !romfs.empty() || !ips.empty() || !left_out.empty(); }
};

// A folder of the game's own RomFS (DATA, UI, ACTION, ...), any case: part of a mod's files, never a mod's name.
bool IsGameFolder(const std::string& name);

// The mods folder (mods\ in the working directory, next to mua3.exe and mua3.ini).
fs::path ModsDir();

// Makes mods\ and its README.txt (how to install mods) when missing. Done at every launch, mods on or off.
void EnsureFolder(const fs::path& dir = ModsDir());

// Off with [mods] enabled=0 in mua3.ini, or MUA3_MODS=0.
bool Enabled();

// Scans mods\ and reads mods\order.txt: every mod in load order, enabled or not. With `update_order`, mods not yet
// listed are appended (on, by name), listed folders that are gone are dropped, and order.txt is rewritten when that
// changed anything (it is created on first use).
std::vector<Mod> Scan(bool update_order, const fs::path& dir = ModsDir());

// Writes mods\order.txt from `mods` (their order and enabled flags). For the mod list UIs.
// `dir` (Scan, SaveOrder, EnsureFolder): another install's mods folder (the setup: <install>\mods); these three need
// no running game.
bool SaveOrder(const std::vector<Mod>& mods, const fs::path& dir = ModsDir());

// `m` brings Slot Expansion's hero select screen, told by what is in its files: the two page buttons (panes and textures
// zpage_ZL, zpage_ZR), pictures of the new characters (still_slot_56 ...) or a hero table longer than the game's 52. A mod
// that changes the game's own screen has none of these. Without Slot Expansion's code HERO SELECT does not open with them.
bool HasSlotScreens(const Mod& m);

// What `m` needs from other mods that `mods` (one Scan's list) does not give it, as sentences for the player (empty:
// nothing). Now: a new-character mod (romfs SLOTS\ folder) and a mod with Slot Expansion's
// hero select screen need Slot Expansion installed and on.
std::vector<std::string> Needs(const std::vector<Mod>& mods, const Mod& m);

// ---- for menus: what this launch loaded (empty before the game opened its RomFS, or with mods off)
std::vector<Mod> Loaded();
// order.txt or the mods folder differ from what this launch loaded: the menu says "restart to apply".
bool ChangedSinceLaunch();

// The host file for RomFS path `rel` without the RomFS layer (for code that runs before the game starts): the last
// enabled mod's copy, else game_dir\romfs\rel.
fs::path ResolveLoose(const fs::path& game_dir, std::string_view rel, bool mods_enabled);

// ---- for the RomFS layer
void SetLoaded(std::vector<Mod> mods);
void WriteLog(const std::vector<Mod>& mods, const std::vector<std::string>& lines);
// ---- for the exefs layer (runs first, when the game's code is loaded): what it applied, and its mods.log section
// `left_out`: mods (name, why) whose code could not be built. Their other files are left out too: half a mod breaks the
// game in ways that look like the port's bugs (#59: a camera mod whose code patch lets the stick turn the camera).
void SetExefsResult(std::vector<Mod> mods, std::vector<std::string> lines,
                    std::vector<std::pair<std::string, std::string>> left_out = {});

} // namespace hle::mods

namespace hle {
// The host file the game reads for RomFS path `rel` ("UI/screenlayout/x.kslt"): a mod's file when an enabled mod
// replaces it, else the extracted game file. Code that reads game files directly (not through fsp-srv) uses this,
// so it sees the same bytes as the game.
fs::path ResolveRomfs(std::string_view rel);
// Test aids only (set by app/debug_hero.cpp in debug mode): sees and may change the bytes a guest read of a host file
// (save data) returns, after they are read. The file on disk is never changed. Null: no hook.
using HostReadHook = void (*)(const fs::path& path, u64 offset, u8* data, size_t size);
extern HostReadHook g_host_read_hook;
} // namespace hle
