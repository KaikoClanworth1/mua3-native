#include "core/hle/frame_limit.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <thread>
#include <windows.h>

#include "core/game_patches.h"
#include "core/hle/menu_guest.h"
#include "core/kernel/kernel.h"
#include "core/memory.h"
#include "core/system.h"

namespace hle {
namespace {

// The game's update and render threads pass frames on through three buffers, and the renderer takes the newest one: a
// frame it is too late for is never shown. At 120 fps in heavy scenes that was 4 to 8 frames a second, and the camera
// jumped at each (#56). A buffer has a "must be shown" byte, which the game sets at scene changes: the update then waits
// until the renderer has taken that frame. Here every frame gets it, so none is lost and the game's time step follows the
// real frame rate.
// The time step is at most 1/30 s (main+0x839108): at a lower frame rate waiting would slow the game down, so below
// about 35 fps the game drops frames as before.
constexpr u64 kFrameDone = 0x441de0; // (frame buffer): the update's last call on it, main+0x83946c
constexpr u64 kMustShow = 0x1e5658;  // in the buffer, u8

core::Memory* g_mem = nullptr;
cpu::FunctionOverride g_hook;
std::atomic<u64> g_presents{0};
std::atomic<bool> g_fast{false}; // the game shows frames fast enough to wait for each

void FrameDone(recomp::State& s) {
    const u64 frame = s.x[0];
    menu::RunOriginal(s, g_hook);
    if (g_fast.load(std::memory_order_relaxed))
        g_mem->Write<u8>(frame + kMustShow, 1);
}

// At every present: the frame time, smoothed over about 20 frames
void MeasurePresents() {
    using clock = std::chrono::steady_clock;
    static clock::time_point last{}; // (the game presents from one thread)
    static double ms = 100;
    const auto now = clock::now();
    ms += (std::min(std::chrono::duration<double, std::milli>(now - last).count(), 100.0) - ms) / 20;
    last = now;
    if (ms < 25)
        g_fast.store(true, std::memory_order_relaxed);
    else if (ms > 29)
        g_fast.store(false, std::memory_order_relaxed);
}

} // namespace

void InstallShowEveryFrame(core::Memory& mem, kernel::Kernel& kernel, u64 main_base, int fps_target) {
    if (const char* e = std::getenv("MUA3_SHOW_EVERY_FRAME"); fps_target <= 30 || (e && *e == '0')) // (0: test aid)
        return;
    if (!mem.IsValid(main_base + kFrameDone, 4) || mem.Read<u32>(main_base + kFrameDone) != 0xd101c3ff) {
        LOG_WARN("Patch", "unknown game build (main+{:#x}): late frames are dropped", kFrameDone);
        return;
    }
    g_mem = &mem;
    g_hook.pc = main_base + kFrameDone;
    g_hook.host = &FrameDone;
    g_hook.direct = true; // called with BL
    kernel.Cpus().Override(g_hook);
    LOG_INFO("Patch", "every frame the game computes is shown");
}

u64 PresentCount() { return g_presents.load(std::memory_order_relaxed); }

void LimitFrameRate() {
    g_presents.fetch_add(1, std::memory_order_relaxed);
    MeasurePresents();
    const core::Config& cfg = core::Sys().Cfg();
    const int limit = cfg.fps_limit;
    // The game's own limiter does it: a second one here dropped the frames the game computed above the limit, a few a
    // second at 116 of 120 (camera judder, #56).
    if (core::SetGameFrameLimit(core::Sys().Mem(), limit >= 30 && limit < cfg.fps_target ? limit : cfg.fps_target))
        return;
    if (limit <= 0 || limit >= cfg.fps_target)
        return;
    using clock = std::chrono::steady_clock;
    static clock::time_point deadline{}; // the game presents from one thread
    const auto period = std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(1.0 / limit));
    auto now = clock::now();
    if (deadline < now - 2 * period) // first frame, or after a stall (loading): start a new grid
        deadline = now;
    deadline += period;
    while ((now = clock::now()) < deadline) {
        const auto left = deadline - now;
        if (left > std::chrono::milliseconds(2))
            std::this_thread::sleep_until(deadline - std::chrono::milliseconds(1));
        else
            SwitchToThread();
    }
}

} // namespace hle
