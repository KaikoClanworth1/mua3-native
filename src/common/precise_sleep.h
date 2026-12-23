#pragma once
#include <windows.h>

#include <chrono>
#include <thread>

namespace common {

// Sleeps `us` microseconds on a high-resolution timer. Sleep and sleep_for follow the process's timer resolution, and
// Windows 11 may take the 1 ms that timeBeginPeriod asked for away while the game runs: a "1 ms" sleep then takes
// 10-15 ms. These timers don't depend on it.
inline void PreciseSleepUs(long long us) {
#ifndef _WIN32
    timespec ts{time_t(us / 1000000), long(us % 1000000) * 1000L};
    while (clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, &ts) == EINTR) {
    }
#else
    struct Timer {
        HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        ~Timer() {
            if (h)
                CloseHandle(h);
        }
    };
    static thread_local Timer timer;
    LARGE_INTEGER due;
    due.QuadPart = -us * 10;
    if (timer.h && SetWaitableTimer(timer.h, &due, 0, nullptr, nullptr, FALSE))
        WaitForSingleObject(timer.h, INFINITE);
    else
        std::this_thread::sleep_for(std::chrono::microseconds(us));
#endif
}

} // namespace common
