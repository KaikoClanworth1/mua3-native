// The small window shown while the game builds the patch module of a new set of code mods (mods_exefs.cpp): it can take
// minutes, before the game has a window of its own, and players took it for a game that does not start.
#pragma once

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

} // namespace hle::mods
