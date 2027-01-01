// Test aid: MUA3_TEST_SCENE=<number> plays that scripted scene in place of the first one the game starts (hex with 0x).
// 0xaa is the staff roll after the last chapter, 0xba the one of the downloadable chapters: nothing else reaches them
// without playing the game to its end (#24). Only with the chapter jump's switch (MUA3_DEBUG_STAGE=1), which plays from
// its own save folder, never the player's.
//
// The mode that plays scripted scenes starts at main+0x42e400 (this, scene, ...); it is a virtual function.
#include "core/hle/test_scene.h"

#include <atomic>
#include <cstdlib>

#include "core/hle/menu_guest.h"
#include "core/kernel/kernel.h"
#include "core/memory.h"

namespace hle::test_scene {
namespace {

constexpr u64 kStart = 0x42e400;
constexpr u32 kStartWord = 0xf81c0ff7; // str x23, [sp, #-0x40]!

u32 g_scene = 0;
std::atomic<bool> g_done{false};
cpu::FunctionOverride g_hook;

void Start(recomp::State& s) {
    LOG_INFO("Test", "scene {:#x} starts ({:#x} {:#x} {:#x})", u32(s.x[1]), u32(s.x[2]), u32(s.x[3]), u32(s.x[4]));
    if (!g_done.exchange(true)) {
        LOG_INFO("Test", "scene {:#x} instead (MUA3_TEST_SCENE)", g_scene);
        s.x[1] = g_scene;
    }
    menu::RunOriginal(s, g_hook);
}

} // namespace

void Install(core::Memory& mem, kernel::Kernel& kernel, u64 main_base) {
    const char *scene = std::getenv("MUA3_TEST_SCENE"), *debug = std::getenv("MUA3_DEBUG_STAGE");
    if (!scene || !debug || debug[0] != '1')
        return;
    g_scene = u32(std::strtoul(scene, nullptr, 0));
    if (!g_scene || !mem.IsValid(main_base + kStart, 4) || mem.Read<u32>(main_base + kStart) != kStartWord) {
        LOG_WARN("Test", "MUA3_TEST_SCENE: not a scene number, or unknown code at main+{:#x}", kStart);
        return;
    }
    g_hook.pc = main_base + kStart;
    g_hook.host = &Start;
    kernel.Cpus().Override(g_hook);
    LOG_INFO("Test", "the first scripted scene will be {:#x}", g_scene);
}

} // namespace hle::test_scene
