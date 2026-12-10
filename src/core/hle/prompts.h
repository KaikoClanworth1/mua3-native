// Button prompt icons that follow the controller in use (#14 follow-up): the game draws its prompts from the icons of
// UI/screenlayout/80_button_icon (Switch buttons). Those textures are recognised as the renderer decodes them and
// replaced with icons drawn here in the same style (Xbox letters by default), and rewritten in place when the player
// switches devices or BUTTONS layouts.
#pragma once
#include <filesystem>

#include "common/common.h"

namespace hle::prompts {

enum class Device { Switch, Xbox, PlayStation, Keyboard };

// Reads the game's icon pack (as served, mods included), draws the replacement sets and hooks the texture cache.
void Init();

// The device whose buttons the prompts show, and core::Config::button_layout (0 by letter, 1 Switch positions). Live.
void SetDevice(Device d);
void SetLayout(int layout);
// The key bindings changed (hle::keybinds): the keyboard icons are drawn again.
void KeysChanged();
Device CurrentDevice();
// core::Config::button_layout as last set (0 by letter, 1 Switch positions).
int CurrentLayout();
// The type of the controller that connected last (Xbox / PlayStation / Switch), Switch if none has: known before the
// player touches anything, and kept while the keyboard is in use (layouts patched as the game reads them, hle::pad_art).
void SetConnectedPad(Device d);
Device ConnectedPad();
const char* DeviceName(Device d);

// A read of `n` bytes at `off` of the RomFS file `host`, already in `dst`. In the game's text (UI/string/mes_*.bin),
// with BUTTONS by letter on an Xbox or PlayStation pad, a face button written right after R, ZR or ZL ("R + Y
// ability") becomes the button in that position (#14): while one of those is held the face buttons go by position
// (platform Input::Face), so the left button, Xbox X / square, is the game's Y. Not live: a change shows the next time
// the game reads that text.
void PatchTextRead(const std::filesystem::path& host, u64 off, u8* dst, size_t n);

} // namespace hle::prompts
