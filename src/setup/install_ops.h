// MUA3 Setup: everything the wizard does outside its window. It finds the player's game files and keys, checks
// versions, works out disk space, makes the icon from the player's own game, and adds the shortcuts, the Windows
// "Apps" entry and the uninstaller. Nothing here ships any part of the game: the icon is made on the player's PC
// from their own files.
#pragma once
#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "common/common.h"

namespace setup {

// ---- the player's game files
enum class FileKind { Base, Update, Dlc, OtherGame, Unknown };
enum class Verdict { Supported, WrongVersion, WrongGame, Unknown };

constexpr u32 kSupportedUpdate = 524288; // v524288 = update 4.0.1, the version the port is built for
constexpr const char* kSupportedUpdateName = "4.0.1";
// The setup's own exe, installed next to mua3.exe: it opens as the launcher there (shortcuts, Apps entry).
constexpr const char* kLauncherExe = "MUA3 Launcher.exe";

struct GameFile {
    fs::path path;
    FileKind kind = FileKind::Unknown;
    std::string title_id;
    std::optional<u32> version; // from the content meta (needs keys) or the file name
    u64 size = 0;
    Verdict verdict = Verdict::Unknown;
    bool selected = true;
    std::string Describe() const; // "Base game · v0 · 14.2 GB"
    std::string Badge() const;    // "Supported version", "Wrong version", ...
};

// Looks at one .nsp / .xci. With `keys` (prod.keys found), the version comes from the encrypted content meta.
GameFile Probe(const fs::path& path, const fs::path& keys);

// Folders worth looking in for game files: the setup's own Isos folder, Downloads, Desktop, Documents, the emulators'
// game folders. Searched two levels deep, .nsp / .xci only.
std::vector<fs::path> CandidateFolders();
std::vector<fs::path> FindGameFiles(const std::vector<fs::path>& folders, std::atomic<bool>& cancel);

// prod.keys in the usual places (the setup's keys folder, the emulators' key folders). Read in place, never copied.
std::vector<fs::path> FindKeys();

// The game's icon (JPEG) from the control data of the given dumps, or empty.
std::vector<u8> ReadGameIcon(const std::vector<fs::path>& files, const fs::path& keys);

// ---- disk space
struct Space {
    u64 free = 0, total = 0;
    std::string drive; // "F:"
};
Space DriveSpace(const fs::path& p);
u64 InstallBytes(const std::vector<GameFile>& files); // the game folder once installed
constexpr u64 kBuildFilesBytes = 6ull << 30;            // generated C++ and compiled parts while it builds
constexpr u64 kBuildFilesKeptBytes = 2ull << 30;        // the compiled parts kept for repairs and updates
std::string Gb(u64 bytes);

// ---- folders
fs::path SetupDir();          // the folder this exe is in
fs::path LocalDataDir();      // %LOCALAPPDATA%\MUA3Native (or the sandbox, see below; under RecompLauncher its {data})
fs::path DefaultInstallDir(); // e.g. C:\Games\Marvel Ultimate Alliance 3
fs::path DefaultBuildDir();   // LocalDataDir()\build
// Test runs set MUA3_SETUP_SANDBOX=<folder>: shortcuts, the Apps entry name and LocalAppData data go there instead
// of the real desktop / Start menu / registry entry.
const char* Sandbox();
// Started by RecompLauncher (RECOMPLAUNCHER=1): it installs, updates, moves and removes the game as its folder, so
// nothing is read or written outside the install folder and RECOMPLAUNCHER_DATA ({data}, the folder LocalDataDir()
// gives then: setup.log, the icon cache, build\), nothing updates itself, and there are no shortcuts or Apps entry.
bool RecompLauncher();

// ---- the build version (RecompLauncher): what the game in an install folder was built from
// --prepare writes it beside mua3.exe once a build has finished, and removes it before a build starts writing; a
// run whose build version matches the one there has nothing to build ("Already built").
constexpr const char* kBuildVersionFile = "mua3.build";
// This setup's runtime version, the release's sdk folder (recompiler and its function lists, libraries), the
// player's files and the options that change what is built.
std::string BuildVersion(const fs::path& sdk_dir, const std::vector<fs::path>& files, const std::vector<std::string>& options);

// ---- after the build
bool MakeIco(const fs::path& jpeg, const fs::path& ico); // 256 .. 16 px, PNG images in an .ico
bool CreateShortcut(const fs::path& lnk, const fs::path& target, const fs::path& workdir, const fs::path& icon,
                    const std::wstring& description);
fs::path DesktopShortcut();
fs::path StartMenuShortcut();

// What setup installed and where (setup.ini in the install folder and the Apps entry), so re-running it can repair,
// update or uninstall exactly what it made.
struct Installed {
    fs::path dir;         // install folder
    fs::path build_dir;   // build files
    fs::path source_dir;  // the setup package it was installed from (sdk/)
    fs::path keys;        // prod.keys used
    std::vector<fs::path> files; // the game files used
    int language = 1;
    bool desktop = false, start_menu = false;
    // dev=1, written by hand: a developer's game folder (junctions to shared data, real saves). Its launcher has no
    // update, repair or uninstall, and wins over the Apps entry when the launcher runs from there.
    bool dev = false;
    std::string version; // the setup version that built mua3.exe (empty: built by a setup older than v0.4.3)
    std::vector<std::string> runtime; // files the setup put beside mua3.exe from the package's sdk\runtime (uninstall)
    fs::path sdk_dir; // the package's sdk folder (absolute): mua3.exe builds exefs (IPS) mods' patch modules with it
};
// Copies the package's sdk\runtime\ (Microsoft's d3dcompiler_47.dll, FFmpeg's DLLs, their licences\) into the
// install folder. Each file replaces its old copy in one step. Returns the names placed (relative paths), or empty
// with `error` set.
std::vector<std::string> InstallRuntime(const fs::path& sdk_dir, const fs::path& install_dir, std::string& error);
// The version that built the installed mua3.exe: setup.ini's version, else the first line of the game's last
// mua3.log ("MUA3 Native v0.4.1"), else empty (unknown).
std::string GameVersion(const Installed& in);
// True when the installed mua3.exe was built by an older version than `running` (this setup or launcher), or by an
// unknown one (installs made before v0.4.3 record none). False for a developer folder (dev=1) or a "dev" build.
bool GameOlder(const Installed& in, const std::string& running);
std::optional<Installed> FindInstalled(); // from the Apps entry
bool SaveInstalled(const Installed& in);   // setup.ini
std::optional<Installed> LoadInstalled(const fs::path& dir);
bool RegisterUninstall(const Installed& in, u64 bytes);
void UnregisterUninstall();
u64 FolderBytes(const fs::path& dir);

// Removes what setup made: its files in the install folder, the game data, the shader cache and logs, the build
// files, the shortcuts and the Apps entry. Saves (save\) and screenshots stay unless keep_saves is false. Returns
// what could not be removed (empty: all gone).
std::vector<std::string> Uninstall(const Installed& in, bool keep_saves);

} // namespace setup
