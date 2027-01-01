// The small window shown while the game builds the patch module of a new set of code mods (mods_exefs.cpp): it can take
// minutes, before the game has a window of its own, and players took it for a game that does not start.
#pragma once
#include <string>
#include <vector>

namespace hle::mods {

class BuildNotice {
public:
    explicit BuildNotice(bool waiting); // waiting: for another start of the game that is building. Nothing in test runs.
    ~BuildNotice();
    BuildNotice(const BuildNotice&) = delete;
    BuildNotice& operator=(const BuildNotice&) = delete;

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

// Why mods are not loaded: their code is missing (the first three), or they have Slot Expansion's hero select screen and
// that mod is off or not there.
enum class NoCode { ToolsMissing, SdkMissing, Failed, SlotsOff, SlotsNotThere };
struct LeftOut {
    std::vector<std::string> mods;
    NoCode why;
};

// Tells the player, before the game starts, which mods are not loaded, why, and what to do. Waits for the button, and goes
// on by itself after a minute (a PC in the living room has no mouse at hand). Once per set of mods and reason: what was
// told is kept in `told`; with no mods it forgets that, so the same trouble later is told again. Nothing in test runs.
// `heroes`: new characters are among the mods, which a saved team may still hold.
void TellLeftOut(const std::vector<LeftOut>& groups, bool heroes, const std::string& told);

} // namespace hle::mods
