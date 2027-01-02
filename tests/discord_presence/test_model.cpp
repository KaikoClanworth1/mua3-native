#include "app/discord_presence_model.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string>

using namespace app::discord_presence;

#define CHECK(expression) do { \
    if (!(expression)) { \
        std::cerr << "Failed at line " << __LINE__ << ": " #expression "\n"; \
        std::exit(1); \
    } \
} while (false)

namespace {
constexpr std::size_t Copy = 0x5be00;
constexpr std::size_t Party = 0x4d9b0;

// Artificial fixture only, generated at runtime. No real save is needed.
std::vector<std::uint8_t> Fixture() {
    std::vector<std::uint8_t> b(SaveSize);
    constexpr std::array<std::uint8_t, 12> header{0,0,0,0,2,0,0,0,0x90,0x7c,0x0b,0};
    std::copy(header.begin(), header.end(), b.begin());
    b[0x4d412] = b[0x4d43a] = 3;
    b[0x4d43c] = 1;
    b[0x4d43d] = 0;
    constexpr std::array<std::uint8_t, 4> ids{19,9,10,1};
    constexpr std::array<std::uint8_t, 4> levels{4,5,6,7};
    b[Party + 4] = 4;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        b[Party + i] = ids[i];
        const auto r = 0xe0 + std::size_t(ids[i]) * 0x1c0;
        b[r + 4] = 8; // This byte is not a roster flag.
        b[r + 0x88] = levels[i];
    }
    std::copy_n(b.begin(), Copy, b.begin() + Copy);
    return b;
}

bool Has(const std::string& value, const std::string& fragment) {
    return value.find(fragment) != std::string::npos;
}

void TestSettings() {
    std::istringstream absent_ini, absent_keys;
    absent_keys.setstate(std::ios::failbit); // equivalent to a missing asset list on disk
    const auto defaults = ParseSettings(absent_ini, absent_keys);
    CHECK(!defaults.enabled && defaults.dynamic_assets && !defaults.show_levels && defaults.spoiler_free);
    CHECK(!ShouldConnect(defaults));
    CHECK(defaults.rotation_seconds == 30 && defaults.application_id == DefaultApplicationId);
    CHECK(defaults.large_asset == "mua3" && defaults.menu_asset == "mua3");
    CHECK(defaults.available_assets.size() == 145);
    CHECK(defaults.available_assets.contains("checkpoint_03_02_00"));
    CHECK(defaults.available_assets.contains("hero_0025"));
    CHECK(defaults.available_assets.contains("chapter_03"));

    std::istringstream enabled_ini("enabled=1\napplication_id=\n"), no_keys;
    no_keys.setstate(std::ios::failbit);
    const auto default_profile = ParseSettings(enabled_ini, no_keys);
    CHECK(ShouldConnect(default_profile) && default_profile.spoiler_free);
    Snapshot scene{false, 3, "ST030", ParseSave(Fixture()), 1234567};
    CHECK(Has(Activity(scene, default_profile), "mua3"));
    CHECK(!Has(Activity(scene, default_profile), "Shadowland"));
    CHECK(!Has(Activity(scene, default_profile), "hero_0019"));
    auto exploration = default_profile;
    exploration.spoiler_free = false;
    CHECK(Has(Activity(scene, exploration), "checkpoint_03_01_00"));
    CHECK(Has(Activity(scene, exploration), "hero_0019"));

    std::istringstream custom_ini("enabled=1\napplication_id=123456789012345678\n"), custom_missing;
    custom_missing.setstate(std::ios::failbit);
    const auto custom = ParseSettings(custom_ini, custom_missing);
    CHECK(ShouldConnect(custom) && !custom.dynamic_assets);
    CHECK(custom.available_assets.empty() && custom.large_asset.empty() && custom.menu_asset.empty());

    std::istringstream override_ini("enabled=1\napplication_id=\n"), override_keys("chapter_03\n");
    const auto overridden = ParseSettings(override_ini, override_keys);
    CHECK(overridden.available_assets.size() == 1 && overridden.available_assets.contains("chapter_03"));
    std::istringstream empty_ini("enabled=1\n"), empty_keys;
    CHECK(ParseSettings(empty_ini, empty_keys).available_assets.empty());

    std::istringstream off_ini("enabled=1\ndynamic_assets=0\nlarge_asset=\nmenu_asset=\n"), off_keys;
    off_keys.setstate(std::ios::failbit);
    const auto text_only = ParseSettings(off_ini, off_keys);
    CHECK(!text_only.dynamic_assets && text_only.large_asset.empty() && text_only.available_assets.empty());
    CHECK(!Has(Activity(scene, text_only), "assets"));

    std::istringstream invalid_ini("enabled=1\napplication_id=bad-id\n"), invalid_keys;
    CHECK(!ShouldConnect(ParseSettings(invalid_ini, invalid_keys)));
    CHECK(!ValidApplicationId(""));
    CHECK(!ValidApplicationId("1234"));
    CHECK(!ValidApplicationId("12345678901234567a"));
    CHECK(ValidApplicationId("123456789012345678"));

    std::istringstream ini(
        "\xEF\xBB\xBF" "enabled = true\r\n"
        "application_id=123456789012345678\n"
        "dynamic_assets=1\n"
        "show_levels=0\n"
        "show_team=false\n"
        "show_team=garbage\n"
        "rotation_seconds=2\n"
        "rotation_seconds=30oops\n"
        "large_asset=mua3\n"
        "small_asset=https://example.invalid\n"
        "# enabled=0\n"
        "; application_id=wrong\n");
    std::istringstream keys("\xEF\xBB\xBF" "mua3\r\nhero_0019\nmua3\nBAD KEY\n# comment\n");
    const auto settings = ParseSettings(ini, keys);
    CHECK(settings.enabled && settings.dynamic_assets && settings.spoiler_free);
    CHECK(ShouldConnect(settings));
    auto disabled = settings;
    disabled.enabled = false;
    CHECK(!ShouldConnect(disabled));
    auto bad_id = settings;
    bad_id.application_id.clear();
    CHECK(!ShouldConnect(bad_id));
    CHECK(settings.application_id == "123456789012345678");
    CHECK(!settings.show_team && settings.show_chapter && !settings.show_levels);
    CHECK(settings.rotation_seconds == 15);
    CHECK(settings.large_asset == "mua3" && settings.small_asset.empty());
    CHECK(settings.available_assets.size() == 2 && settings.available_assets.contains("hero_0019"));

    std::istringstream high("dynamic_assets=1\nrotation_seconds=9999\n");
    std::ostringstream many;
    for (int i = 0; i < 310; ++i) many << "asset_" << i << '\n';
    std::istringstream many_keys(many.str());
    const auto capped = ParseSettings(high, many_keys);
    CHECK(capped.rotation_seconds == 300 && capped.available_assets.size() == 300);
}

void TestSave() {
    auto bytes = Fixture();
    const auto parsed = ParseSave(bytes);
    CHECK(parsed && parsed->checkpoint_verified && parsed->party.size() == 4);
    CHECK(parsed->chapter == 3 && parsed->section == 1 && parsed->point == 0);
    CHECK(parsed->party[0].id == 19 && parsed->party[0].level == 5);
    CHECK(!ParseSave(std::span<const std::uint8_t>(bytes.data(), 16)));
    bytes[0] = 1;
    CHECK(!ParseSave(bytes));
    bytes = Fixture();
    bytes[0x4d412] = 0;
    CHECK(!ParseSave(bytes));
    bytes = Fixture();
    bytes[Copy + 0x4d43d] = 2;
    const auto mismatch = ParseSave(bytes);
    CHECK(mismatch && !mismatch->checkpoint_verified && mismatch->party.empty());
    bytes = Fixture();
    bytes[Copy + Party] = 2;
    CHECK(ParseSave(bytes)->party.empty());
    bytes = Fixture();
    bytes[Party + 1] = bytes[Copy + Party + 1] = bytes[Party];
    CHECK(ParseSave(bytes)->party.empty());
    bytes = Fixture();
    bytes[Party] = bytes[Copy + Party] = 90;
    CHECK(ParseSave(bytes)->party.empty());
    bytes = Fixture();
    bytes[Copy + 0xe0 + 19 * 0x1c0 + 0x88] = 50;
    CHECK(ParseSave(bytes)->party.empty());
}

void TestActivity() {
    Settings cfg;
    Snapshot s{false, 3, "ST030", ParseSave(Fixture()), 1234567};
    CHECK(Activity(s, cfg) == "null");
    cfg.enabled = true;
    // Enabling presence alone must not disclose chapter or party.
    CHECK(Has(Activity(s, cfg), "Playing"));
    CHECK(!Has(Activity(s, cfg), "Shadowland") && !Has(Activity(s, cfg), "Spider-Man"));
    cfg.spoiler_free = false;
    cfg.dynamic_assets = true;
    cfg.large_asset = "mua3";
    cfg.menu_asset = "menu_01";
    cfg.available_assets = {"mua3","menu_01","chapter_03","checkpoint_03_01_00",
                            "hero_0019","hero_0009","hero_0010","hero_0001"};
    PortraitRotation rotation;
    constexpr const char* portraits[]{"hero_0019","hero_0009","hero_0010","hero_0001","hero_0019"};
    for (int i = 0; i < 5; ++i) {
        s.hero_index = rotation.Update(s, cfg, 100 + 30 * i);
        const auto a = Activity(s, cfg);
        CHECK(Has(a, "Chapter 3 · Shadowland") && Has(a, "Spider-Man · Deadpool · Hulk · Iron Man"));
        CHECK(Has(a, "checkpoint_03_01_00") && Has(a, "Saved checkpoint 1:0") && Has(a, portraits[i]));
        CHECK(!Has(a, "Lv."));
        std::cout << a << '\n';
    }
    cfg.show_levels = true;
    CHECK(Has(Activity(s, cfg), "Spider-Man Lv.5"));
    cfg.show_levels = false;
    cfg.available_assets.erase("checkpoint_03_01_00");
    CHECK(Has(Activity(s, cfg), "chapter_03"));
    cfg.available_assets.erase("chapter_03");
    CHECK(Has(Activity(s, cfg), "mua3"));
    cfg.available_assets.erase("hero_0019");
    s.hero_index = rotation.Update(s, cfg, 250);
    CHECK(Has(Activity(s, cfg), "hero_0009"));
    cfg.rotate_heroes = false;
    CHECK(rotation.Update(s, cfg, 300) == 1);
    cfg.show_team = false;
    CHECK(!Has(Activity(s, cfg), "small_image") && !Has(Activity(s, cfg), "Spider-Man"));
    cfg.show_team = true;
    cfg.show_chapter = false;
    CHECK(!Has(Activity(s, cfg), "Shadowland") && !Has(Activity(s, cfg), "Saved checkpoint"));
    cfg.show_chapter = true;
    cfg.show_checkpoint = false;
    CHECK(!Has(Activity(s, cfg), "Saved checkpoint") && !Has(Activity(s, cfg), "checkpoint_"));
    cfg.show_checkpoint = true;
    cfg.spoiler_free = true;
    cfg.large_asset = "chapter_03";
    cfg.available_assets.insert("chapter_03");
    CHECK(!Has(Activity(s, cfg), "chapter_03") && !Has(Activity(s, cfg), "small_image"));
    CHECK(!Has(Activity(s, cfg), "Shadowland") && !Has(Activity(s, cfg), "Spider-Man"));
    cfg.spoiler_free = false;
    cfg.large_asset = "mua3";
    s.title = true;
    CHECK(Has(Activity(s, cfg), "Main Menu") && Has(Activity(s, cfg), "menu_01"));
    CHECK(!Has(Activity(s, cfg), "small_image"));
    s.title = false;
    s.chapter = 4;
    CHECK(!Has(Activity(s, cfg), "Spider-Man") && !Has(Activity(s, cfg), "Saved checkpoint"));
    s.chapter = -1;
    s.stage = "UNKNOWN";
    CHECK(Has(Activity(s, cfg), "Playing") && !Has(Activity(s, cfg), "small_image"));
    s.stage.clear();
    CHECK(Has(Activity(s, cfg), "Starting game"));
    s.stage = "ST030";
    s.chapter = 3;
    // Unverified IDs have no guessed portrait.
    s.saved->party[0] = {70, 5};
    s.hero_index = 0;
    CHECK(Has(Activity(s, cfg), "Hero #70") && !Has(Activity(s, cfg), "hero_0070"));
    cfg.dynamic_assets = false;
    cfg.small_asset = "hero_0009";
    s.title = true;
    CHECK(!Has(Activity(s, cfg), "small_image"));
    cfg.large_asset = "custom_spoiler";
    cfg.spoiler_free = true;
    CHECK(!Has(Activity(s, cfg), "custom_spoiler") && !Has(Activity(s, cfg), "small_image"));
    CHECK(JsonString("a\"b\\c\n") == "\"a\\\"b\\\\c\\u000a\"");
}
} // namespace

int main() {
    TestSettings();
    TestSave();
    TestActivity();
}
