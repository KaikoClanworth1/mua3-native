// "Report a problem": a zip of what is needed to look into a crash or a bug, made on the player's PC for them to
// attach to an issue: their description, system and version information, settings, install info, logs, the newest
// crash files, the game build log and (if they agree) their save, so the problem can be reached again. Never keys or
// game files.
#pragma once
#include <optional>
#include <string>
#include <vector>

#include "common/common.h"

namespace report {

// The newest crash summary (crashes/*.txt) of the game or the launcher, and its first lines.
struct Crash {
    fs::path summary;
    std::string headline; // e.g. "mua3 crashed: unhandled exception / access violation ... at mua3.exe+0x1234"
    u64 time = 0;         // file time (for "already reported")
};
std::optional<Crash> NewestCrash();

// What goes in the zip (shown to the player before it is made).
struct Item {
    fs::path path;   // on disk
    std::string name; // in the zip
    u64 size = 0;     // in the zip
    u64 head = 0;     // a long log: its first `head` bytes and its end, up to `size` together (0: the whole file)
};
// `save_dir` empty: no save files. Together they stay under GitHub's 25 MB limit for an attached zip.
std::vector<Item> Collect(const fs::path& game_dir, const fs::path& build_dir, const fs::path& save_dir);

struct Result {
    bool ok = false;
    fs::path zip;
    std::string error;
};
// `about` = the description typed by the player; `extra` = lines the launcher adds (displays, C++ tools, settings).
Result Create(const std::string& about, const std::vector<std::string>& extra, const fs::path& game_dir,
              const fs::path& build_dir, const fs::path& save_dir);

// A new GitHub issue with its title and text filled in: what the player wrote, the version, the newest crash and the
// system. Opening it sends nothing: the player attaches the zip and submits the page.
std::string IssueUrl(const std::string& about);
// Opens that page in the browser and, when `zip` is given, its folder with the file selected (to drag onto the page).
void OpenIssue(const std::string& about, const fs::path& zip);

// The newest F4 capture (bug_captures/<date>, docs/bug_capture.md) of the last 3 days, if any. Too big for the zip, which
// only gets its info.txt.
std::optional<fs::path> NewestCapture();

// The system summary that starts report.txt (Windows, CPU, memory, GPU and driver).
std::string SystemInfo();

} // namespace report
