#include "android/device_status.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <android/log.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include "common/common.h"

namespace android {

namespace {

// ---------------------------------------------------------------- the crash line
double Now() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return double(ts.tv_sec) + double(ts.tv_nsec) * 1e-9;
}
const double g_start = Now(); // (as the log's own clock: both start when the library is loaded)

constexpr int kSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT};
struct sigaction g_old[32];

const char* Name(int sig) {
    switch (sig) {
    case SIGSEGV: return "SIGSEGV, a bad memory access";
    case SIGBUS: return "SIGBUS, a bad memory access";
    case SIGILL: return "SIGILL, an instruction the chip refused";
    case SIGFPE: return "SIGFPE, an arithmetic fault";
    case SIGABRT: return "SIGABRT, the program or a library stopped itself";
    }
    return "?";
}

// "libvulkan_freedreno.so+0x1a2b3c (symbol)" for an address, without allocating.
void Where(char* out, size_t size, std::uintptr_t addr) {
    Dl_info di{};
    if (addr && dladdr(reinterpret_cast<void*>(addr), &di) && di.dli_fname) {
        const char* base = std::strrchr(di.dli_fname, '/');
        std::snprintf(out, size, "%s+0x%zx%s%s%s", base ? base + 1 : di.dli_fname,
                      size_t(addr - reinterpret_cast<std::uintptr_t>(di.dli_fbase)), di.dli_sname ? " (" : "",
                      di.dli_sname ? di.dli_sname : "", di.dli_sname ? ")" : "");
    } else {
        std::snprintf(out, size, "0x%zx (in no library)", size_t(addr));
    }
}

// Nothing here allocates or takes the log's locks: the fault may have happened inside either. The line is appended
// to the log file directly (the log is opened for appending on Android, so later lines land after it).
void OnFatal(int sig, siginfo_t* info, void* ucv) {
    static std::atomic<bool> said{false};
    if (!said.exchange(true)) {
        const auto* uc = static_cast<const ucontext_t*>(ucv);
        const auto pc = std::uintptr_t(uc->uc_mcontext.pc), lr = std::uintptr_t(uc->uc_mcontext.regs[30]);
        char thread[32] = "?", at[320], from[320], line[1024];
        prctl(PR_GET_NAME, thread);
        Where(at, sizeof(at), pc);
        Where(from, sizeof(from), lr);
        const int n = std::snprintf(line, sizeof(line),
                                    "[%9.4f] [ERROR] [Crash:%d] fatal signal %d (%s), code %d, address 0x%zx, in thread \"%s\": at %s, "
                                    "called from %s. Android's crash record follows at the next start.\n",
                                    Now() - g_start, int(syscall(SYS_gettid)), sig, Name(sig), info ? info->si_code : 0,
                                    info ? size_t(reinterpret_cast<std::uintptr_t>(info->si_addr)) : size_t(0), thread, at, from);
        const int len = n < 0 ? 0 : n >= int(sizeof(line)) ? int(sizeof(line)) - 1 : n;
        const int fd = open("mua3.log", O_WRONLY | O_APPEND | O_CLOEXEC);
        if (fd >= 0) {
            (void)!write(fd, line, size_t(len));
            fsync(fd);
            close(fd);
        }
        __android_log_write(ANDROID_LOG_ERROR, "MUA3", line);
    }
    // On to whoever was there before: Android's crash reporter (the tombstone and the exit record).
    const struct sigaction& old = g_old[sig];
    if ((old.sa_flags & SA_SIGINFO) && old.sa_sigaction) {
        old.sa_sigaction(sig, info, ucv);
    } else if (old.sa_handler != SIG_DFL && old.sa_handler != SIG_IGN && old.sa_handler) {
        old.sa_handler(sig);
    } else {
        signal(sig, SIG_DFL); // (the fault happens again on return, with the system's default: the process ends)
    }
}

// ---------------------------------------------------------------- the status line
long ReadLong(const char* path) {
    long v = -1;
    if (FILE* f = std::fopen(path, "r")) {
        if (std::fscanf(f, "%ld", &v) != 1)
            v = -1;
        std::fclose(f);
    }
    return v;
}

// A "Key:   123 kB" line of a /proc file, in MB; -1 when it is not there.
long ProcMb(const char* path, const char* key) {
    long kb = -1;
    if (FILE* f = std::fopen(path, "r")) {
        char line[160];
        const size_t n = std::strlen(key);
        while (std::fgets(line, sizeof(line), f))
            if (!std::strncmp(line, key, n) && line[n] == ':') {
                std::sscanf(line + n + 1, "%ld", &kb);
                break;
            }
        std::fclose(f);
    }
    return kb < 0 ? -1 : kb >> 10;
}

struct Cluster {
    int first, last;
    long top_khz;
};

// Cores side by side with the same top clock are one cluster (they share one clock).
std::vector<Cluster> Clusters() {
    std::vector<Cluster> out;
    for (int c = 0; c < 64; c++) {
        char path[96];
        std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", c);
        const long top = ReadLong(path);
        if (top <= 0)
            continue;
        if (!out.empty() && out.back().top_khz == top && out.back().last == c - 1)
            out.back().last = c;
        else
            out.push_back({c, c, top});
    }
    return out;
}

const char* ThermalName(int status) {
    static const char* const kNames[] = {"none", "light", "moderate", "severe", "critical", "emergency", "shutdown"};
    return status >= 0 && status < int(std::size(kNames)) ? kNames[status] : "unknown";
}

void Run() {
    // The thermal calls came with Android 11 and 12 (this app starts on 10): looked up by name.
    using Acquire = void* (*)();
    using Status = int (*)(void*);
    using Headroom = float (*)(void*, int);
    const auto acquire = reinterpret_cast<Acquire>(dlsym(RTLD_DEFAULT, "AThermal_acquireManager"));
    const auto status = reinterpret_cast<Status>(dlsym(RTLD_DEFAULT, "AThermal_getCurrentThermalStatus"));
    const auto headroom = reinterpret_cast<Headroom>(dlsym(RTLD_DEFAULT, "AThermal_getThermalHeadroom"));
    void* manager = acquire ? acquire() : nullptr;
    const std::vector<Cluster> clusters = Clusters();
    const long total = ProcMb("/proc/meminfo", "MemTotal");
    if (clusters.empty())
        LOG_INFO("Device", "this phone does not let an app read its CPU clocks");
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(10));
        std::string heat = "thermal status unknown";
        if (manager && status) {
            const int s = status(manager);
            heat = s < 0 ? "thermal status unknown" : fmt::format("thermal status {} ({})", s, ThermalName(s));
            // (1.0 = the point where the system starts to slow the phone hard; not every phone reports it)
            if (const float h = headroom ? headroom(manager, 0) : NAN; std::isfinite(h))
                heat += fmt::format(", heat headroom used {:.0f}%", h * 100.0f);
        }
        std::string clocks;
        for (const Cluster& c : clusters) {
            char path[96];
            std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", c.first);
            const long now = ReadLong(path);
            std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_max_freq", c.first);
            const long limit = ReadLong(path);
            auto mhz = [](long khz) { return khz > 0 ? fmt::format("{}", khz / 1000) : std::string("?"); };
            clocks += fmt::format("{}cores {}-{} at {} of {} allowed (top {})", clocks.empty() ? "" : ", ", c.first, c.last, mhz(now),
                                  mhz(limit), mhz(c.top_khz));
        }
        LOG_INFO("Device", "{}; CPU MHz: {}; memory MB: this app {} in RAM and {} swapped out, phone free {} of {}", heat,
                 clocks.empty() ? "not readable" : clocks, ProcMb("/proc/self/status", "VmRSS"), ProcMb("/proc/self/status", "VmSwap"),
                 ProcMb("/proc/meminfo", "MemAvailable"), total);
    }
}

} // namespace

void InstallCrashLog() {
    for (int sig : kSignals) {
        struct sigaction sa{};
        sa.sa_sigaction = OnFatal;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&sa.sa_mask);
        // (libc's sigaction, on purpose: the Android runtime's own handler stays ahead of this one, so the faults it
        // raises and handles itself never come here)
        if (sigaction(sig, &sa, &g_old[sig]) != 0)
            LOG_WARN("Device", "no crash line for signal {}: {}", sig, std::strerror(errno));
    }
}

void StartDeviceStatus() {
    static std::atomic<bool> started{false};
    if (started.exchange(true))
        return;
    std::thread(Run).detach();
    // MUA3_CRASH_TEST=<seconds> (tests): a bad memory access in a thread of its own after that long, to see the crash
    // line and the next start's exit record.
    if (const char* e = std::getenv("MUA3_CRASH_TEST"))
        std::thread([s = std::atoi(e)] {
            prctl(PR_SET_NAME, "CrashTest");
            std::this_thread::sleep_for(std::chrono::seconds(s));
            *reinterpret_cast<volatile int*>(std::uintptr_t(0x10)) = 1;
        }).detach();
}

} // namespace android
