#pragma once
#include <filesystem>

namespace app::discord_presence {
// An optional native worker, never touches game memory or writes the save.
void Start(const std::filesystem::path& save_dir) noexcept;
// Signal-only shutdown for the game's existing TerminateProcess paths.
void RequestStop() noexcept;
// Join only on orderly scope exit; never called from a game frame.
void Stop() noexcept;
struct Session {
    Session(const std::filesystem::path& save_dir, bool allowed) noexcept {
        if (allowed) Start(save_dir);
    }
    ~Session() { Stop(); }
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
};
}
