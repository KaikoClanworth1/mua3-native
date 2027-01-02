#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <iosfwd>
#include <span>
#include <string>
#include <unordered_set>
#include <vector>

namespace app::discord_presence {
// Public application ID; this is not a token or credential.
inline constexpr char DefaultApplicationId[] = "1588455259292962948";
struct Hero {
    unsigned id, level;
};
struct SavedProgress {
    int chapter, section, point;
    std::vector<Hero> party;
    bool checkpoint_verified = false;
};
struct Settings {
    bool enabled = false, show_chapter = true, show_team = true,
         show_levels = false, show_checkpoint = true, spoiler_free = true;
    bool dynamic_assets = false, checkpoint_art = true, rotate_heroes = true;
    int rotation_seconds = 30;
    std::string application_id = DefaultApplicationId;
    std::string large_asset, small_asset, menu_asset;
    std::unordered_set<std::string> available_assets;
};
struct Snapshot {
    bool title = false;
    int chapter = -1; // current stage, not save progress
    std::string stage;
    std::optional<SavedProgress> saved;
    std::int64_t start = 0;
    std::size_t hero_index = 0;
};
// Only rotates among verified, available saved hero portraits. It never claims to
// know which character is currently controlled. Reset on a roster change or menu.
class PortraitRotation {
public:
    std::size_t Update(const Snapshot& snapshot, const Settings& settings, std::int64_t steady_seconds);
private:
    std::vector<unsigned> previous_;
    std::int64_t anchor_ = 0;
};
// Portable parsers; neither function performs filesystem or network I/O.
bool ValidApplicationId(const std::string& id);
bool ShouldConnect(const Settings& settings);
Settings ParseSettings(std::istream& ini, std::istream& keys);
constexpr std::size_t SaveSize = 755712;
std::optional<SavedProgress> ParseSave(std::span<const std::uint8_t> bytes);
std::string JsonString(const std::string& value);
std::string Activity(const Snapshot& snapshot, const Settings& settings);
}
