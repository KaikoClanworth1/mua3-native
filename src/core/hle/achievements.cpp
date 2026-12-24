#include "core/hle/achievements.h"
#include "common/crash.h"

#include <bitset>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#if MUA3_WITH_ACHIEVEMENTS
#include <rl_achievements.h>
#endif

namespace hle::achievements {

#if MUA3_WITH_ACHIEVEMENTS
namespace {

// The save file (app/debug_chapter.cpp and app/debug_hero.cpp have the layout; the first of its two copies is read).
constexpr size_t kSaveSize = 755712, kChapter = 0x4d412, kSection = 0x4d43c, kPoint = 0x4d43d;
constexpr u8 kHeader[] = {0, 0, 0, 0, 2, 0, 0, 0, 0x90, 0x7c, 0x0b, 0};
constexpr int kMaxChapter = 20; // (the story's chapters are 1-11; room for what the save holds after the ending)
// Heroes: 90 records of 0x1c0 bytes at 0xe0, index = hero id; u32 +0 counts up as the hero is used, u8 +0x88 =
// level - 1. A hero who joins the team gets a level above 1 (checked against saves at three points of the story),
// except Deadpool, whose record is at level 21 from the start.
constexpr size_t kHeroes = 90, kHeroTable = 0xe0, kHeroRecord = 0x1c0, kHeroUsed = 0, kHeroLevel = 0x88;
constexpr size_t kDeadpool = 9;
// Hero ids 0-39 by name (the order of the game's own character list). Later records are not reported: they hold
// enemies and other characters too (a test save had one at level 26), and which of them are the heroes added by
// updates and the Expansion Pass is not known yet.
const char* const kHeroNames[] = {
    "captain_america", "iron_man", "hawkeye", "wasp", "vision", "black_widow", "falcon", "black_panther", "storm",
    "deadpool", "hulk", "thor", "loki", "valkyrie", "captain_marvel", "star_lord", "gamora", "drax", "rocket_and_groot",
    "spider_man", "spider_gwen", "miles_morales", "venom", "daredevil", "luke_cage", "iron_fist", "elektra", "wolverine",
    "psylocke", "nightcrawler", "magneto", "black_bolt", "medusa", "crystal", "ms_marvel", "doctor_strange",
    "scarlet_witch", "elsa_bloodstone", "ghost_rider", "thanos"};

std::string HeroEvent(size_t id) { return fmt::format("hero_{}", kHeroNames[id]); }

struct Progress {
    int chapter = 0, section = 0, point = 0;
    std::bitset<kHeroes> heroes;
    bool ok = false;
};

Progress Read(const fs::path& save) {
    Progress p;
    const auto b = common::ReadFile(save);
    if (b.size() != kSaveSize || std::memcmp(b.data(), kHeader, sizeof(kHeader)) != 0)
        return p;
    p.chapter = b[kChapter] | b[kChapter + 1] << 8;
    p.section = b[kSection], p.point = b[kPoint];
    if (p.chapter < 1 || p.chapter > kMaxChapter)
        return p;
    for (size_t k = 0; k < std::size(kHeroNames); k++) {
        const u8* r = &b[kHeroTable + k * kHeroRecord];
        u32 used;
        std::memcpy(&used, r + kHeroUsed, 4);
        p.heroes[k] = used != 0 || (k != kDeadpool && r[kHeroLevel] != 0);
    }
    p.ok = true;
    return p;
}

// The story's checkpoints in order (DATA/DataSavePoint.bin: u32 count at +4, 44-byte records with u32 chapter +4,
// section +8, point +0x10): the index of a checkpoint, or -1.
struct Checkpoints {
    struct Cp {
        int chapter, section, point;
    };
    std::vector<Cp> list;
    void Load(const fs::path& file) {
        const auto d = common::ReadFile(file);
        if (d.size() < 8)
            return;
        u32 n;
        std::memcpy(&n, &d[4], 4);
        for (u32 i = 0; i < n && 8 + size_t(i + 1) * 44 <= d.size(); i++) {
            u32 v[5];
            std::memcpy(v, &d[8 + size_t(i) * 44], sizeof(v));
            if (v[1] >= 1 && v[1] <= u32(kMaxChapter)) // (the story's; other modes have their own numbers)
                list.push_back({int(v[1]), int(v[2]), int(v[4])});
        }
    }
    int IndexOf(const Progress& p) const {
        for (size_t i = 0; i < list.size(); i++)
            if (list[i].chapter == p.chapter && list[i].section == p.section && list[i].point == p.point)
                return int(i);
        return -1;
    }
    std::string Event(int i) const {
        return fmt::format("checkpoint_{}_{}_{}", list[i].chapter, list[i].section, list[i].point);
    }
};

void Report(const std::string& name, bool earlier) {
    if (earlier) {
        rl_ach_event_earlier(name.c_str());
    } else {
        rl_ach_event(name.c_str());
        LOG_INFO("Achievements", "event {}", name);
    }
}

void Run(fs::path save, fs::path savepoints) {
    Checkpoints cps;
    cps.Load(savepoints);
    Progress known; // what was last reported (ok = false: the save has not been read yet)
    int known_cp = -1;
    fs::file_time_type stamp{};
    auto next_check = std::chrono::steady_clock::now();
    for (;;) {
        rl_ach_frame(); // (hears from the launcher, and finds it again after a lost connection)
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
        if (std::chrono::steady_clock::now() < next_check)
            continue;
        next_check = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        std::error_code ec;
        const auto t = fs::last_write_time(save, ec);
        if (ec || (known.ok && t == stamp))
            continue;
        stamp = t;
        const Progress now = Read(save);
        if (!now.ok)
            continue; // (being written, or no save yet: looked at again in 2 s)
        const int cp = cps.IndexOf(now);
        // The save as it is at the start, or another one (NEW GAME, or a hero fewer): what it already has is not
        // earned now.
        const bool earlier = !known.ok || now.chapter < known.chapter || (now.heroes & known.heroes) != known.heroes ||
                             (cp >= 0 && known_cp >= 0 && cp < known_cp);
        if (earlier) {
            rl_ach_save_loaded();
            known = Progress{};
            known.chapter = 1, known_cp = -1;
            LOG_INFO("Achievements", "save at chapter {} ({}:{}), {} heroes: reported as reached before this session",
                     now.chapter, now.section, now.point, now.heroes.count());
        }
        for (int c = known.chapter + 1; c <= now.chapter; c++)
            Report(fmt::format("reach_chapter_{}", c), earlier);
        if (cp > known_cp)
            for (int i = known_cp + 1; i <= cp; i++)
                Report(cps.Event(i), earlier);
        for (size_t k = 0; k < kHeroes; k++)
            if (now.heroes[k] && !known.heroes[k])
                Report(HeroEvent(k), earlier);
        if (now.chapter != known.chapter || earlier)
            rl_ach_presence(fmt::format("Chapter {}", now.chapter).c_str());
        known = now;
        if (cp >= 0)
            known_cp = cp;
    }
}

} // namespace
#endif

void Start(const fs::path& save_dir, const fs::path& savepoints, const std::string& casual) {
#if MUA3_WITH_ACHIEVEMENTS
    // RL_SESSION: set by RecompLauncher. RL_ACH_TEST: the library's own test mode (a list file; unlocks go to a log).
    if (!std::getenv("RL_SESSION") && !std::getenv("RL_ACH_TEST"))
        return;
    rl_ach_set_info("mua3-native", common::Version());
    const int connected = rl_ach_init("", nullptr, nullptr);
    if (!casual.empty())
        rl_ach_casual(casual.c_str());
    LOG_INFO("Achievements", "Recomp Achievements on ({}){}{}", connected ? "connected to RecompLauncher" : "not connected yet",
             casual.empty() ? "" : "; this session is casual: ", casual);
    std::thread(Run, save_dir / "account" / "save00", savepoints).detach();
#else
    (void)save_dir, (void)savepoints, (void)casual;
#endif
}

} // namespace hle::achievements
