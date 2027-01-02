#include "app/discord_presence_model.h"
#include <algorithm>
#include <array>
#include <charconv>
#include <istream>
#include <iterator>
#include <utility>

namespace app::discord_presence {
namespace {
constexpr std::array<std::uint8_t, 12> Header{0,0,0,0,2,0,0,0,0x90,0x7c,0x0b,0};
// Game 4.0.1 save00 layout; see upstream app/debug_chapter.cpp for the
// checkpoint fields. The roster layout is independently checked in both copies.
constexpr std::size_t Party = 0x4d9b0, Table = 0xe0, Record = 0x1c0, Copy = 0x5be00;
constexpr std::size_t Chapter = 0x4d412, Section = 0x4d43c, Point = 0x4d43d;
constexpr std::size_t Level = 0x88, HeroCount = 90;
static_assert(Copy + Party + 5 <= SaveSize);
static_assert(Copy + Table + (HeroCount - 1) * Record + Level < SaveSize);
static_assert(Copy + Point < SaveSize);

std::string Trim(std::string s) {
    const auto first = s.find_first_not_of(" \r\n\t");
    if (first == std::string::npos) return {};
    return s.substr(first, s.find_last_not_of(" \r\n\t") - first + 1);
}
void StripBom(std::string& s) {
    if (s.compare(0, 3, "\xEF\xBB\xBF") == 0) s.erase(0, 3);
}
bool AssetKey(const std::string& s) {
    return s.size() <= 128 && std::all_of(s.begin(), s.end(),
        [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'; });
}
bool ReadBool(bool& field, const std::string& value) {
    if (value == "1" || value == "true") field = true;
    else if (value == "0" || value == "false") field = false;
    else return false;
    return true;
}
constexpr const char* Names[] = {
    "Captain America","Iron Man","Hawkeye","Wasp","Vision","Black Widow","Falcon","Black Panther","Storm",
    "Deadpool","Hulk","Thor","Loki","Valkyrie","Captain Marvel","Star-Lord","Gamora","Drax","Rocket & Groot",
    "Spider-Man","Spider-Gwen","Miles Morales","Venom","Daredevil","Luke Cage","Iron Fist","Elektra","Wolverine",
    "Psylocke","Nightcrawler","Magneto","Black Bolt","Medusa","Crystal","Ms. Marvel","Doctor Strange",
    "Scarlet Witch","Elsa Bloodstone","Ghost Rider","Thanos"
};
constexpr const char* ChapterNames[] = {
    "", "Kree Ship", "The Raft", "Shadowland", "Avengers Tower", "Xavier Institute",
    "Dark Dimension", "Attilan", "Wakanda", "Asgard", "Knowhere", "Last Battle",
    "Sanctuary", "Heart of Infinity", "Latveria", "Negative Zone", "Shadow of Doom"
};
std::string HeroName(unsigned id) {
    return id < std::size(Names) ? Names[id] : "Hero #" + std::to_string(id);
}
std::string Limit(std::string s) {
    constexpr std::size_t max = 128;
    if (s.size() <= max) return s;
    auto end = max - 3;
    while (end && (static_cast<unsigned char>(s[end]) & 0xC0) == 0x80) --end;
    s.resize(end);
    return s + "...";
}
std::string Padded(unsigned n, std::size_t width) {
    std::string s = std::to_string(n);
    if (s.size() < width) s.insert(0, width - s.size(), '0');
    return s;
}
// Only keys declared as uploaded by the owner of the default Discord application.
// These are identifiers, not image data or URLs. A local list overrides them.
// Unverified mode-specific checkpoint variants and model IDs are deliberately omitted.
std::unordered_set<std::string> DefaultAssetKeys() {
    std::unordered_set<std::string> keys{"mua3", "stage_st081", "stage_st091"};
    for (unsigned id = 0; id < 40; ++id) keys.insert("hero_" + Padded(id, 4));
    for (unsigned chapter = 1; chapter <= 11; ++chapter) keys.insert("chapter_" + Padded(chapter, 2));
    constexpr const char* checkpoints[] = {
        "checkpoint_01_00_00", "checkpoint_01_01_00", "checkpoint_01_01_02",
        "checkpoint_02_00_00", "checkpoint_02_00_02", "checkpoint_02_01_00",
        "checkpoint_02_01_03", "checkpoint_02_02_00", "checkpoint_02_02_01",
        "checkpoint_02_02_02", "checkpoint_02_03_00", "checkpoint_02_03_01",
        "checkpoint_02_03_03", "checkpoint_02_03_05", "checkpoint_03_00_00",
        "checkpoint_03_01_00", "checkpoint_03_01_01", "checkpoint_03_02_00",
        "checkpoint_03_03_00", "checkpoint_03_03_01", "checkpoint_03_03_03",
        "checkpoint_04_00_00", "checkpoint_04_00_02", "checkpoint_04_01_00",
        "checkpoint_04_02_00", "checkpoint_04_02_01", "checkpoint_04_03_00",
        "checkpoint_04_03_02", "checkpoint_05_00_00", "checkpoint_05_00_01",
        "checkpoint_05_00_02", "checkpoint_05_01_02", "checkpoint_05_01_04",
        "checkpoint_05_01_05", "checkpoint_06_00_00", "checkpoint_06_00_01",
        "checkpoint_06_00_02", "checkpoint_06_01_00", "checkpoint_06_01_01",
        "checkpoint_06_01_04", "checkpoint_06_01_05", "checkpoint_06_01_08",
        "checkpoint_06_02_00", "checkpoint_06_02_01", "checkpoint_06_02_03",
        "checkpoint_07_00_00", "checkpoint_07_00_02", "checkpoint_07_00_03",
        "checkpoint_07_00_05", "checkpoint_08_00_00", "checkpoint_08_00_01",
        "checkpoint_08_01_00", "checkpoint_08_01_01", "checkpoint_08_01_02",
        "checkpoint_08_01_04", "checkpoint_08_02_00", "checkpoint_08_03_00",
        "checkpoint_08_03_01", "checkpoint_08_03_02", "checkpoint_08_04_00",
        "checkpoint_09_00_00", "checkpoint_09_01_00", "checkpoint_09_01_01",
        "checkpoint_09_02_01", "checkpoint_09_03_00", "checkpoint_09_03_01",
        "checkpoint_09_04_00", "checkpoint_09_04_01", "checkpoint_09_04_02",
        "checkpoint_09_04_05", "checkpoint_10_00_00", "checkpoint_10_01_00",
        "checkpoint_10_01_02", "checkpoint_10_01_04", "checkpoint_10_02_00",
        "checkpoint_10_02_02", "checkpoint_10_03_00", "checkpoint_11_00_00",
        "checkpoint_11_00_01", "checkpoint_11_00_02", "checkpoint_11_01_00",
        "checkpoint_11_01_01", "checkpoint_11_01_02", "checkpoint_11_02_00",
        "checkpoint_11_02_02", "checkpoint_11_02_03", "checkpoint_11_03_00",
        "checkpoint_11_03_01", "checkpoint_11_03_02", "checkpoint_11_03_03",
        "checkpoint_11_03_05",
    };
    keys.insert(std::begin(checkpoints), std::end(checkpoints));
    return keys;
}
std::string ChapterName(int n) {
    return n > 0 && n < static_cast<int>(std::size(ChapterNames)) ? ChapterNames[n] : "";
}
bool Have(const Settings& cfg, const std::string& key) {
    return !key.empty() && cfg.available_assets.count(key) != 0;
}
std::string HeroKey(unsigned id) {
    // IDs 0–39 alone are verified save-roster IDs, not model/costume IDs.
    return id < std::size(Names) ? "hero_" + Padded(id, 4) : std::string{};
}
bool InChapter(const Snapshot& s) {
    return !s.title && !s.stage.empty() && s.chapter > 0;
}
const SavedProgress* MatchingSave(const Snapshot& s) {
    return InChapter(s) && s.saved && s.saved->chapter == s.chapter && s.saved->checkpoint_verified
        ? &*s.saved : nullptr;
}
std::vector<std::size_t> Eligible(const Snapshot& s, const Settings& cfg) {
    std::vector<std::size_t> slots;
    const auto* p = MatchingSave(s);
    if (!cfg.dynamic_assets || cfg.spoiler_free || !cfg.show_team || !p) return slots;
    for (std::size_t i = 0; i < p->party.size(); ++i)
        if (Have(cfg, HeroKey(p->party[i].id))) slots.push_back(i);
    return slots;
}
std::string StageAsset(const Snapshot& s, const Settings& cfg) {
    // These are exact, verified scene variants in the art catalogue.
    if (s.chapter == 8 && s.stage == "ST081" && Have(cfg, "stage_st081")) return "stage_st081";
    if (s.chapter == 9 && s.stage == "ST091" && Have(cfg, "stage_st091")) return "stage_st091";
    auto key = "chapter_" + Padded(static_cast<unsigned>(s.chapter), 2);
    return Have(cfg, key) ? key : std::string{};
}
std::string CheckpointAsset(const SavedProgress& p, const Settings& cfg) {
    if (!p.checkpoint_verified || p.chapter <= 0 || p.section < 0 || p.point < 0) return {};
    // Normal division keys only. Never guess a _danger or _infinity variant.
    auto key = "checkpoint_" + Padded(static_cast<unsigned>(p.chapter), 2) + "_" +
        Padded(static_cast<unsigned>(p.section), 2) + "_" + Padded(static_cast<unsigned>(p.point), 2);
    return Have(cfg, key) ? key : std::string{};
}
}
bool ValidApplicationId(const std::string& id) {
    return id.size() >= 17 && id.size() <= 20 &&
        std::all_of(id.begin(), id.end(), [](char c) { return c >= '0' && c <= '9'; });
}
bool ShouldConnect(const Settings& settings) {
    return settings.enabled && ValidApplicationId(settings.application_id);
}
Settings ParseSettings(std::istream& ini, std::istream& keys) {
    Settings s;
    bool dynamic_set = false, large_set = false, menu_set = false;
    const bool asset_file_available = keys.good();
    for (std::string line; std::getline(ini, line);) {
        StripBom(line);
        if (line.size() > 1024) continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const auto k = Trim(line.substr(0, eq)), v = Trim(line.substr(eq + 1));
        if (k.empty() || k.front() == ';' || k.front() == '#') continue;
        if (k == "enabled") ReadBool(s.enabled, v);
        else if (k == "application_id") s.application_id = v.empty() ? DefaultApplicationId : v;
        else if (k == "show_chapter") ReadBool(s.show_chapter, v);
        else if (k == "show_team") ReadBool(s.show_team, v);
        else if (k == "show_levels") ReadBool(s.show_levels, v);
        else if (k == "show_checkpoint") ReadBool(s.show_checkpoint, v);
        else if (k == "spoiler_free") ReadBool(s.spoiler_free, v);
        else if (k == "dynamic_assets") dynamic_set = ReadBool(s.dynamic_assets, v) || dynamic_set;
        else if (k == "checkpoint_art") ReadBool(s.checkpoint_art, v);
        else if (k == "rotate_heroes") ReadBool(s.rotate_heroes, v);
        else if (k == "rotation_seconds") {
            int n = 0;
            const auto result = std::from_chars(v.data(), v.data() + v.size(), n);
            if (result.ec == std::errc{} && result.ptr == v.data() + v.size())
                s.rotation_seconds = std::clamp(n, 15, 300);
        } else if (k == "menu_asset" && AssetKey(v)) {
            s.menu_asset = v;
            menu_set = true;
        } else if (k == "large_asset" && AssetKey(v)) {
            s.large_asset = v;
            large_set = true;
        }
        else if (k == "small_asset" && AssetKey(v)) s.small_asset = v;
    }
    const bool default_app = s.application_id == DefaultApplicationId;
    if (default_app) {
        if (!dynamic_set) s.dynamic_assets = true;
        if (!large_set) s.large_asset = "mua3";
        if (!menu_set) s.menu_asset = "mua3";
    }
    // Never use the default application's art keys for a caller-supplied app.
    // The local file (even an empty one) takes precedence when it exists.
    if (s.dynamic_assets && default_app && !asset_file_available) {
        s.available_assets = DefaultAssetKeys();
    } else if (s.dynamic_assets) {
        for (std::string line; s.available_assets.size() < 300 && std::getline(keys, line);) {
            StripBom(line);
            auto key = Trim(line);
            if (!key.empty() && AssetKey(key)) s.available_assets.insert(std::move(key));
        }
    }
    return s;
}
std::optional<SavedProgress> ParseSave(std::span<const std::uint8_t> b) {
    if (b.size() != SaveSize || !std::equal(Header.begin(), Header.end(), b.begin())) return {};
    const int chapter = b[Chapter] | (b[Chapter + 1] << 8);
    if (chapter < 1 || chapter > 20) return {};
    SavedProgress p{chapter, b[Section], b[Point], {}, false};
    // Require redundant copies to agree before exposing a saved checkpoint.
    if (b[Chapter] != b[Copy + Chapter] || b[Chapter + 1] != b[Copy + Chapter + 1] ||
        b[Section] != b[Copy + Section] || b[Point] != b[Copy + Point])
        return p;
    p.checkpoint_verified = true;
    // The byte at record +4 is NOT a roster flag. Both copies must agree.
    if (!std::equal(b.begin() + Party, b.begin() + Party + 5, b.begin() + Copy + Party) ||
        b[Party + 4] != 4)
        return p;
    std::array<bool, HeroCount> seen{};
    for (unsigned i = 0; i < 4; ++i) {
        const unsigned id = b[Party + i];
        if (id >= seen.size() || seen[id]) { p.party.clear(); return p; }
        seen[id] = true;
        const auto r = Table + id * Record;
        const unsigned level = b[r + Level] + 1U;
        if (b[r + Level] != b[Copy + r + Level]) { p.party.clear(); return p; }
        p.party.push_back({id, level});
    }
    return p;
}
std::size_t PortraitRotation::Update(const Snapshot& s, const Settings& cfg, std::int64_t now) {
    const auto slots = Eligible(s, cfg);
    if (slots.empty()) { previous_.clear(); anchor_ = now; return 0; }
    const auto& party = s.saved->party;
    std::vector<unsigned> ids;
    for (auto slot : slots) ids.push_back(party[slot].id);
    if (ids != previous_ || now < anchor_) {
        previous_ = std::move(ids);
        anchor_ = now;
    }
    const auto seconds = std::max<std::int64_t>(0, now - anchor_);
    const auto period = std::clamp(cfg.rotation_seconds, 15, 300);
    return cfg.rotate_heroes ? slots[static_cast<std::size_t>(seconds / period) % slots.size()] : slots.front();
}
std::string JsonString(const std::string& s) {
    std::string out = "\"";
    constexpr char hex[] = "0123456789abcdef";
    for (const unsigned char c : s) {
        if (c == '"' || c == '\\') { out += '\\'; out += char(c); }
        else if (c < 32) { out += "\\u00"; out += hex[c >> 4]; out += hex[c & 15]; }
        else out += char(c);
    }
    return out + '"';
}
std::string Activity(const Snapshot& s, const Settings& cfg) {
    if (!cfg.enabled) return "null";
    std::string details = s.title ? "Main Menu" : s.stage.empty() ? "Starting game" : "Playing";
    std::string state;
    std::string large = cfg.large_asset, small = cfg.small_asset, large_text, small_text;
    const auto* saved = MatchingSave(s);
    if (cfg.spoiler_free || !cfg.show_team || !InChapter(s)) small.clear();
    if (cfg.dynamic_assets) {
        // The allowlist is a declaration of which keys the user uploaded, not a remote probe.
        large = Have(cfg, cfg.large_asset) ? cfg.large_asset : Have(cfg, "mua3") ? "mua3" : "";
        small.clear();
        if (s.title && !cfg.spoiler_free && Have(cfg, cfg.menu_asset)) large = cfg.menu_asset;
    }
    if (cfg.spoiler_free) {
        // A caller-selected static image might itself be a spoiler.
        large = cfg.dynamic_assets ? (Have(cfg, "mua3") ? "mua3" : "") :
                (cfg.large_asset == "mua3" ? "mua3" : "");
        small.clear();
    }
    if (InChapter(s) && !cfg.spoiler_free) {
        if (cfg.show_chapter) {
            details = "Chapter " + std::to_string(s.chapter);
            const auto name = ChapterName(s.chapter);
            if (!name.empty()) details += " · " + name;
            if (cfg.dynamic_assets) {
                auto k = cfg.show_checkpoint && cfg.checkpoint_art && saved ? CheckpointAsset(*saved, cfg) : std::string{};
                if (k.empty()) k = StageAsset(s, cfg);
                if (!k.empty()) large = std::move(k);
            }
            if (!large.empty()) {
                large_text = cfg.show_checkpoint && saved ?
                    "Saved checkpoint " + std::to_string(saved->section) + ":" + std::to_string(saved->point) : details;
            }
        }
        if (cfg.show_team && saved && !saved->party.empty()) {
            for (std::size_t i = 0; i < saved->party.size(); ++i) {
                const auto hero = saved->party[i];
                if (i) state += " · ";
                state += HeroName(hero.id);
                if (cfg.show_levels) state += " Lv." + std::to_string(hero.level);
            }
            if (cfg.dynamic_assets) {
                const auto slots = Eligible(s, cfg);
                if (!slots.empty()) {
                    auto slot = std::find(slots.begin(), slots.end(), s.hero_index) != slots.end()
                        ? s.hero_index : slots.front();
                    const auto h = saved->party[slot];
                    small = HeroKey(h.id);
                    small_text = HeroName(h.id) + " · Saved team";
                    if (cfg.show_levels) small_text += " · Lv." + std::to_string(h.level);
                }
            }
        }
    }
    std::string json = "{\"details\":" + JsonString(Limit(details));
    if (!state.empty()) json += ",\"state\":" + JsonString(Limit(state));
    if (s.start > 0) json += ",\"timestamps\":{\"start\":" + std::to_string(s.start) + "}";
    if (!large.empty() || !small.empty()) {
        json += ",\"assets\":{";
        if (!large.empty()) {
            json += "\"large_image\":" + JsonString(large);
            if (!large_text.empty()) json += ",\"large_text\":" + JsonString(Limit(large_text));
        }
        if (!small.empty()) {
            if (!large.empty()) json += ",";
            json += "\"small_image\":" + JsonString(small);
            if (!small_text.empty()) json += ",\"small_text\":" + JsonString(Limit(small_text));
        }
        json += "}";
    }
    return json + ",\"instance\":false}";
}
}
