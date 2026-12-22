// Parts of the in-play display (HUD) that can be turned off. Only drawing is left out: the game's own state (values,
// animations, timers) goes on, so a part comes back as it is when it is turned on.
//
// - Team panel: a 2D layout element, an instance {+0x00 u32 hash of its layout, +0x64 u32 screen (0-129), ...} in the UI
//   manager's list. Once a frame main+0x7a5ce0(manager, dt) gathers the shown ones in an array on its stack (begin at
//   sp+8, end at sp+0x10), sorts it by depth (main+0x82c4a0(begin, end), called from 0x7a603c) and draws it. The
//   sort is wrapped: the elements of screen 40 are taken out of the array first.
// - Minimap: screen 44's per-frame function main+0x6c33f0. It returns before it draws while the screen's +0x90 is set (the
//   game's own switch), so that is set for the call.
// - Bars: drawn piece by piece by virtual functions of small gauge classes. A boss's health and portrait main+0x6014d0, the
//   health over an enemy main+0x6cb850; both stagger gauges main+0x63c0b0 (frame) and 0x63c100 (fill), told apart by
//   the object's class.
// - Character rings and co-op outlines: left out by the renderer (HideRings, kOutlinePs).
#include "core/hle/hud.h"

#include <atomic>
#include <cmath>

#include "core/hle/menu_guest.h"
#include "core/kernel/kernel.h"
#include "core/memory.h"

namespace hle::hud {
namespace {

constexpr u64 kSort = 0x82c4a0, kSortReturn = 0x7a6040;
constexpr u32 kTeamScreen = 40;
constexpr u64 kBossStagger = 0x2124c60; // class (vtable) of a boss's stagger gauge

core::Memory* g_mem = nullptr;
u64 g_main = 0;
std::atomic<u32> g_off{0};
cpu::FunctionOverride g_sort, g_minimap, g_boss, g_enemy, g_stagger[2];

void Sort(recomp::State& s) {
    if (Off(kTeamPanel) && s.x[30] == g_main + kSortReturn) {
        const u64 end = s.x[1];
        u64 out = s.x[0];
        for (u64 p = out; p < end; p += 8) {
            const u64 e = g_mem->Read<u64>(p);
            if (g_mem->Read<u32>(e + 0x64) == kTeamScreen)
                continue;
            if (out != p)
                g_mem->Write<u64>(out, e);
            out += 8;
        }
        if (out != end) {
            s.x[1] = out;
            g_mem->Write<u64>(s.sp + 0x10, out);
        }
    }
    menu::RunOriginal(s, g_sort);
}

void Minimap(recomp::State& s) {
    const u64 flag = s.x[0] + 0x90;
    const bool hide = Off(kMinimap) && g_mem->Read<u32>(flag) == 0;
    if (hide)
        g_mem->Write<u32>(flag, 1);
    menu::RunOriginal(s, g_minimap);
    if (hide)
        g_mem->Write<u32>(flag, 0);
}

void Boss(recomp::State& s) {
    Off(kBossBars) ? menu::GuestReturn(s, 0) : menu::RunOriginal(s, g_boss);
}

void Enemy(recomp::State& s) {
    Off(kEnemyBars) ? menu::GuestReturn(s, 0) : menu::RunOriginal(s, g_enemy);
}

template <size_t I>
void Stagger(recomp::State& s) {
    const bool boss = g_mem->Read<u64>(s.x[0]) == g_main + kBossStagger;
    Off(boss ? kBossBars : kEnemyBars) ? menu::GuestReturn(s, 0) : menu::RunOriginal(s, g_stagger[I]);
}

// A decal's box from the rows of its world-to-box matrix (axes at right angles, row k as long as 1 / side k)
struct Box {
    float side[3], centre[3];
};
bool GetBox(const float* rows, Box& b) {
    b = {};
    for (int k = 0; k < 3; k++) {
        const float* r = rows + 4 * k;
        const float n = r[0] * r[0] + r[1] * r[1] + r[2] * r[2];
        if (!(n > 1e-12f))
            return false;
        b.side[k] = 1 / std::sqrt(n);
        for (int i = 0; i < 3; i++)
            b.centre[i] -= r[i] * r[3] / n;
    }
    return true;
}
bool Near(float a, float b) {
    return std::abs(a - b) <= 0.03f * std::abs(b);
}

} // namespace

// A character has two entries in a row: the ring (box 150 x 70 x 150) and the arrow on its rim that shows where they face (45 x
// 70 x 45, its centre 90 from the ring's). The shapes are matched, not the pictures: those differ by colour and stage.
u32 HideRings(float* table) {
    constexpr u32 kStride = kDecalRows * 4;
    u32 found = 0;
    for (u32 i = 0; i + 1 < kDecals; i++) {
        float *ring = table + i * kStride, *arrow = ring + kStride;
        Box r, a;
        if (!GetBox(ring, r) || !GetBox(arrow, a))
            continue;
        const float d = std::hypot(a.centre[0] - r.centre[0], a.centre[1] - r.centre[1], a.centre[2] - r.centre[2]);
        if (!Near(r.side[2], r.side[0]) || !Near(r.side[1], r.side[0] * 70 / 150) || !Near(a.side[0], r.side[0] * 45 / 150) ||
            !Near(a.side[2], a.side[0]) || !Near(a.side[1], r.side[1]) || !Near(d, r.side[0] * 90 / 150))
            continue;
        ring[4 * 4] = arrow[4 * 4] = 0; // row 4: opacity
        found++, i++;
    }
    return found;
}

void Set(u32 off) {
    g_off.store(off, std::memory_order_relaxed);
}

bool Off(Part part) {
    return g_off.load(std::memory_order_relaxed) >> part & 1;
}

void Install(core::Memory& mem, kernel::Kernel& kernel, u64 main_base, u32 off) {
    Set(off);
    // the build these offsets come from
    static constexpr std::pair<u64, u32> kExpect[] = {{0x7a6038, 0xa94087e0}, {0x82c4a0, 0xa9ba6ffc}, {0x6c34c0, 0xb9409268}, {0x6014d0, 0xd10183ff}, {0x6cb850, 0xd10183ff}, {0x63c0b0, 0xa9be4ff4}, {0x63c100, 0xd10103ff}};
    for (auto [at, word] : kExpect)
        if (!mem.IsValid(main_base + at, 4) || mem.Read<u32>(main_base + at) != word) {
            LOG_WARN("Hud", "unknown game build (main+{:#x}): the HUD options for the map, bars and team panel have no effect", at);
            return;
        }
    g_mem = &mem;
    g_main = main_base;
    const auto hook = [&](cpu::FunctionOverride& o, u64 at, auto* host, bool direct) {
        o.pc = main_base + at;
        o.host = host;
        o.direct = direct;
        kernel.Cpus().Override(o);
    };
    hook(g_sort, kSort, Sort, true); // called with BL; the others through the objects' tables
    hook(g_minimap, 0x6c33f0, Minimap, false);
    hook(g_boss, 0x6014d0, Boss, false);
    hook(g_enemy, 0x6cb850, Enemy, false);
    hook(g_stagger[0], 0x63c0b0, Stagger<0>, false);
    hook(g_stagger[1], 0x63c100, Stagger<1>, false);
}

} // namespace hle::hud
