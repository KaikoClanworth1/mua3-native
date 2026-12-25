#include "android/vsync_pacer.h"

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <thread>

#include <android/choreographer.h>
#include <android/looper.h>

#include "common/common.h"
#include "core/hle/frame_limit.h"

namespace android::vsync_pacer {

namespace {

std::mutex g_mutex;
std::condition_variable g_tick;
s64 g_last_ns = 0;       // the newest refresh signal (CLOCK_MONOTONIC, the time the system gives for the frame)
s64 g_period_ns = 0;     // the time between two signals, smoothed
u64 g_ticks = 0;

void OnFrame(int64_t frame_ns, void*) {
    {
        std::lock_guard lock(g_mutex);
        if (g_last_ns && frame_ns > g_last_ns) {
            const s64 d = frame_ns - g_last_ns;
            if (d < 50'000'000) // (a gap after a pause is not a period)
                g_period_ns = g_period_ns ? (g_period_ns * 7 + d) / 8 : d;
        }
        g_last_ns = frame_ns;
        g_ticks++;
    }
    g_tick.notify_all();
    AChoreographer_postFrameCallback64(AChoreographer_getInstance(), OnFrame, nullptr);
}

void Thread() {
    ALooper_prepare(0);
    AChoreographer* c = AChoreographer_getInstance();
    if (!c) {
        LOG_WARN("Pacer", "no refresh signal on this thread; capped frames are paced by a timer");
        return;
    }
    AChoreographer_postFrameCallback64(c, OnFrame, nullptr);
    for (;;)
        ALooper_pollOnce(-1, nullptr, nullptr, nullptr);
}

// One capped frame: returns at the first refresh signal that is a frame period (less half a refresh) after the one
// the frame before used. False with no signal in time (the app is not shown): the caller's timer paces then.
bool Wait(double period_s) {
    static s64 used_ns = 0; // (the game presents from one thread)
    static u64 logged = 0, frames = 0, waits = 0;
    const s64 period = s64(period_s * 1e9);
    std::unique_lock lock(g_mutex);
    const s64 half_refresh = (g_period_ns ? g_period_ns : 8'333'333) / 2;
    if (used_ns && g_last_ns - used_ns > 3 * period) // after a stall (loading): start from the next signal
        used_ns = 0;
    const s64 target = used_ns ? used_ns + period - half_refresh : g_last_ns + 1;
    const bool waited = g_last_ns < target;
    if (!g_tick.wait_for(lock, std::chrono::milliseconds(120), [&] { return g_last_ns >= target; })) {
        used_ns = 0;
        return false;
    }
    used_ns = g_last_ns;
    frames++;
    waits += waited;
    if (g_ticks - logged > 4000) { // (now and then, for the log: what the screen really does)
        LOG_INFO("Pacer", "refresh signal every {:.3f} ms; {} of the last {} capped frames waited for it", double(g_period_ns) / 1e6, waits, frames);
        logged = g_ticks;
        frames = waits = 0;
    }
    return true;
}

} // namespace

void Start() {
    if (const char* off = std::getenv("MUA3_NO_VSYNC_PACER"); off && off[0] == '1') // (tests: the timer)
        return;
    std::thread(Thread).detach();
    hle::SetFramePacer(Wait);
}

} // namespace android::vsync_pacer
