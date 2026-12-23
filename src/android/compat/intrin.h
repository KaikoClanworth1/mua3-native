// Android build only: the few x86 intrinsics shared code uses as hints or for diagnostics.
#pragma once
#include <cstdint>
#include <ctime>

#define _MM_HINT_T0 3
#define _MM_HINT_T1 2
#define _MM_HINT_T2 1
#define _MM_HINT_NTA 0
#define _mm_prefetch(p, hint) __builtin_prefetch((p), 0, (hint))
inline void _mm_pause() { __asm__ __volatile__("yield"); }
// A cheap monotonic counter (diagnostic timings only): nanoseconds.
inline std::uint64_t __rdtsc() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return std::uint64_t(ts.tv_sec) * 1000000000ull + std::uint64_t(ts.tv_nsec);
}
