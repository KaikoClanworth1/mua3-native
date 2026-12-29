#include "common/crash.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <thread>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dbghelp.h>

#pragma comment(lib, "dbghelp.lib")

#ifndef MUA3_VERSION
#define MUA3_VERSION "dev"
#endif

namespace common {

namespace {

std::string Stamp() {
    const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm tm{};
    localtime_s(&tm, &now);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y%m%d_%H%M%S", &tm);
    return buf;
}

std::string ModuleOf(u64 addr, u64& offset) {
    HMODULE mod = nullptr;
    char name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(addr), &mod)) {
        GetModuleFileNameA(mod, name, MAX_PATH);
        offset = addr - u64(mod);
    } else {
        offset = addr;
    }
    const char* base = std::max(std::strrchr(name, '\\'), std::strrchr(name, '/'));
    return base ? base + 1 : name;
}

const char* ExceptionName(DWORD code) {
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION: return "access violation";
    case EXCEPTION_STACK_OVERFLOW: return "stack overflow";
    case EXCEPTION_ILLEGAL_INSTRUCTION: return "illegal instruction";
    case EXCEPTION_INT_DIVIDE_BY_ZERO: return "integer divide by zero";
    case 0xE06D7363: return "C++ exception";
    case 0xC0000409: return "stack buffer overrun / fail fast";
    default: return "exception";
    }
}

// The driver notes: rings written without locks. An entry's `seq` is its number + 1, 0 while it is being filled in; a
// reader takes an entry only if `seq` is the same before and after.
struct NoteEntry {
    std::atomic<u64> seq{0}, hash{0}, begin{0}, end{0}; // (QueryPerformanceCounter; end 0: the call has not returned)
    std::atomic<const char*> stage{nullptr};
    std::atomic<u32> bytes{0}, thread{0};
};
constexpr u64 kNotes = 64;
struct NoteRing {
    std::atomic<u64> next{0};
    NoteEntry e[kNotes];
};
NoteRing g_compute_notes, g_draw_notes, g_dispatch_notes; // (apart: a level's drawing shaders would push the compute ones out)

u64 Qpc() {
    LARGE_INTEGER v;
    QueryPerformanceCounter(&v);
    return u64(v.QuadPart);
}

u64 AddNote(NoteRing& r, const char* stage, u64 hash, u32 bytes) {
    const u64 n = r.next.fetch_add(1);
    NoteEntry& e = r.e[n % kNotes];
    e.seq = 0;
    e.hash = hash;
    e.stage = stage;
    e.bytes = bytes;
    e.thread = GetCurrentThreadId();
    e.end = 0;
    e.begin = Qpc();
    e.seq = n + 1;
    return n;
}

// Newest first: the last `show` entries, and older ones only if their call has not returned.
std::string NoteLines(const NoteRing& r, u64 show, u64 now, double per_ms, bool dispatch) {
    std::string text;
    const u64 next = r.next;
    for (u64 k = 0; k < kNotes && k < next; k++) {
        const u64 n = next - 1 - k;
        const NoteEntry& e = r.e[n % kNotes];
        if (e.seq != n + 1)
            continue;
        const u64 hash = e.hash, begin = e.begin, end = e.end;
        const char* stage = e.stage;
        const u32 bytes = e.bytes, thread = e.thread;
        if (e.seq != n + 1 || (k >= show && (dispatch || end)))
            continue;
        const auto ago = [&](u64 t) { return now > t ? double(now - t) / per_ms : 0.0; };
        if (dispatch)
            text += fmt::format("  {} {:016x}, {:.0f} ms before\n", stage, hash, ago(begin));
        else if (!end)
            text += fmt::format("  {} {:016x} ({} bytes): STILL BEING MADE after {:.0f} ms, on thread {}\n", stage, hash,
                                bytes, ago(begin), thread);
        else
            text += fmt::format("  {} {:016x} ({} bytes): done {:.0f} ms before, took {:.1f} ms\n", stage, hash, bytes,
                                ago(end), end > begin ? double(end - begin) / per_ms : 0.0);
    }
    return text;
}

// Empty where nothing was noted (the launcher, a crash before the first shader).
std::string DriverNotes() {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    const double per_ms = double(f.QuadPart) / 1000.0;
    const u64 now = Qpc();
    std::string text;
    const auto add = [&](const char* title, const NoteRing& r, u64 show, bool dispatch) {
        if (const std::string lines = NoteLines(r, show, now, per_ms, dispatch); !lines.empty())
            text += fmt::format("{} ({} in all), newest first:\n{}", title, r.next.load(), lines);
    };
    add("compute shaders handed to the graphics driver", g_compute_notes, 16, false);
    add("compute shaders run for the first time", g_dispatch_notes, 12, true);
    add("drawing shaders handed to the graphics driver", g_draw_notes, 8, false);
    return text;
}

// Test aid, MUA3_TEST_SHADER_CRASH=<hash>[,<ms>]: a crash on purpose at that shader: inside the note, before the driver
// is called, or <ms> later on a thread of its own, as when a driver's own compile thread crashes.
void TestShaderCrash(u64 hash) {
    static const char* const env = std::getenv("MUA3_TEST_SHADER_CRASH");
    if (!env)
        return;
    char* end = nullptr;
    if (std::strtoull(env, &end, 16) != hash)
        return;
    const auto crash = [] { *reinterpret_cast<volatile int*>(8) = 0; };
    if (*end != ',')
        crash();
    std::thread([crash, ms = std::atoi(end + 1)] {
        Sleep(DWORD(ms));
        crash();
    }).detach();
}

std::string g_app;
std::function<void(const fs::path&)> g_after;

LONG WINAPI Filter(EXCEPTION_POINTERS* ep) {
    static std::atomic<bool> once{false};
    if (once.exchange(true))
        return EXCEPTION_CONTINUE_SEARCH;
    const fs::path s = WriteCrashReport(g_app, ep, "unhandled exception");
    if (g_after)
        g_after(s);
    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

const char* Version() { return MUA3_VERSION; }

DriverShaderNote::DriverShaderNote(const char* stage, u64 hash, size_t bytes) : compute_(stage[0] == 'c') {
    ticket_ = AddNote(compute_ ? g_compute_notes : g_draw_notes, stage, hash, u32(bytes));
    TestShaderCrash(hash);
}

DriverShaderNote::~DriverShaderNote() {
    NoteEntry& e = (compute_ ? g_compute_notes : g_draw_notes).e[ticket_ % kNotes];
    if (e.seq == ticket_ + 1) // (else 64 newer ones have come since)
        e.end = Qpc();
}

void NoteFirstDispatch(u64 hash) { AddNote(g_dispatch_notes, "cs", hash, 0); }

fs::path WriteCrashReport(const std::string& app, _EXCEPTION_POINTERS* ep, const std::string& reason) {
    std::error_code ec;
    fs::create_directories("crashes", ec);
    const std::string base = "crashes/" + app + "_" + Stamp();
    std::string text = fmt::format("{} crashed: {}\nversion {}\n", app, reason, Version());
    if (ep && ep->ExceptionRecord) {
        const auto* er = ep->ExceptionRecord;
        u64 off = 0;
        const std::string mod = ModuleOf(u64(er->ExceptionAddress), off);
        text += fmt::format("{} {:#x} at {}+{:#x}", ExceptionName(er->ExceptionCode), u32(er->ExceptionCode), mod, off);
        if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2)
            text += fmt::format(" ({} {:#x})", er->ExceptionInformation[0] == 1 ? "writing" : er->ExceptionInformation[0] == 8 ? "executing" : "reading",
                                er->ExceptionInformation[1]);
        text += "\nthread " + std::to_string(GetCurrentThreadId()) + "\nstack:\n";
        // The crashing thread's stack, as module+offset (names need the pdb, which the dump can be opened with).
        CONTEXT ctx = *ep->ContextRecord;
        for (int i = 0; i < 40 && ctx.Rip; i++) {
            u64 o = 0;
            const std::string m = ModuleOf(ctx.Rip, o);
            text += fmt::format("  #{:<2} {}+{:#x}\n", i, m, o);
            DWORD64 image = 0;
            RUNTIME_FUNCTION* fn = RtlLookupFunctionEntry(ctx.Rip, &image, nullptr);
            if (!fn) {
                if (!ctx.Rsp)
                    break;
                ctx.Rip = *reinterpret_cast<DWORD64*>(ctx.Rsp);
                ctx.Rsp += 8;
                continue;
            }
            void* handler = nullptr;
            DWORD64 frame = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, ctx.Rip, fn, &ctx, &handler, &frame, nullptr);
        }
    }
    text += DriverNotes(); // (after the stack: the reports read the lines above by position)
    LOG_ERROR("Crash", "{}", text); // (errors are written to the log file at once)
    // Minidump: thread stacks and module list, a few MB (no game memory).
    HANDLE f = CreateFileA((base + ".dmp").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION mei{GetCurrentThreadId(), ep, FALSE};
        MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f,
                          MINIDUMP_TYPE(MiniDumpNormal | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules),
                          ep ? &mei : nullptr, nullptr, nullptr);
        CloseHandle(f);
    }
    std::ofstream(base + ".txt") << text;
    // Keep the newest ten crashes.
    std::vector<fs::path> old;
    for (auto& e : fs::directory_iterator("crashes", ec))
        if (e.path().extension() == ".txt" && e.path().filename().string().rfind(app + "_", 0) == 0)
            old.push_back(e.path());
    std::sort(old.begin(), old.end());
    for (size_t i = 0; i + 10 < old.size(); i++) {
        fs::remove(old[i], ec);
        fs::remove(fs::path(old[i]).replace_extension(".dmp"), ec);
    }
    return base + ".txt";
}

void InstallCrashHandler(const std::string& app, std::function<void(const fs::path&)> after) {
    g_app = app;
    g_after = std::move(after);
    SetUnhandledExceptionFilter(Filter);
    ULONG guarantee = 64 * 1024; // stack left for the filter after a stack overflow
    SetThreadStackGuarantee(&guarantee);
}

void RotateLog(const std::string& name, int keep) {
    std::error_code ec;
    const fs::path cur = name + ".log";
    if (fs::exists(cur, ec) && fs::file_size(cur, ec) > 0) {
        fs::create_directories("logs", ec);
        fs::rename(cur, fs::path("logs") / (name + "_" + Stamp() + ".log"), ec);
    }
    std::vector<fs::path> logs;
    for (auto& e : fs::directory_iterator("logs", ec))
        if (e.path().filename().string().rfind(name + "_", 0) == 0)
            logs.push_back(e.path());
    std::sort(logs.begin(), logs.end());
    for (size_t i = 0; i + keep < logs.size(); i++)
        fs::remove(logs[i], ec);
}

} // namespace common
