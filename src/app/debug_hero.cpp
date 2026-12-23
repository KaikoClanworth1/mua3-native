// Test aid: hero levels in the running game, for tests that need high-level heroes (a mod's abilities that unlock at
// levels 10-40, say). Debug only (the same switch as the chapter jump); never reachable by players.
//
// The game keeps its save data in guest memory as the save file has it (app/debug_chapter.cpp), and the file starts
// with a 12-byte header. Main 4.0.1's save holds two copies of its data, 0x5be00 apart; each has a table of 90 hero
// records, 0x1c0 bytes each, at +0xe0 (index = hero id: 15 = Star-Lord), with
//   +0x04 u8  1 or 0xcf (a flag every record has)
//   +0x30 u32 XP total
//   +0x88 u8  level - 1
// and the level's XP threshold from DATA/DataAdvancement.bin (8-byte rows, u32 XP first: 0, 200, 600, ... per level).
// A table counts as the save's only when all 90 records have the flag and an XP total inside their level's range.
//
// Finding the copies (lessons of the chapter jump, e82069d): every match is collected before anything is written,
// more than kMaxCopies is refused, and each record is checked again right before it is written.
#include "app/debug_hero.h"

#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include "app/debug_chapter.h"
#include "core/hle/mods.h"
#include <atomic>
#include "core/memory.h"
#include "core/system.h"

namespace app::debug_hero {
namespace {

constexpr u8 kHeader[] = {0, 0, 0, 0, 2, 0, 0, 0, 0x90, 0x7c, 0x0b, 0}; // the save file's first 12 bytes
constexpr u64 kCopyStride = 0x5be00, kTable = 0xe0, kRecord = 0x1c0;
constexpr u32 kHeroes = 90, kOffFlag = 0x04, kOffXp = 0x30, kOffLevel = 0x88;
constexpr size_t kMaxCopies = 8;

std::vector<u32> Thresholds() {
    const auto& cfg = core::Sys().Cfg();
    const auto d = common::ReadFile(hle::mods::ResolveLoose(cfg.game_dir, "DATA/DataAdvancement.bin", cfg.mods_enabled));
    std::vector<u32> t;
    for (size_t o = 0; o + 8 <= d.size() && t.size() < 200; o += 8) {
        u32 v;
        std::memcpy(&v, &d[o], 4);
        if (!t.empty() && v <= t.back())
            break; // the XP column only grows; the table's next part starts here
        t.push_back(v);
    }
    return t;
}

bool RecordOk(const u8* r, const std::vector<u32>& th) {
    if (r[kOffFlag] != 1 && r[kOffFlag] != 0xcf)
        return false;
    u32 xp;
    std::memcpy(&xp, r + kOffXp, 4);
    const u32 lv = r[kOffLevel];
    return lv + 1 < th.size() && xp >= th[lv] && xp < th[lv + 1];
}
bool TableOk(core::Memory& mem, u64 a, const std::vector<u32>& th) {
    if (!mem.IsValid(a, u64(kHeroes) * kRecord))
        return false;
    const u8* t = mem.Base() + a;
    for (u32 k = 0; k < kHeroes; k++)
        if (!RecordOk(t + u64(k) * kRecord, th))
            return false;
    return true;
}

// Guest addresses of the hero tables (collected first; empty and a log line when none or too many)
std::vector<u64> FindTables(core::Memory& mem, const std::vector<u32>& th, bool& refused) {
    refused = false;
    std::vector<u64> found;
#ifndef _WIN32
    (void)mem, (void)th; // (the search of the running game's memory is only built for Windows)
    refused = true;
#else
    u8* const base = mem.Base();
    u8* const end = base + core::layout::kSpaceEnd;
    MEMORY_BASIC_INFORMATION mbi;
    for (u8* p = base; p < end && VirtualQuery(p, &mbi, sizeof(mbi)) == sizeof(mbi);) {
        u8* const rb = static_cast<u8*>(mbi.BaseAddress);
        u8* const re = rb + mbi.RegionSize;
        const bool rw = mbi.State == MEM_COMMIT && (mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) &&
                        !(mbi.Protect & PAGE_GUARD);
        if (rw && re - rb > ptrdiff_t(sizeof(kHeader)))
            for (u8* q = rb + 8; q + 4 <= re;) {
                q = static_cast<u8*>(std::memchr(q, 0x90, size_t(re - q)));
                if (!q || q + 4 > re)
                    break;
                u8* const h = q - 8;
                if ((u64(h - base) & 3) == 0 && std::memcmp(h, kHeader, sizeof(kHeader)) == 0) {
                    const u64 a = u64(h - base);
                    for (u64 t : {a + kTable, a + kCopyStride + kTable})
                        if (TableOk(mem, t, th))
                            found.push_back(t);
                    if (found.size() > kMaxCopies) {
                        refused = true;
                        return {};
                    }
                }
                q++;
            }
        if (re <= p)
            break;
        p = re;
    }
#endif
    return found;
}

} // namespace

void Command(const std::string& line) {
    std::istringstream ss(line);
    std::string cmd, who, mode = "xp";
    int level = 0;
    ss >> cmd >> who >> level >> mode;
    if (!debug_chapter::Enabled(core::Sys().Cfg())) {
        LOG_WARN("Debug", "herolevel ignored: needs [debug] stage_select=1 in mua3.ini or MUA3_DEBUG_STAGE=1");
        return;
    }
    const std::vector<u32> th = Thresholds();
    if (th.size() < 2 || level < 1 || size_t(level) + 1 > th.size() || (mode != "xp" && mode != "set")) {
        LOG_WARN("Debug", "herolevel: usage herolevel <all|hero id> <level 1..{}> [xp|set]",
                 th.empty() ? 0 : th.size() - 1);
        return;
    }
    const bool all = who == "all";
    const int hero = all ? -1 : std::atoi(who.c_str());
    if (!all && (hero < 0 || hero >= int(kHeroes) || who.find_first_not_of("0123456789") != std::string::npos)) {
        LOG_WARN("Debug", "herolevel: '{}' is not 'all' or a hero id 0..{}", who, kHeroes - 1);
        return;
    }
    core::Memory& mem = core::Sys().Mem();
    bool refused = false;
    const std::vector<u64> tables = FindTables(mem, th, refused);
    if (refused || tables.empty()) {
        LOG_WARN("Debug", "herolevel: {}; nothing set", refused ? fmt::format("more than {} hero tables found", kMaxCopies)
                                                                 : std::string("no hero table found in memory"));
        return;
    }
    // XP mode: one point below the target level, so the next XP the hero earns runs the game's level-up
    const u32 xp = mode == "xp" ? th[level - 1] - (level > 1 ? 1 : 0) : th[level - 1];
    size_t written = 0;
    for (u64 t : tables)
        for (u32 k = 0; k < kHeroes; k++) {
            if (!all && int(k) != hero)
                continue;
            u8* const r = mem.Base() + t + u64(k) * kRecord;
            if (!RecordOk(r, th) || r[kOffLevel] + 1 >= level)
                continue; // (checked again right before writing; never lowers a level)
            // (xp mode leaves the level byte: the table no longer passes RecordOk until the game levels the hero up,
            // so a second herolevel before that finds nothing and says so)
            std::memcpy(r + kOffXp, &xp, 4);
            if (mode == "set")
                r[kOffLevel] = u8(level - 1);
            written++;
        }
    std::string list;
    for (u64 t : tables)
        list += fmt::format(" {:#x}", t);
    LOG_INFO("Debug", "herolevel {} {} {}: {} hero records set (XP total {}) in {} table(s) at guest{}", who, level, mode,
             written, xp, tables.size(), list);
}

// MUA3_DEBUG_HEROLEVEL: the game copies its heroes out of the save data as it reads the save, at boot, before any
// command could change the in-memory copies. So the levels are raised in the bytes the game reads from save00 (the
// read hook of fs.cpp), never in the file: every hero record of both copies that passes the checks above and is below
// the level gets the level (and its XP threshold), or in xp mode the XP one point below it.
int g_auto_level = 0;
bool g_auto_xp = false;
std::atomic<bool> g_auto_logged{false};

void SaveReadHook(const fs::path& path, u64 off, u8* d, size_t n) {
    if (path.filename() != "save00" || off != 0 || n < kCopyStride + kTable + u64(kHeroes) * kRecord ||
        std::memcmp(d, kHeader, sizeof(kHeader)) != 0)
        return;
    static const std::vector<u32> th = Thresholds();
    if (th.size() < 2 || size_t(g_auto_level) + 1 > th.size())
        return;
    const u32 xp = g_auto_xp ? th[g_auto_level - 1] - (g_auto_level > 1 ? 1 : 0) : th[g_auto_level - 1];
    size_t set = 0, tables = 0;
    for (u64 t : {kTable, kCopyStride + kTable}) {
        bool ok = true;
        for (u32 k = 0; k < kHeroes && ok; k++)
            ok = RecordOk(d + t + u64(k) * kRecord, th);
        if (!ok)
            continue; // not this save layout: left alone
        tables++;
        for (u32 k = 0; k < kHeroes; k++) {
            u8* const r = d + t + u64(k) * kRecord;
            if (r[kOffLevel] + 1 >= g_auto_level)
                continue;
            std::memcpy(r + kOffXp, &xp, 4);
            if (!g_auto_xp)
                r[kOffLevel] = u8(g_auto_level - 1);
            set++;
        }
    }
    // MUA3_DEBUG_TEAM=<id>,<id>,<id>,<id>: the party (4 hero ids, then their count 4, at +0x4d9b0 of each copy), set
    // only where the bytes there look like a party
    constexpr u64 kTeam = 0x4d9b0;
    if (static const char* team = std::getenv("MUA3_DEBUG_TEAM"); team && *team && n >= kCopyStride + kTeam + 5) {
        int ids[4], got = std::sscanf(team, "%d,%d,%d,%d", &ids[0], &ids[1], &ids[2], &ids[3]);
        bool ids_ok = got == 4;
        for (int k = 0; k < 4 && ids_ok; k++)
            ids_ok = ids[k] >= 0 && ids[k] < int(kHeroes) &&
                     (d[kTable + u64(ids[k]) * kRecord + kOffFlag] == 1 || d[kTable + u64(ids[k]) * kRecord + kOffFlag] == 0xcf);
        for (u64 t : {kTeam, kCopyStride + kTeam}) {
            u8* const p = d + t;
            const bool looks = p[4] == 4 && p[0] < kHeroes && p[1] < kHeroes && p[2] < kHeroes && p[3] < kHeroes;
            if (ids_ok && looks)
                for (int k = 0; k < 4; k++)
                    p[k] = u8(ids[k]);
            if (!g_auto_logged)
                LOG_INFO("Debug", "MUA3_DEBUG_TEAM={}: party at save +{:#x} {}", team, t,
                         !ids_ok ? "not set (needs 4 hero ids of the table)" : looks ? "set" : "not set (not a party)");
        }
    }
    if (!g_auto_logged.exchange(true))
        LOG_INFO("Debug", "MUA3_DEBUG_HEROLEVEL: save00 as read by the game: {} hero records raised to level {} ({}) in "
                          "{} table(s); the file on disk is unchanged",
                 set, g_auto_level, g_auto_xp ? "xp" : "set", tables);
}

void StartAuto() {
    const char* e = std::getenv("MUA3_DEBUG_HEROLEVEL");
    if (!e || !*e)
        return;
    std::string v = e;
    if (const size_t c = v.find(':'); c != std::string::npos) {
        g_auto_xp = v.substr(c + 1) == "xp";
        v.resize(c);
    }
    g_auto_level = std::atoi(v.c_str());
    if (g_auto_level < 2) {
        LOG_WARN("Debug", "MUA3_DEBUG_HEROLEVEL={}: takes <level>[:xp|:set], level 2 or more", e);
        return;
    }
    hle::g_host_read_hook = &SaveReadHook;
    LOG_INFO("Debug", "MUA3_DEBUG_HEROLEVEL: heroes below level {} start at it ({})", g_auto_level,
             g_auto_xp ? "xp" : "set");
}

} // namespace app::debug_hero
