#include "core/hle/frame_limit.h"

#include <atomic>
#include <chrono>
#include <thread>
#include <windows.h>

#include "core/system.h"

namespace hle {

namespace {
std::atomic<bool (*)(double)> g_pacer{nullptr};
}

void SetFramePacer(bool (*wait)(double period_seconds)) {
    g_pacer = wait;
}

void LimitFrameRate() {
    const core::Config& cfg = core::Sys().Cfg();
    const int limit = cfg.fps_limit;
    if (limit <= 0 || limit >= cfg.fps_target)
        return;
    using clock = std::chrono::steady_clock;
    static clock::time_point deadline{}; // the game presents from one thread
    const auto period = std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(1.0 / limit));
    if (auto pacer = g_pacer.load(std::memory_order_relaxed); pacer && pacer(1.0 / limit)) {
        deadline = clock::now(); // (the timer's grid goes on from here if the pacer stops)
        return;
    }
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
