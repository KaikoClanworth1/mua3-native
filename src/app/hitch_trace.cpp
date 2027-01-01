// MUA3_HITCH_STACKS=<ms>: the long frames that no counter explains (#56). A thread of the highest priority watches the
// presents. When one is late it takes two snapshots, 25 ms apart, of every thread: the stack (raw addresses, named only
// after the frame is over), its state and wait reason from the kernel, and the cycles it ran in between.
#include "app/hitch_trace.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "common/common.h"
#include "core/hle/frame_limit.h"

#ifdef _WIN32
#include <windows.h>
// after windows.h
#include <dbghelp.h>
#include <tlhelp32.h>

namespace app {
namespace {

constexpr int kThreads = 400, kDepth = 24;
struct Snap {
    DWORD tid;
    HANDLE h;
    DWORD64 pc[kDepth];
    int n;
    ULONG64 cycles;
    int state, reason; // KTHREAD_STATE, KWAIT_REASON
};
struct Threads { // opened ahead: nothing is opened or allocated while the game stands still
    DWORD tid[kThreads];
    HANDLE h[kThreads];
    int n = 0;
} g_threads;
Snap g_snap[2][kThreads];
int g_count[2];
u32 g_hard[2]; // pages this process had to read from disk so far
std::vector<u8> g_info(8 << 20);

// The fields used here of SYSTEM_PROCESS_INFORMATION / SYSTEM_THREAD_INFORMATION (x64)
constexpr size_t kProcThreads = 4, kProcHard = 0x10, kProcId = 0x50, kProcSize = 0x100, kThreadSize = 0x50, kThreadId = 0x30, kThreadState = 0x44,
                 kThreadReason = 0x48;

void RefreshThreads() {
    for (int i = 0; i < g_threads.n; i++)
        CloseHandle(g_threads.h[i]);
    g_threads.n = 0;
    const HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (s == INVALID_HANDLE_VALUE)
        return;
    THREADENTRY32 e{sizeof(e)};
    for (BOOL ok = Thread32First(s, &e); ok && g_threads.n < kThreads; ok = Thread32Next(s, &e))
        if (e.th32OwnerProcessID == GetCurrentProcessId() && e.th32ThreadID != GetCurrentThreadId())
            if (HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, e.th32ThreadID)) {
                g_threads.tid[g_threads.n] = e.th32ThreadID;
                g_threads.h[g_threads.n++] = h;
            }
    CloseHandle(s);
}

u32 States(Snap* out, int count) {
    using Query = LONG(WINAPI*)(int, void*, ULONG, ULONG*);
    static const auto query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQuerySystemInformation"));
    ULONG got = 0;
    if (!query || query(5, g_info.data(), ULONG(g_info.size()), &got) < 0)
        return 0;
    u32 hard = 0;
    const auto at = [](const u8* p, size_t o) { u32 v; std::memcpy(&v, p + o, 4); return v; };
    for (const u8* p = g_info.data();; p += at(p, 0)) {
        if (at(p, kProcId) == GetCurrentProcessId()) {
            hard = at(p, kProcHard);
            for (u32 i = 0; i < at(p, kProcThreads); i++) {
                const u8* t = p + kProcSize + i * kThreadSize;
                for (int k = 0; k < count; k++)
                    if (out[k].tid == at(t, kThreadId))
                        out[k].state = int(at(t, kThreadState)), out[k].reason = int(at(t, kThreadReason));
            }
        }
        if (!at(p, 0))
            break;
    }
    return hard;
}

void Take(int which) {
    Snap* out = g_snap[which];
    const int count = g_count[which] = g_threads.n;
    for (int i = 0; i < count; i++) {
        out[i] = {g_threads.tid[i], g_threads.h[i], {}, 0, 0, -1, -1};
        QueryThreadCycleTime(out[i].h, &out[i].cycles);
    }
    g_hard[which] = States(out, count);
    for (int i = 0; i < count; i++) {
        Snap& s = out[i];
        if (SuspendThread(s.h) == DWORD(-1))
            continue;
        CONTEXT c{};
        c.ContextFlags = CONTEXT_FULL;
        if (GetThreadContext(s.h, &c))
            while (s.n < kDepth && c.Rip) {
                s.pc[s.n++] = c.Rip;
                DWORD64 image = 0, frame = 0;
                void* data = nullptr;
                RUNTIME_FUNCTION* fn = RtlLookupFunctionEntry(c.Rip, &image, nullptr);
                __try {
                    if (!fn) {
                        c.Rip = *reinterpret_cast<DWORD64*>(c.Rsp);
                        c.Rsp += 8;
                    } else
                        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, c.Rip, fn, &c, &data, &frame, nullptr);
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                    break;
                }
            }
        ResumeThread(s.h);
    }
}

std::string Name(DWORD64 pc) {
    alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256]{};
    auto* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 255;
    DWORD64 disp = 0;
    if (SymFromAddr(GetCurrentProcess(), pc, &disp, sym))
        return fmt::format("{}+{:#x}", std::string(sym->Name).substr(0, 70), disp);
    return fmt::format("{:#x}", pc);
}

void Report(double late_ms, double total_ms) {
    static const char* kStates[] = {"init", "ready", "RUNNING", "standby", "term", "wait", "transition", "deferred-ready", "gate-wait"};
    std::string s;
    for (int i = 0; i < g_count[0]; i++) {
        const Snap &a = g_snap[0][i], &b = g_snap[1][i];
        const double mc = double(b.cycles - a.cycles) / 1e6;
        PWSTR w = nullptr;
        std::string name;
        if (SUCCEEDED(GetThreadDescription(a.h, &w)) && w) {
            for (const wchar_t* p = w; *p; p++)
                name += char(*p);
            LocalFree(w);
        }
        const auto state = [&](const Snap& x) {
            return x.state == 5 ? fmt::format("wait({})", x.reason) : std::string(x.state >= 0 && x.state < 9 ? kStates[x.state] : "?");
        };
        s += fmt::format("\n  {} {} {} -> {}, {:.1f} Mcycles:", a.tid, name, state(a), state(b), mc);
        for (int k = 0; k < a.n; k++)
            s += " < " + Name(a.pc[k]);
        if (std::memcmp(a.pc, b.pc, sizeof(a.pc)) != 0) {
            s += "\n      25 ms later:";
            for (int k = 0; k < b.n && k < 10; k++)
                s += " < " + Name(b.pc[k]);
        }
    }
    LOG_WARN("HitchTrace", "nothing presented for {:.1f} ms when looked at, {:.1f} ms in all; pages read from disk: {} in 25 ms, {} since the start{}",
             late_ms, total_ms, g_hard[1] - g_hard[0], g_hard[1], s);
}

} // namespace

void StartHitchTrace() {
    const char* e = std::getenv("MUA3_HITCH_STACKS");
    const int limit = e ? std::atoi(e) : 0;
    if (limit <= 0)
        return;
    std::thread([limit] {
        SetThreadDescription(GetCurrentThread(), L"Hitch trace");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
        SymInitialize(GetCurrentProcess(), nullptr, TRUE);
        using clock = std::chrono::steady_clock;
        const auto ms = [](clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
        u64 seen = 0;
        int steady = 0, reports = 0;
        auto last = clock::now(), refreshed = last;
        while (reports < 25) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            const auto now = clock::now();
            if (const u64 n = hle::PresentCount(); n != seen) {
                steady = ms(now - last) < 40 ? steady + 1 : 0;
                seen = n, last = now;
                if (now - refreshed > std::chrono::seconds(5)) {
                    RefreshThreads();
                    refreshed = clock::now();
                }
                continue;
            }
            if (steady < 120 || ms(now - last) < limit || !g_threads.n) // (after about a second of even frames)
                continue;
            const double late = ms(now - last);
            Take(0);
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
            Take(1);
            while (hle::PresentCount() == seen)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            const double total = ms(clock::now() - last);
            Report(late, total);
            reports++;
            steady = 0;
            seen = hle::PresentCount(), last = clock::now();
        }
    }).detach();
    LOG_INFO("HitchTrace", "on: thread stacks when nothing is presented for {} ms", limit);
}

} // namespace app
#else
namespace app {
void StartHitchTrace() {}
} // namespace app
#endif
