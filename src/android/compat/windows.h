// Android build only (this folder is on the include path there, never on Windows): the handful of small Win32
// calls the shared runtime uses in passing (sleep, yield, thread names, tick counters, a few CRT names), as inline
// functions over bionic. Anything with real behaviour behind it (memory, files, sockets, threads, crypto) is ported
// in place with #if, not here.
#pragma once
#ifndef __ANDROID__
#error "src/android/compat is for the Android build"
#endif

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <pthread.h>
#include <sched.h>
#include <strings.h>
#include <sys/resource.h>
#include <unistd.h>

using BOOL = int;
using BYTE = std::uint8_t;
using WORD = std::uint16_t;
using DWORD = std::uint32_t;
using UINT = unsigned int;
using LONG = std::int32_t;
using ULONG = std::uint32_t;
using LONGLONG = std::int64_t;
using ULONGLONG = std::uint64_t;
using DWORD64 = std::uint64_t;
using HANDLE = void*;
#ifndef TRUE
#define TRUE 1
#define FALSE 0
#endif
#define INFINITE 0xFFFFFFFFu

union LARGE_INTEGER {
    struct {
        DWORD LowPart;
        LONG HighPart;
    };
    LONGLONG QuadPart;
};

inline void Sleep(DWORD ms) {
    timespec ts{time_t(ms / 1000), long(ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
    }
}
inline BOOL SwitchToThread() { return sched_yield() == 0; }
inline void YieldProcessor() { __asm__ __volatile__("yield"); }
inline DWORD GetCurrentThreadId() { return DWORD(gettid()); }
inline DWORD GetCurrentProcessId() { return DWORD(getpid()); }
// A thread "handle" is its pthread_t (an integer on bionic).
inline HANDLE GetCurrentThread() { return reinterpret_cast<HANDLE>(pthread_self()); }
inline void SetThreadDescription(HANDLE thread, const wchar_t* name) {
    char n[16]{}; // the kernel's limit: 15 characters
    for (int i = 0; i < 15 && name && name[i]; i++)
        n[i] = name[i] < 128 ? char(name[i]) : '?';
    pthread_setname_np(reinterpret_cast<pthread_t>(thread), n);
}

// Performance counter: nanoseconds of the monotonic clock.
inline BOOL QueryPerformanceFrequency(LARGE_INTEGER* f) {
    f->QuadPart = 1000000000LL;
    return TRUE;
}
inline BOOL QueryPerformanceCounter(LARGE_INTEGER* c) {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    c->QuadPart = LONGLONG(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
    return TRUE;
}

// Thread priority: nice values (raising a thread above 0 needs a privilege apps lack: such calls fail quietly).
#define THREAD_PRIORITY_LOWEST 8
#define THREAD_PRIORITY_BELOW_NORMAL 4
#define THREAD_PRIORITY_NORMAL 0
#define THREAD_PRIORITY_ABOVE_NORMAL (-4)
#define THREAD_PRIORITY_HIGHEST (-8)
#define THREAD_PRIORITY_TIME_CRITICAL (-16)
inline BOOL SetThreadPriority(HANDLE thread, int nice_value) {
    const pid_t tid = pthread_gettid_np(reinterpret_cast<pthread_t>(thread));
    return setpriority(PRIO_PROCESS, id_t(tid), nice_value) == 0;
}

inline int GetThreadPriority(HANDLE thread) {
    errno = 0;
    return getpriority(PRIO_PROCESS, id_t(pthread_gettid_np(reinterpret_cast<pthread_t>(thread))));
}
inline HANDLE GetCurrentProcess() { return nullptr; }
// The CPUs the process may run on, as a mask (64 at most).
inline BOOL GetProcessAffinityMask(HANDLE, unsigned long long* process, unsigned long long* system) {
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof(set), &set) != 0)
        return FALSE;
    unsigned long long mask = 0;
    for (int i = 0; i < 64; i++)
        if (CPU_ISSET(i, &set))
            mask |= 1ull << i;
    *process = *system = mask;
    return TRUE;
}

// UTF-8 to wide characters (32-bit here). Only CP_UTF8, no flags; a bad byte becomes U+FFFD.
#define CP_UTF8 65001
inline int MultiByteToWideChar(UINT, DWORD, const char* in, int in_size, wchar_t* out, int out_size) {
    const auto* p = reinterpret_cast<const unsigned char*>(in);
    const auto* end = p + (in_size < 0 ? std::strlen(in) + 1 : size_t(in_size));
    int n = 0;
    while (p < end) {
        std::uint32_t c = *p++;
        int more = c < 0x80 ? 0 : (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : (c >> 3) == 30 ? 3 : -1;
        if (more < 0 || end - p < more) {
            c = 0xFFFD;
            more = 0;
        } else if (more) {
            c &= 0x3Fu >> more;
            for (int i = 0; i < more; i++)
                c = (c << 6) | (*p++ & 0x3F);
        }
        if (out) {
            if (n >= out_size)
                return 0;
            out[n] = wchar_t(c);
        }
        n++;
    }
    return n;
}

// Font weights (menu text)
#define FW_LIGHT 300
#define FW_NORMAL 400
#define FW_MEDIUM 500
#define FW_SEMIBOLD 600
#define FW_BOLD 700
#define FW_EXTRABOLD 800
#define FW_BLACK 900

#include "crt_names.h"
