// Android's performance hints (ADPF) for the game's frame threads: the system is told how long a frame's work took
// against the 60 fps budget, so it can pick clocks and cores for that work instead of guessing from load. The aim is
// the same frame rate with less heat. A normal app API (APerformanceHint, Android 13+); looked up at run time because
// the app is built for Android 10.
//
// Which threads: the game's own threads ("g:...") and the renderer's ("GPU"), the six that used most CPU in the last
// ten seconds. What is reported, four times a second: the busiest of them's CPU time a presented frame.
//
// A test switch for now: MUA3_ADPF=1 (2 = also ask for power efficiency, Android 15+).
#include "android/perf_hint.h"

#include <dlfcn.h>
#include <sched.h>
#include <dirent.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "common/common.h"
#include "gpu/gpu.h"

namespace android::perf_hint {
namespace {

struct Api {
    void* (*get_manager)() = nullptr;
    void* (*create)(void*, const int32_t*, size_t, int64_t) = nullptr;
    int (*report)(void*, int64_t) = nullptr;
    int (*set_threads)(void*, const int32_t*, size_t) = nullptr; // Android 14+
    int (*prefer_efficiency)(void*, bool) = nullptr;             // Android 15+
    void (*close)(void*) = nullptr;
};

struct Seen {
    std::string name;
    u64 ticks = 0; // utime + stime, 100 a second
};

std::map<int, Seen> Threads() {
    std::map<int, Seen> out;
    DIR* d = opendir("/proc/self/task");
    if (!d)
        return out;
    while (dirent* e = readdir(d)) {
        const int tid = std::atoi(e->d_name);
        if (tid <= 0)
            continue;
        char path[64], buf[512];
        std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
        FILE* f = std::fopen(path, "r");
        if (!f)
            continue;
        const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
        std::fclose(f);
        buf[n] = 0;
        const char* open = std::strchr(buf, '(');
        const char* close = std::strrchr(buf, ')');
        if (!open || !close || close < open)
            continue;
        Seen s;
        s.name.assign(open + 1, close);
        unsigned long long ut = 0, st = 0;
        // after ")": state ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt utime stime
        if (std::sscanf(close + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &ut, &st) == 2)
            s.ticks = ut + st;
        out[tid] = std::move(s);
    }
    closedir(d);
    return out;
}

bool Ours(const std::string& name) { return name.rfind("g:", 0) == 0 || name == "GPU"; }

void Run(int mode) {
    void* lib = dlopen("libandroid.so", RTLD_NOW);
    Api api;
    if (lib) {
        api.get_manager = reinterpret_cast<decltype(api.get_manager)>(dlsym(lib, "APerformanceHint_getManager"));
        api.create = reinterpret_cast<decltype(api.create)>(dlsym(lib, "APerformanceHint_createSession"));
        api.report = reinterpret_cast<decltype(api.report)>(dlsym(lib, "APerformanceHint_reportActualWorkDuration"));
        api.set_threads = reinterpret_cast<decltype(api.set_threads)>(dlsym(lib, "APerformanceHint_setThreads"));
        api.prefer_efficiency = reinterpret_cast<decltype(api.prefer_efficiency)>(dlsym(lib, "APerformanceHint_setPreferPowerEfficiency"));
        api.close = reinterpret_cast<decltype(api.close)>(dlsym(lib, "APerformanceHint_closeSession"));
    }
    void* manager = api.get_manager && api.create && api.report ? api.get_manager() : nullptr;
    if (!manager) {
        LOG_INFO("Main", "performance hints: not offered by this Android");
        return;
    }
    // Of a 16.7 ms frame: room for the present. MUA3_ADPF_TARGET_MS (tests): a lower target makes the system see the
    // reported average as over budget, so it raises clocks; late frames come from single long frames, not the average.
    const char* target_env = std::getenv("MUA3_ADPF_TARGET_MS");
    const int64_t kTarget = target_env ? std::max<int64_t>(1, std::atoll(target_env)) * 1'000'000 : 14'000'000;
    constexpr size_t kThreads = 6;
    void* session = nullptr;
    std::vector<int32_t> tids;
    std::map<int, Seen> picked_at, last = Threads();
    u64 last_frames = gpu::G().presents.load();
    auto next_pick = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    picked_at = last;
    u64 reports = 0, sum_ns = 0, worst_ns = 0;
    auto next_log = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        const auto now = std::chrono::steady_clock::now();
        std::map<int, Seen> cur = Threads();
        const u64 frames = gpu::G().presents.load();
        if (now >= next_pick) { // the six busiest frame threads of the last ten seconds
            next_pick = now + std::chrono::seconds(10);
            std::vector<std::pair<u64, int>> use;
            for (auto& [tid, s] : cur)
                if (Ours(s.name))
                    if (auto it = picked_at.find(tid); it != picked_at.end() && s.ticks > it->second.ticks)
                        use.emplace_back(s.ticks - it->second.ticks, tid);
            std::sort(use.rbegin(), use.rend());
            std::vector<int32_t> want;
            for (size_t i = 0; i < use.size() && i < kThreads; i++)
                want.push_back(use[i].second);
            std::sort(want.begin(), want.end());
            picked_at = cur;
            if (!want.empty() && want != tids) {
                if (session && api.set_threads && api.set_threads(session, want.data(), want.size()) == 0) {
                    tids = want;
                } else {
                    if (session && api.close)
                        api.close(session);
                    session = api.create(manager, want.data(), want.size(), kTarget);
                    tids = session ? want : std::vector<int32_t>{};
                    if (session && mode >= 2 && api.prefer_efficiency)
                        api.prefer_efficiency(session, true);
                    if (!session)
                        LOG_WARN("Main", "performance hints: no session for {} threads", want.size());
                }
                if (session) {
                    std::string names;
                    for (int32_t t : tids)
                        names += fmt::format(" {}({})", cur[t].name, t);
                    LOG_INFO("Main", "performance hints: session over{}", names);
                }
            }
        }
        if (session && frames > last_frames) {
            u64 busiest = 0;
            for (int32_t t : tids)
                if (auto a = last.find(t), b = cur.find(t); a != last.end() && b != cur.end() && b->second.ticks > a->second.ticks)
                    busiest = std::max(busiest, b->second.ticks - a->second.ticks);
            // (ticks are 10 ms: over a quarter second and 15 frames this is coarse, but it averages out)
            const int64_t ns = int64_t(busiest * 10'000'000ull / (frames - last_frames));
            if (ns > 0) {
                api.report(session, ns);
                reports++, sum_ns += u64(ns), worst_ns = std::max(worst_ns, u64(ns));
            }
        }
        last = std::move(cur);
        last_frames = frames;
        if (now >= next_log && reports) {
            next_log = now + std::chrono::seconds(30);
            LOG_INFO("Main", "performance hints: {} reports, busiest thread {:.1f} ms a frame on average, {:.1f} at most (target {:.0f})",
                     reports, double(sum_ns) / double(reports) / 1e6, double(worst_ns) / 1e6, double(kTarget) / 1e6);
            reports = sum_ns = worst_ns = 0;
        }
    }
}

// MUA3_PRIME=n (tests): the n busiest frame threads may only run on the fastest cores (the ones with the highest
// top clock), picked again every ten seconds; a thread that drops out of the n gets every core back. To see whether
// frames that run long on the middle cores fit the frame on the fast ones.
void RunPrime(int count) {
    cpu_set_t fast, all;
    CPU_ZERO(&fast);
    CPU_ZERO(&all);
    long best = 0;
    std::vector<std::pair<int, long>> cores;
    for (int c = 0; c < 64; c++) {
        char path[96];
        std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", c);
        FILE* f = std::fopen(path, "r");
        if (!f)
            continue;
        long khz = 0;
        if (std::fscanf(f, "%ld", &khz) == 1) {
            cores.emplace_back(c, khz);
            best = std::max(best, khz);
            CPU_SET(c, &all);
        }
        std::fclose(f);
    }
    std::string names;
    for (auto& [c, khz] : cores)
        if (khz == best) {
            CPU_SET(c, &fast);
            names += fmt::format(" {}", c);
        }
    if (cores.empty() || CPU_COUNT(&fast) == int(cores.size())) {
        LOG_INFO("Main", "fast cores: no faster group among {} cores", cores.size());
        return;
    }
    LOG_INFO("Main", "fast cores:{} ({} MHz); the {} busiest frame threads go there", names, best / 1000, count);
    std::map<int, Seen> at = Threads();
    std::vector<int> pinned;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(10));
        std::map<int, Seen> cur = Threads();
        std::vector<std::pair<u64, int>> use;
        for (auto& [tid, s] : cur)
            if (Ours(s.name))
                if (auto it = at.find(tid); it != at.end() && s.ticks > it->second.ticks)
                    use.emplace_back(s.ticks - it->second.ticks, tid);
        std::sort(use.rbegin(), use.rend());
        std::vector<int> want;
        for (size_t i = 0; i < use.size() && i < size_t(count); i++)
            want.push_back(use[i].second);
        std::sort(want.begin(), want.end());
        at = std::move(cur);
        if (want == pinned)
            continue;
        for (int t : pinned)
            if (std::find(want.begin(), want.end(), t) == want.end())
                sched_setaffinity(t, sizeof(all), &all);
        std::string who;
        for (int t : want) {
            const int r = sched_setaffinity(t, sizeof(fast), &fast);
            who += fmt::format(" {}({}){}", at[t].name, t, r == 0 ? "" : " refused");
        }
        pinned = want;
        LOG_INFO("Main", "fast cores: now{}", who);
    }
}

} // namespace

void Start() {
    if (const char* p = std::getenv("MUA3_PRIME"); p && std::atoi(p) > 0)
        std::thread(RunPrime, std::atoi(p)).detach();
    const char* e = std::getenv("MUA3_ADPF");
    const int mode = e ? std::atoi(e) : 0;
    if (mode <= 0)
        return;
    std::thread(Run, mode).detach();
}

} // namespace android::perf_hint
