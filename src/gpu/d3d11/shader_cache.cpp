#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <thread>
#include <chrono>
#include <unordered_set>
#include <fstream>
#include <sstream>
#include <shared_mutex>
#include "gpu/d3d11/shader_cache.h"
#include "common/crash.h"
#include "core/system.h"
#include "gpu/dxbc/dxbc.h"
#include "gpu/gpu.h"
#include "gpu/shader/anticipate.h"
#include "gpu/shader/known_programs.h"
#include "gpu/shader/maxwell_isa.h"
#include "loader/formats.h"
#include "platform/gpu_pick.h"

#include <cctype>
#include <cstdlib>
#include <d3dcompiler.h>
#include <windows.h>

#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "version.lib")
#include <delayimp.h>

// The HLSL compiler: d3dcompiler_47.dll is delay-loaded (mua3's link: /DELAYLOAD), and this hook picks the file at the
// first D3DCompile from anywhere in the process: the copy next to mua3.exe (Microsoft's, shipped with the release),
// else the system's. Under Proton / Wine the system's is vkd3d-shader's HLSL compiler, which lacks parts of the
// language our shaders use; Microsoft's runs there as it does on Windows. Logged once: which file, which version.
namespace {
// The compile server child (and the one-shot compile child): its stdout / stderr are the reply pipe, so the loader
// must not log there (a log line in the pipe read as a reply header made every loop shader "no reply" since 543b19d,
// on Windows too, and they all fell back to the direct backend).
bool g_quiet_loader = false;
// MUA3_SHADER_TIMES=<file>: how the worker's current shader got its bytecode (Compile sets it, Build writes the line)
thread_local const char* t_path = "";
// FXC children (compile server, one-shot): below normal in game (the game's threads first), this process's own class in
// the setup's shader step, where its in-process workers have it too (with the children below them, those only got the
// CPU when the in-process work ran out: a 7 s loop shader took ~100 s). The setup starts the step below normal.
bool g_setup_children = false;
DWORD ServerPriority() {
    const DWORD own = g_setup_children ? GetPriorityClass(GetCurrentProcess()) : 0; // (0: the call failed)
    return own ? own : BELOW_NORMAL_PRIORITY_CLASS;
}
// Wine (Steam Deck), 8 logical CPUs or fewer, or less than 20 GB of memory (a 16 GB PC: the setup's shader step gets one
// worker per 2 GB free, so a 16-thread one ran 3 workers for 62 min, a fuller one 1 worker for hours, #68): the test that picks On demand, by the machine's CPU count rather than
// this process's affinity, so a compile server or a test run on part of the CPUs builds the same bytecode.
bool SmallMachine() {
    static const bool small_pc = [] {
        DWORD_PTR mask = 0, sys = 0;
        const unsigned cpus = GetProcessAffinityMask(GetCurrentProcess(), &mask, &sys)
                                  ? unsigned(std::popcount(u64(sys)))
                                  : std::thread::hardware_concurrency();
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        const bool wine = ntdll && GetProcAddress(ntdll, "wine_get_version") != nullptr;
        MEMORYSTATUSEX ms{sizeof(ms)};
        u64 total_gb = GlobalMemoryStatusEx(&ms) ? ms.ullTotalPhys >> 30 : 64;
        if (const char* e = std::getenv("MUA3_TEST_MEMORY_GB"); e && std::atoi(e) > 0) // developer test
            total_gb = u64(std::atoi(e));
        const bool low_memory = total_gb < 20;
        return wine || (cpus && cpus <= 8) || low_memory;
    }();
    return small_pc;
}
// FXC flags for loop shaders: OPTIMIZATION_LEVEL1, as for every other shader. From v0.4.6 to v0.4.19 PCs with 8 logical
// CPUs or fewer, under 20 GB of memory or few workers (and Wine) built them with D3DCOMPILE_SKIP_OPTIMIZATION, 4-5 times
// faster (1.1 s instead of 4.9 s for a light program). That code is wrong: the tile light programs drew black
// rectangles around moving lights (GitHub #66; on an RTX 4080 SUPER too with MUA3_FXC_SKIPOPT_LOOPS=1, with or without
// the mark for the driver), and AMD's Windows driver hung on it. MUA3_FXC_SKIPOPT_LOOPS=1: as it was, for tests.
bool SkipLoopOptimisation() {
    static const bool skip = [] {
        const char* e = std::getenv("MUA3_FXC_SKIPOPT_LOOPS");
        return e && *e == '1';
    }();
    return skip;
}
UINT LoopFxcFlags() {
    return SkipLoopOptimisation() ? UINT(D3DCOMPILE_SKIP_OPTIMIZATION | D3DCOMPILE_IEEE_STRICTNESS)
                                  : UINT(D3DCOMPILE_OPTIMIZATION_LEVEL1 | D3DCOMPILE_IEEE_STRICTNESS);
}
std::mutex g_times_mutex;
FILE* TimesFile() {
    static FILE* f = [] {
        const char* p = std::getenv("MUA3_SHADER_TIMES");
        FILE* f = p && *p ? std::fopen(p, "w") : nullptr;
        if (f) // (path "create": the driver's CreateVertex/Pixel/ComputeShader of that bytecode; compile_ms is its time)
            std::fputs("hash,stage,variant,loop,hlsl_bytes,translate_ms,path,compile_ms,ok,slow_queue\n", f);
        return f;
    }();
    return f;
}
std::string FileVersion(const wchar_t* path) {
    DWORD h = 0;
    const DWORD n = GetFileVersionInfoSizeW(path, &h);
    if (!n)
        return "no version";
    std::vector<u8> buf(n);
    VS_FIXEDFILEINFO* fi = nullptr;
    UINT len = 0;
    if (!GetFileVersionInfoW(path, 0, n, buf.data()) || !VerQueryValueW(buf.data(), L"\\", (void**)&fi, &len) || !fi)
        return "no version";
    return fmt::format("{}.{}.{}.{}", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS),
                       HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS));
}
HMODULE LoadShaderCompiler() {
    wchar_t exe[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    HMODULE m = nullptr;
    if (n && n < MAX_PATH) {
        const fs::path local = fs::path(exe).parent_path() / L"d3dcompiler_47.dll";
        std::error_code ec;
        if (fs::exists(local, ec))
            m = LoadLibraryExW(local.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!m && fs::exists(local, ec) && !g_quiet_loader)
            LOG_WARN("Shader", "{} is there but did not load (error {}): using the system's", local.string(), GetLastError());
    }
    if (!m)
        m = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m)
        m = LoadLibraryW(L"d3dcompiler_47.dll");
    if (g_quiet_loader)
        return m;
    if (m) {
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(m, path, MAX_PATH);
        LOG_INFO("Shader", "HLSL compiler: {} (version {})", fs::path(path).string(), FileVersion(path));
    } else {
        LOG_ERROR("Shader", "HLSL compiler: d3dcompiler_47.dll could not be loaded (error {})", GetLastError());
    }
    return m;
}
FARPROC WINAPI DelayLoadHook(unsigned note, PDelayLoadInfo info) {
    if (note == dliNotePreLoadLibrary && info && info->szDll && _stricmp(info->szDll, "d3dcompiler_47.dll") == 0)
        return reinterpret_cast<FARPROC>(LoadShaderCompiler());
    return nullptr;
}
} // namespace
extern "C" const PfnDliHook __pfnDliNotifyHook2 = DelayLoadHook;

namespace gpu {

// Bump kTranslatorVersion whenever the translator output changes, to invalidate cached bytecode.
constexpr int kTranslatorVersion = 35; // 35: IPA multipliers other than rcp(position.w) applied (#22: 38 programs)
// Failure markers carry this: older ones (before the direct backend took over what FXC fails on) are retried once.
// 3: constant buffers 13+ read 0, BRX tables found through a clamp further back (only programs that failed change,
// so no kTranslatorVersion bump: their failure markers are retried instead)
// 4: 3D-texture depth compares and cut-off programs (translator 6672dd6): the same, failed programs retried once
constexpr u8 kFailGeneration = 4;
static std::atomic<u32> alpha_cut_count{0}, alpha_kept_count{0};
static bool TestDeviceLost(); // (MUA3_TEST_SHADER_LOST)


namespace {
const char* StageTag(shader::Stage st) {
    return st == shader::Stage::Vertex ? "vs" : st == shader::Stage::Compute ? "cs" : "ps";
}
// Release v0.4.5's cache (translator v33) has no bytecode by HLSL text: its programs' HLSL hashes are listed here,
// so the first update from it already reuses the bytecode of the programs whose HLSL did not change.
constexpr int kLegacyVersion = 33;
struct LegacyHlsl {
    u64 prog, hlsl;
    u8 stage; // 0 vertex, 1 pixel
};
constexpr LegacyHlsl kLegacyHlslV33[] = {
#include "gpu/shader/legacy_hlsl_v33.inc"
};

const char* StageTarget(shader::Stage st) {
    return st == shader::Stage::Vertex ? "vs_5_0" : st == shader::Stage::Compute ? "cs_5_0" : "ps_5_0";
}

// ---- out-of-process FXC: a compile server child per worker thread (`mua3 --compile-server`, see CompileServer).
// Request: u32 magic, u32 target (0 vs, 1 ps, 2 cs), u32 size, HLSL. Reply: u32 status (0 bytecode, 1 errors),
// u32 size, bytes.
constexpr u32 kFxcMagic = 0x43584653; // 'SFXC'
constexpr DWORD kFxcTimeoutMs = 120000;
constexpr u32 kFxcJobsPerServer = 500; // a fresh process now and then (FXC's heap)

struct FxcServer {
    HANDLE proc = nullptr, in_w = nullptr, out_r = nullptr;
    u32 jobs = 0;
    bool failed = false; // could not start one: this thread uses the one-shot child
    ~FxcServer() { Close(); }
    void Close(bool kill = false) {
        if (in_w)
            CloseHandle(in_w); // (the server exits when its input closes)
        if (out_r)
            CloseHandle(out_r);
        if (proc) {
            if (kill || WaitForSingleObject(proc, 2000) == WAIT_TIMEOUT)
                TerminateProcess(proc, 1);
            CloseHandle(proc);
        }
        proc = in_w = out_r = nullptr;
        jobs = 0;
    }
    // "alive" or "exited <code>": logged when a server stops answering
    std::string State() const {
        DWORD code = 0;
        if (!proc || !GetExitCodeProcess(proc, &code))
            return "unknown";
        return code == STILL_ACTIVE ? "alive" : fmt::format("exited {:#x}", u32(code));
    }
    // Every server child belongs to this job: closed with the game (a crash too), it ends them (under Proton a child
    // left waiting on its input kept the Wine session alive after the game).
    static HANDLE Job() {
        static HANDLE job = [] {
            HANDLE j = CreateJobObjectW(nullptr, nullptr);
            if (j) {
                JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
                li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
                SetInformationJobObject(j, JobObjectExtendedLimitInformation, &li, sizeof(li));
            }
            return j;
        }();
        return job;
    }
    static bool Wine() {
        static const bool w = [] {
            const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
            return ntdll && GetProcAddress(ntdll, "wine_get_version") != nullptr;
        }();
        return w;
    }
    bool Start() {
        if (Wine())
            return StartWine();
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        HANDLE in_r = nullptr, out_w = nullptr;
        if (!CreatePipe(&in_r, &in_w, &sa, 1 << 16))
            return false;
        if (!CreatePipe(&out_r, &out_w, &sa, 1 << 16)) {
            CloseHandle(in_r);
            Close();
            return false;
        }
        SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
        // only these two handles go to the child (another worker may be creating its pipes at the same moment)
        HANDLE inherit[2] = {in_r, out_w};
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        std::vector<u8> attr_mem(size);
        auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_mem.data());
        bool ok = InitializeProcThreadAttributeList(attrs, 1, 0, &size) &&
                  UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit),
                                            nullptr, nullptr);
        if (ok) {
            wchar_t exe[MAX_PATH];
            GetModuleFileNameW(nullptr, exe, MAX_PATH);
            std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --compile-server";
            STARTUPINFOEXW si{};
            si.StartupInfo.cb = sizeof(si);
            si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
            si.StartupInfo.hStdInput = in_r;
            si.StartupInfo.hStdOutput = out_w;
            si.StartupInfo.hStdError = out_w; // (never written: FXC reports through its error blob)
            si.lpAttributeList = attrs;
            PROCESS_INFORMATION pi{};
            ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                                CREATE_NO_WINDOW | ServerPriority() | EXTENDED_STARTUPINFO_PRESENT, nullptr,
                                nullptr, &si.StartupInfo, &pi);
            if (ok) {
                CloseHandle(pi.hThread);
                proc = pi.hProcess;
                if (HANDLE j = Job())
                    AssignProcessToJobObject(j, proc);
            }
            DeleteProcThreadAttributeList(attrs);
        }
        CloseHandle(in_r);
        CloseHandle(out_w);
        if (!ok)
            Close(true);
        return ok;
    }
    // Wine (Proton 10): with an attribute list (PROC_THREAD_ATTRIBUTE_HANDLE_LIST) the child does not get the
    // STARTF_USESTDHANDLES handles, it waits on Wine's default input forever. There: no attribute list; the pipes are
    // created not inheritable and made inheritable only for this CreateProcess, one worker at a time, so no other
    // worker's pipe ends go to the child.
    bool StartWine() {
        static std::mutex spawn;
        HANDLE in_r = nullptr, out_w = nullptr;
        if (!CreatePipe(&in_r, &in_w, nullptr, 1 << 16))
            return false;
        if (!CreatePipe(&out_r, &out_w, nullptr, 1 << 16)) {
            CloseHandle(in_r);
            Close();
            return false;
        }
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --compile-server";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = in_r;
        si.hStdOutput = out_w;
        si.hStdError = out_w;
        PROCESS_INFORMATION pi{};
        bool ok;
        {
            std::lock_guard lk(spawn);
            SetHandleInformation(in_r, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
            SetHandleInformation(out_w, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
            ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | ServerPriority(),
                                nullptr, nullptr, &si, &pi);
            CloseHandle(in_r); // (closed before another worker's CreateProcess can inherit them)
            CloseHandle(out_w);
        }
        if (ok) {
            CloseHandle(pi.hThread);
            proc = pi.hProcess;
            if (HANDLE j = Job())
                AssignProcessToJobObject(j, proc);
        } else {
            Close(true);
        }
        return ok;
    }
    bool Write(const void* p, size_t n) {
        const u8* b = static_cast<const u8*>(p);
        while (n) {
            DWORD put = 0;
            if (!WriteFile(in_w, b, DWORD(std::min<size_t>(n, 1 << 20)), &put, nullptr) || !put)
                return false;
            b += put, n -= put;
        }
        return true;
    }
    // false: the server died, or no reply by the deadline
    bool Read(void* p, size_t n, std::chrono::steady_clock::time_point deadline) {
        u8* b = static_cast<u8*>(p);
        int idle = 0;
        while (n) {
            DWORD avail = 0;
            if (!PeekNamedPipe(out_r, nullptr, 0, nullptr, &avail, nullptr))
                return false;
            if (!avail) {
                if (std::chrono::steady_clock::now() > deadline)
                    return false;
                Sleep(idle++ < 50 ? 0 : 1);
                continue;
            }
            DWORD got = 0;
            if (!ReadFile(out_r, b, DWORD(std::min<size_t>(n, avail)), &got, nullptr) || !got)
                return false;
            b += got, n -= got;
            idle = 0;
        }
        return true;
    }
};
thread_local FxcServer t_fxc;

// 1: compiled (blob), 0: FXC errors or a timeout (err), -1: no server (the caller runs the one-shot child)
int FxcServerCompile(const std::string& source, const char* target, std::vector<u8>& blob, std::string& err) {
    FxcServer& f = t_fxc;
    if (f.failed)
        return -1;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (f.proc && f.jobs >= kFxcJobsPerServer)
            f.Close();
        if (!f.proc && !f.Start()) {
            f.failed = true;
            LOG_WARN("Shader", "could not start a shader compile server ({}): one process per shader instead",
                     GetLastError());
            return -1;
        }
        f.jobs++;
        const u32 hdr[3] = {kFxcMagic, u32(target[0] == 'v' ? 0 : target[0] == 'p' ? 1 : 2), u32(source.size())};
        if (!f.Write(hdr, sizeof(hdr)) || !f.Write(source.data(), source.size())) {
            static std::atomic<int> logged{0};
            if (logged++ < 8)
                LOG_WARN("Shader", "shader compile server: request not delivered (error {}, server {}, {} jobs)",
                         GetLastError(), f.State(), f.jobs);
            f.Close(true); // died (crashed on the previous one?): a new server, once
            continue;
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kFxcTimeoutMs);
        u32 reply[2];
        if (!f.Read(reply, sizeof(reply), deadline) || reply[1] > (256u << 20)) {
            const bool timed_out = std::chrono::steady_clock::now() > deadline;
            static std::atomic<int> logged{0};
            if (!timed_out && logged++ < 8)
                LOG_WARN("Shader", "shader compile server: no reply (error {}, server {}, {} jobs)", GetLastError(),
                         f.State(), f.jobs);
            f.Close(true);
            if (!timed_out)
                continue;
            err = "FXC timed out (2 min)";
            return 0;
        }
        std::vector<u8> data(reply[1]);
        if (!f.Read(data.data(), data.size(), deadline)) {
            f.Close(true);
            err = "FXC timed out (2 min)";
            return 0;
        }
        if (reply[0] == 0) {
            blob = std::move(data);
            return 1;
        }
        err.assign(data.begin(), data.end());
        if (err.empty())
            err = "D3DCompile failed";
        return 0;
    }
    err = "shader compile server stopped";
    return 0;
}
} // namespace

int CompileServer() {
    g_quiet_loader = true; // (stdout is the reply pipe)
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE), out = GetStdHandle(STD_OUTPUT_HANDLE);
    auto read = [&](void* p, size_t n) {
        u8* b = static_cast<u8*>(p);
        while (n) {
            DWORD got = 0;
            if (!ReadFile(in, b, DWORD(std::min<size_t>(n, 1 << 20)), &got, nullptr) || !got)
                return false;
            b += got, n -= got;
        }
        return true;
    };
    auto write = [&](const void* p, size_t n) {
        const u8* b = static_cast<const u8*>(p);
        while (n) {
            DWORD put = 0;
            if (!WriteFile(out, b, DWORD(std::min<size_t>(n, 1 << 20)), &put, nullptr) || !put)
                return false;
            b += put, n -= put;
        }
        return true;
    };
    for (;;) {
        u32 hdr[3];
        if (!read(hdr, sizeof(hdr)) || hdr[0] != kFxcMagic || hdr[1] > 2)
            return 0; // input closed: the game is done with this server
        std::string src(hdr[2], '\0');
        if (!read(src.data(), src.size()))
            return 0;
        const char* target = hdr[1] == 0 ? "vs_5_0" : hdr[1] == 1 ? "ps_5_0" : "cs_5_0";
        ComPtr<ID3DBlob> code, errors;
        const HRESULT hr = D3DCompile(src.data(), src.size(), nullptr, nullptr, nullptr, "main", target,
                                      LoopFxcFlags(), 0, &code, &errors); // (the server only gets loop shaders)
        ID3DBlob* b = SUCCEEDED(hr) ? code.Get() : errors.Get();
        const u32 reply[2] = {SUCCEEDED(hr) ? 0u : 1u, b ? u32(b->GetBufferSize()) : 0u};
        if (!write(reply, sizeof(reply)) || (b && !write(b->GetBufferPointer(), b->GetBufferSize())))
            return 0;
    }
}

namespace {
// The worker's compile server is closed once no loop shader is left queued (it is started again when one comes).
void FxcServerIdle() {
    if (t_fxc.proc)
        t_fxc.Close();
}

// Compute shaders built by FXC instead of the direct DXBC backend: all of them (MUA3_FXC_COMPUTE), or those whose hash
// is listed in MUA3_FXC_CS (hex, separated by commas or spaces; a base program's hash also covers its variants). main.cpp
// sets MUA3_FXC_CS from mua3.ini [debug] fxc_cs. Tells a graphics driver's handling of our own bytecode apart from a
// translation fault on a player's GPU (#23).
bool ComputeViaFxcHash(u64 hash, u64 base_hash) {
    static const bool all = std::getenv("MUA3_FXC_COMPUTE") != nullptr;
    static const std::unordered_set<u64> listed = [] {
        std::unordered_set<u64> set;
        if (const char* e = std::getenv("MUA3_FXC_CS"))
            for (const char* p = e; *p;) {
                char* end = nullptr;
                const u64 h = std::strtoull(p, &end, 16);
                if (end == p) {
                    p++;
                    continue;
                }
                set.insert(h);
                p = end;
            }
        if (!set.empty())
            LOG_INFO("Shader", "{} compute shader(s) built by FXC instead of the direct backend (fxc_cs)", set.size());
        return set;
    }();
    return all || listed.count(hash) || (base_hash && listed.count(base_hash));
}
bool ComputeViaFxc(const HostShader& s) {
    return ComputeViaFxcHash(s.hash, s.base ? s.base->hash : 0);
}
// Proton / Wine: its d3dcompiler_47 (vkd3d-shader's HLSL compiler) has no isnan() ("E5005 Function isnan is not
// defined", the translator's unordered float compares). There the source compiled spells it out with the bits; on
// Windows it stays as it is (FXC's bytecode, and so the cached bytecode, unchanged).
bool UnderWine() {
    static const bool wine = [] {
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        const bool w = ntdll && GetProcAddress(ntdll, "wine_get_version") != nullptr;
        if (w)
            LOG_INFO("Shader", "running under Wine: isnan() spelled out for its HLSL compiler");
        return w;
    }();
    return wine;
}
std::string WithoutIsnan(const std::string& src) {
    std::string out;
    out.reserve(src.size() + src.size() / 16);
    size_t at = 0;
    for (;;) {
        const size_t p = src.find("isnan(", at);
        if (p == std::string::npos || (p > 0 && (std::isalnum((unsigned char)src[p - 1]) || src[p - 1] == '_'))) {
            if (p == std::string::npos)
                break;
            out.append(src, at, p + 6 - at); // (part of a longer name)
            at = p + 6;
            continue;
        }
        size_t q = p + 6;
        int depth = 1;
        while (q < src.size() && depth)
            depth += src[q] == '(' ? 1 : src[q] == ')' ? -1 : 0, q++;
        if (depth) // (unbalanced: leave the rest alone)
            break;
        out.append(src, at, p - at);
        out += "((asuint(" + src.substr(p + 6, q - 1 - (p + 6)) + ") & 0x7FFFFFFFu) > 0x7F800000u)";
        at = q;
    }
    out.append(src, at, std::string::npos);
    return out;
}
// [debug] skip_cs (or MUA3_SKIP_CS_HASH): compute shaders the renderer never dispatches (a base program's hash covers
// its variants). Never handed to the graphics driver either: for compute the driver compiles at CreateComputeShader,
// and #8's AMD compiler ran for minutes and took tens of GB of host memory on some kernels, dispatched or not.
bool SkippedCompute(const HostShader& s) {
    static const std::unordered_set<u64> listed = [] {
        // (no game session in the setup's --build-shaders step: the environment only)
        std::string list = core::SysIfAny() ? core::SysIfAny()->Cfg().skip_cs : std::string();
        if (const char* e = std::getenv("MUA3_SKIP_CS_HASH"))
            list += std::string(",") + e;
        std::unordered_set<u64> set;
        for (const char* p = list.c_str(); *p;) {
            char* end = nullptr;
            const u64 h = std::strtoull(p, &end, 16);
            if (end == p) {
                p++;
                continue;
            }
            set.insert(h);
            p = end;
        }
        return set;
    }();
    return s.stage == shader::Stage::Compute && !listed.empty() &&
           (listed.count(s.hash) || (s.base && listed.count(s.base->hash)));
}
// A failure marker stands for the backend that failed. A compute program the direct backend builds ignores a marker an
// FXC-only run (fxc_cs, MUA3_FXC_COMPUTE) left: honouring it skipped the kernel for good, in every later run (a test
// instance lost the light-list sort 8d1754b934e53aa0 this way, #23). Vertex and pixel programs are FXC-first: kept.
bool FailureApplies(shader::Stage stage, u64 hash) {
    return stage != shader::Stage::Compute || ComputeViaFxcHash(hash, 0);
}
} // namespace


static bool HasSkipOptimization(const u8* p, size_t n); // (below, with ClearSkipOptimization)

ShaderCache::ShaderCache(ID3D11Device* dev, unsigned build_workers) : dev_(dev), setup_(build_workers != 0) {
    LOG_INFO("Shader", "opening the shader cache");
    g_setup_children = setup_;
    std::error_code ec;
    fs::create_directories(dump_dir_, ec);
    fs::create_directories(cache_dir_, ec);
    overrides_ = fs::exists("shader_override", ec);
    DecideStrictLoops();
    OpenPack();
    LoadStagePrograms();
    if (!build_workers)
        StartDriverRewarm();
    // The last session's first uses (session.txt) become last_session.txt, which the prewarm compiles first: after an
    // update that rebuilds the cache, what the player saw last (boot, title, the stage they continue on) is ready
    // first. A short session (booted and quit: the title uses ~40 programs) leaves the earlier list in place.
    if (!build_workers) {
        std::error_code ec;
        size_t lines = 0;
        {
            std::ifstream in(dump_dir_ / "session.txt");
            for (std::string line; std::getline(in, line);)
                lines++;
        }
        if (lines >= 300)
            fs::rename(dump_dir_ / "session.txt", dump_dir_ / "last_session.txt", ec);
        fs::remove(dump_dir_ / "session.txt", ec);
    }
    // Older translator versions' files can never be used again (each update that bumps the version left a full set:
    // pack, bytecode and info files, failure markers): removed by a low-priority thread. Newer ones are kept (an
    // older build run in the same folder would otherwise delete a newer one's cache).
    std::thread([dir = cache_dir_] {
        SetThreadDescription(GetCurrentThread(), L"ShaderCachePrune");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        std::error_code ec;
        size_t files = 0;
        u64 bytes = 0;
        for (const auto& e : fs::directory_iterator(dir, ec)) {
            const std::string name = e.path().filename().string();
            // <hash>_v<N>.info, <hash>_<target>_v<N>.dxbc, <hash>_v<N>[_g<G>].fail, pack_v<N>.bin
            const size_t v = name.rfind("_v");
            if (v == std::string::npos || v + 2 >= name.size() || !std::isdigit(u8(name[v + 2])))
                continue;
            const int version = std::atoi(name.c_str() + v + 2);
            const std::string ext = e.path().extension().string();
            if (version >= kTranslatorVersion || (ext != ".info" && ext != ".dxbc" && ext != ".fail" && ext != ".bin"))
                continue;
            const u64 size = e.is_regular_file(ec) ? u64(e.file_size(ec)) : 0;
            if (fs::remove(e.path(), ec))
                files++, bytes += size;
        }
        if (files)
            LOG_INFO("Shader", "removed {} files of older shader cache versions ({} MB)", files, bytes >> 20);
    }).detach();
    // In game: background workers for all but two of the CPUs this process may run on (its affinity mask), below
    // normal priority so the game's own threads come first; when the in-process queue is empty they also take loop
    // shaders (out of process: FXC can run for minutes on them, so the child can be killed). Two more at normal
    // priority serve only the shaders the game is waiting on (one per queue), so a cold cache's backlog never delays
    // the current frame. The setup's shader step has the machine to itself: that many of each kind.
    DWORD_PTR mask = 0, sys = 0;
    unsigned cpus = GetProcessAffinityMask(GetCurrentProcess(), &mask, &sys) ? unsigned(std::popcount(u64(mask))) : 0;
    if (!cpus)
        cpus = std::max(2u, std::thread::hardware_concurrency());
    // In game on 8 logical CPUs or fewer, or under Wine (Steam Deck: 4 cores / 8 threads, and Wine barely honours
    // thread priorities): 2 background workers, so the game's own threads (input, audio, rendering) keep the rest of
    // the CPU while a cold cache compiles (8 workers there made the controls lag). MUA3_SHADER_WORKERS=<n> overrides.
    unsigned game_workers = std::clamp(cpus > 2 ? cpus - 2 : 1u, 2u, 14u);
    const bool small_pc = cpus <= 8 || UnderWine();
    if (small_pc)
        game_workers = 2;
    // Shader compiling ([video] shader_compile, MUA3_SHADER_COMPILE): on demand = only what a draw waits for, by the
    // two urgent workers (no launch prewarm, no background workers: a slow machine's CPU stays with the game; the
    // setup's --build-shaders step has compiled the known programs before). Auto: on demand on small machines.
    int mode = core::SysIfAny() ? core::SysIfAny()->Cfg().shader_compile : 0;
    if (const char* e = std::getenv("MUA3_SHADER_COMPILE"))
        mode = std::clamp(std::atoi(e), 0, 2);
    on_demand_ = !build_workers && (mode == 1 || (mode == 0 && small_pc));
    // (on demand with stage lists: one worker for the stage preparation, which only reads bytecode from the pack and
    // builds compute kernels in milliseconds: QueueKnown never queues an FXC compile then. The two urgent workers
    // leave prewarm items alone, so with none, the preparation never ran.)
    if (on_demand_)
        game_workers = stage_programs_.size() >= 2 && !std::getenv("MUA3_FULL_PREWARM") ? 1 : 0;
    if (const char* e = std::getenv("MUA3_SHADER_WORKERS"); e && *e)
        game_workers = unsigned(std::clamp(std::atoi(e), 0, 14));
    const unsigned n = build_workers ? build_workers : game_workers;
    if (!build_workers)
        LOG_INFO("Shader", "shader compiling: {} ({}{} CPUs{}), {} background workers, loop shaders {}",
                 on_demand_ ? "on demand" : "background", mode == 0 ? "auto, " : "set, ", cpus,
                 UnderWine() ? ", Wine" : "", n, SkipLoopOptimisation() ? "unoptimised" : "optimised");
    for (unsigned i = 0; i < n; i++)
        workers_.emplace_back([this] { Worker(false); });
    workers_.emplace_back([this] { Worker(false, true); });
    for (unsigned i = 0; i < build_workers; i++)
        std::thread([this] { Worker(true); }).detach();
    std::thread([this] { Worker(true, true); }).detach();
    LOG_INFO("Shader", "{} compile workers ({} CPUs)", n, cpus);
}

ShaderCache::~ShaderCache() {
    {
        std::lock_guard lk(mutex_);
        stop_ = true;
    }
    cv_.notify_all();
    for (auto& t : workers_)
        t.join();
    rewarm_stop_ = true;
    if (rewarm_.joinable())
        rewarm_.join();
    ahead_stop_ = true;
    if (ahead_.joinable())
        ahead_.join();
    if (pack_out_)
        std::fclose(pack_out_);
    if (pack_)
        UnmapViewOfFile(pack_);
    if (pack_map_)
        CloseHandle(pack_map_);
    if (pack_file_)
        CloseHandle(pack_file_);
}

void ShaderCache::Worker(bool slow, bool urgent_only) {
    SetThreadDescription(GetCurrentThread(), slow ? L"ShaderCompiler (slow)" : L"ShaderCompiler");
    // In game, the backlog workers yield to the game (the setup has the machine to itself).
    if (!urgent_only && !setup_)
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    // An in-game backlog worker also takes the slow queue when its own is empty.
    const bool steal = !slow && !urgent_only && !setup_;
    for (;;) {
        HostShader* s;
        bool take_slow = slow;
        {
            std::unique_lock lk(mutex_);
            // urgent shaders are at the front: an urgent-only worker sleeps while only the backlog is left
            auto& q = slow ? slow_queue_ : queue_;
            cv_.wait(lk, [&] {
                return stop_ || (!q.empty() && (!urgent_only || !q.front()->prewarm)) || (steal && !slow_queue_.empty());
            });
            if (stop_)
                return;
            // both queues in one order: the prewarm's (first-use) position, urgent ones (0) first
            take_slow = slow || q.empty() ||
                        (steal && !slow_queue_.empty() && slow_queue_.front()->seq < queue_.front()->seq);
            auto& from = take_slow ? slow_queue_ : queue_;
            s = from.front();
            from.pop_front();
        }
        if (s->claimed.exchange(true))
            continue;
        const auto t0 = std::chrono::steady_clock::now();
        const bool done = Build(*s, take_slow);
        if (take_slow) {
            const u64 ns = u64((std::chrono::steady_clock::now() - t0).count());
            slow_ns += ns;
            slow_built++;
            for (u64 m = slow_max_ns; ns > m && !slow_max_ns.compare_exchange_weak(m, ns);)
                ;
        }
        if (done && --pending == 0)
            prewarm_end_ns = std::chrono::steady_clock::now().time_since_epoch().count();
        if (take_slow) {
            std::unique_lock lk(mutex_);
            const bool idle = slow_queue_.empty();
            lk.unlock();
            if (idle)
                FxcServerIdle();
        }
    }
}

bool ShaderCache::Build(HostShader& s, bool slow) {
    const char* tag = StageTag(s.stage);
    if (s.persist) { // first seen this launch (Get): keep the program for the next launch's prewarm
        s.persist = false;
        const std::span<const u8> code(s.code.data(), s.code.size());
        common::WriteFile(dump_dir_ / fmt::format("{:016x}.{}.bin", s.hash, tag), code);
        PackPut(PackKind(PackProgram + StageIndex(s.stage)), s.hash, code);
        // launch shape (compute) and constant buffer 1 (BRX jump tables), so Prewarm rebuilds it exactly
        if (s.stage == shader::Stage::Compute || !s.cbuf1.empty()) {
            std::vector<u8> o(16 + s.cbuf1.size());
            const u32 shape[4] = {s.opt.block[0], s.opt.block[1], s.opt.block[2], s.opt.shared_bytes};
            std::memcpy(o.data(), shape, 16);
            if (!s.cbuf1.empty())
                std::memcpy(o.data() + 16, s.cbuf1.data(), s.cbuf1.size());
            common::WriteFile(dump_dir_ / fmt::format("{:016x}.{}.opt", s.hash, tag), std::span(o.data(), o.size()));
            PackPut(PackOpt, s.hash, std::span(o.data(), o.size()));
        }
    }
    if (s.is_variant && !s.translated) {
        const auto t0 = std::chrono::steady_clock::now();
        BuildVariantSource(s);
        s.translated = true;
        translate_ns += u64((std::chrono::steady_clock::now() - t0).count());
    }
    // Vertex and pixel shaders with cached bytecode: the renderer's view of them comes from the cache too.
    if (!s.is_variant && !s.translated && !s.no_cache && s.stage != shader::Stage::Compute &&
        HasBytecode(s) && LoadInfoFor(s, s.info)) {
        s.translated = true;
        info_hits++;
    }
    if (!s.is_variant && !s.translated) {
        const auto t0 = std::chrono::steady_clock::now();
        s.opt.cbuf1 = s.cbuf1.empty() ? nullptr : s.cbuf1.data();
        s.info = shader::Translate(s.stage, s.code.data(), s.code.size(), s.opt);
        if (s.info.ok && (s.info.uses_loop || s.stage == shader::Stage::Compute)) {
            // Gradient ops inside loops are rejected by FXC: loop shaders sample with explicit LOD 0.
            shader::TranslateOptions opt = s.opt;
            opt.force_lod0 = true;
            s.info = shader::Translate(s.stage, s.code.data(), s.code.size(), opt);
        }
        s.translated = true;
        const u64 tn = u64((std::chrono::steady_clock::now() - t0).count());
        translate_ns += tn;
        s.translate_us = u32(tn / 1000);
        if (s.info.ok && !s.no_cache && s.stage != shader::Stage::Compute)
            SaveInfoFor(s, s.info);
    }
    const char* target = StageTarget(s.stage);
    // Compute shaders go through the direct DXBC backend (milliseconds): no slow FXC queue for them.
    const bool direct = s.stage == shader::Stage::Compute && !ComputeViaFxc(s);
    // Vertex and pixel shaders: FXC, and the direct backend for what FXC fails on (Compile). MUA3_DIRECT_VSPS=1 uses
    // the direct backend first (milliseconds instead of up to minutes per loop shader), but its bytecode costs the
    // driver ~2.5x FXC's to compile at first draw, so it is not the default.
    static const bool direct_vsps = std::getenv("MUA3_DIRECT_VSPS") != nullptr;
    // MUA3_DIRECT_LOOPS=1 (test): loop vertex / pixel shaders from the direct backend first (FXC spends ~75% of a cold
    // compile on them; the Steam Deck hung with direct-backend loop shaders while the compile server was broken)
    static const bool direct_loops = [] {
        const char* e = std::getenv("MUA3_DIRECT_LOOPS");
        return e && *e == '1';
    }();
    // The same HLSL text compiled before (an earlier translator version's pack, carried over at the update, or
    // another program translated to identical text): its FXC bytecode, without FXC (no slow queue for loop shaders).
    if (!direct && !overrides_ && !s.no_cache && s.info.ok && s.direct_blob.empty() && !HasBytecode(s)) {
        std::vector<u8> b;
        if (PackGet(PackText, TextKey(Hash64(s.info.hlsl.data(), s.info.hlsl.size()), target), b) && !b.empty()) {
            s.direct_blob = std::move(b); // (Compile takes it as it takes a direct build, into the cache and pack)
            s.direct_tried = true;
            s.text_reused = true;
            text_hits++;
        }
    }
    if (s.stage != shader::Stage::Compute && (direct_vsps || (direct_loops && s.info.uses_loop)) && !overrides_ && s.info.ok && !s.direct_tried &&
        !HasBytecode(s)) {
        s.direct_tried = true;
        std::string derr;
        const auto d0 = std::chrono::steady_clock::now();
        if (!dxbc::CompileHlsl(s.info.hlsl, s.stage == shader::Stage::Vertex ? dxbc::Stage::Vertex : dxbc::Stage::Pixel,
                               s.direct_blob, derr)) {
            s.direct_blob.clear();
            LOG_DEBUG("Shader", "{} {:016x}: direct DXBC failed ({}), using FXC", tag, s.hash, derr.substr(0, 120));
        }
        compile_ns += u64((std::chrono::steady_clock::now() - d0).count());
    }
    if (!slow && !direct && s.direct_blob.empty() && s.info.ok && s.info.uses_loop && !HasBytecode(s)) {
        s.slow = true;
        s.claimed = false;
        {
            std::lock_guard lk(mutex_);
            if (s.prewarm)
                slow_queue_.push_back(&s);
            else
                slow_queue_.push_front(&s);
        }
        cv_.notify_all();
        return false;
    }
    // skip_cs: Ready with its translation (the renderer's dispatch reaches its skip check, which logs what goes
    // missing), but no driver object and no bytecode.
    if (s.info.ok && SkippedCompute(s)) {
        LOG_WARN("Shader", "{} {:016x}: in skip_cs, not given to the graphics driver", tag, s.hash);
        s.ok = true;
        s.code.clear();
        s.code.shrink_to_fit();
        {
            std::lock_guard lk(ready_mutex_);
            s.state = HostShader::Ready;
        }
        ready_cv_.notify_all();
        return true;
    }
    std::string err;
    const auto c0 = std::chrono::steady_clock::now();
    // MUA3_FXC_INPROC=1: loop shaders compile with FXC in this process (on their slow worker, which then cannot be
    // stopped) instead of the compile server child (test switch: under Wine the child does not answer, and loop
    // shaders fell back to the direct backend)
    static const bool inproc = [] {
        const char* e = std::getenv("MUA3_FXC_INPROC");
        return e && *e == '1';
    }();
    // MUA3_FXC_SERVER_ALL=1 (test): every vertex / pixel shader through the compile server children, not only loop
    // shaders (FXC in this process may serialise its callers: one D3DCompile at a time across the workers)
    static const bool all_server = [] {
        const char* e = std::getenv("MUA3_FXC_SERVER_ALL");
        return e && *e == '1';
    }();
    const bool out_of_process = (slow || (all_server && s.stage != shader::Stage::Compute)) && !inproc;
    t_path = "";
    if (s.is_variant) {
        Compile(s, s.info.hlsl, err, out_of_process);
    } else if (s.info.ok && s.info.uses_loop && std::getenv("MUA3_NO_LOOP_SHADERS")) {
        err = "loop shaders disabled (MUA3_NO_LOOP_SHADERS)";
    } else if (s.info.ok) {
        Compile(s, s.info.hlsl, err, out_of_process);
    } else {
        err = s.info.error;
    }
    const u64 cn = u64((std::chrono::steady_clock::now() - c0).count());
    compile_ns += cn;
    s.ok = err.empty() && (s.vs || s.ps || s.cs || !s.created);
    // MUA3_SHADER_TIMES=<file>: one CSV line per shader built (where the minutes of a cold cache go)
    if (FILE* times = TimesFile()) {
        std::lock_guard lk(g_times_mutex);
        std::fprintf(times, "%016llx,%s,%d,%d,%zu,%.2f,%s,%.2f,%d,%d\n", (unsigned long long)s.hash, tag, int(s.is_variant),
                     int(s.info.uses_loop), s.info.hlsl.size(), s.translate_us / 1000.0, *t_path ? t_path : "none",
                     cn / 1e6, int(s.ok), int(slow));
        std::fflush(times);
    }
    // A vertex / pixel BRX program looked up without its constant buffer 1 (prewarm, setup, a set-up-only lookup):
    // not a failure, the draw that uses it brings the jump table.
    const bool needs_c1 = !s.ok && s.stage != shader::Stage::Compute && s.cbuf1.empty() &&
                          s.info.error.find("jump table not found") != std::string::npos;
    if (needs_c1) {
        LOG_DEBUG("Shader", "{} {:016x}: BRX jump table in constant buffer 1, built at its first draw", tag, s.hash);
        std::lock_guard lk(ready_mutex_);
        s.state = HostShader::Failed; // (Get rebuilds it when a draw brings constant buffer 1)
        s.needs_c1 = true;
        ready_cv_.notify_all();
        return true;
    }
    if (!s.ok) {
        failures++;
        if (!s.is_variant && !s.no_cache) // don't retry it at every launch's prewarm
            MarkFailed(s.hash);
        bool quiet;
        {
            std::lock_guard lk(ready_mutex_);
            quiet = s.quiet;
            if (quiet)
                s.quiet_error = err.substr(0, 1500);
        }
        if (quiet) {
            LOG_DEBUG("Shader", "{} {:016x} (set up, not drawn yet) failed: {}", tag, s.hash, err.substr(0, 200));
        } else {
            common::WriteFile(dump_dir_ / fmt::format("{:016x}.{}.hlsl", s.hash, tag),
                              std::span(reinterpret_cast<const u8*>(s.info.hlsl.data()), s.info.hlsl.size()));
            LOG_ERROR("Shader", "{} {:016x} failed: {}", tag, s.hash, err.substr(0, 1500));
        }
    } else {
        std::string un;
        for (auto& u : s.info.unimplemented)
            un += u + " ";
        if (s.quiet)
            LOG_DEBUG("Shader", "{} {:016x} (set up, not drawn yet): {} bytes", tag, s.hash, s.code.size());
        else
            LOG_INFO("Shader", "{} {:016x}: {} bytes, {} textures{}{}", tag, s.hash, s.code.size(),
                     s.info.textures.size(), un.empty() ? "" : ", unimplemented: ", un);
    }
    s.code.clear();
    s.code.shrink_to_fit();
    // A shader's HLSL (~100 KB for a vertex / pixel shader, MBs for the big compute kernels, and every variant kept a
    // copy of its base's: 71 MB held across an 11-level chain) is not needed once it is built: a variant built later
    // gets its base's back (EnsureHlsl re-translates from the pack). Kept with MUA3_CAPTURE (the dispatch capture
    // saves a kernel's HLSL).
    static const bool keep_hlsl = std::getenv("MUA3_CAPTURE") != nullptr;
    if (s.ok && !s.no_cache && !keep_hlsl) {
        std::lock_guard lk(hlsl_mutex_);
        std::string().swap(s.info.hlsl);
    }
    {
        std::lock_guard lk(ready_mutex_);
        s.state = s.ok ? HostShader::Ready : HostShader::Failed;
    }
    ready_cv_.notify_all();
    return true;
}

bool ShaderCache::WaitReady(HostShader* s, std::chrono::nanoseconds budget) {
    if (s->state != HostShader::Pending)
        return true;
    if (s->slow)
        return false;
    std::unique_lock lk(ready_mutex_);
    return ready_cv_.wait_for(lk, budget, [&] { return s->state != HostShader::Pending; });
}

fs::path ShaderCache::InfoPath(const HostShader& s) const {
    return cache_dir_ / fmt::format("{:016x}_v{}.info", s.hash, kTranslatorVersion);
}

namespace {
struct InfoWriter {
    std::vector<u8> out;
    void U32(u32 v) { out.insert(out.end(), reinterpret_cast<const u8*>(&v), reinterpret_cast<const u8*>(&v) + 4); }
    void Str(const std::string& s) {
        U32(u32(s.size()));
        out.insert(out.end(), s.begin(), s.end());
    }
};
struct InfoReader {
    const std::vector<u8>& in;
    size_t pos = 0;
    bool ok = true;
    u32 U32() {
        if (pos + 4 > in.size()) {
            ok = false;
            return 0;
        }
        u32 v;
        std::memcpy(&v, &in[pos], 4);
        pos += 4;
        return v;
    }
    std::string Str() {
        const u32 n = U32();
        if (!ok || pos + n > in.size()) {
            ok = false;
            return {};
        }
        std::string s(reinterpret_cast<const char*>(&in[pos]), n);
        pos += n;
        return s;
    }
};
constexpr u32 kInfoMagic = 0x464E4953; // 'SINF'
} // namespace

std::vector<u8> ShaderCache::EncodeInfo(const shader::TranslateResult& info) {
    InfoWriter w;
    w.U32(kInfoMagic);
    w.U32(kTranslatorVersion);
    w.U32(u32(info.textures.size()));
    for (const auto& t : info.textures) {
        w.U32(t.cbuf_offset);
        w.U32(u32(t.dim) | (u32(t.array) << 8) | (u32(t.shadow) << 9) | (u32(t.is_int) << 10));
        w.U32(t.slot);
        w.U32(t.sampler);
    }
    for (u32 r : info.cbuf_rows)
        w.U32(r);
    w.U32(info.cbuf_dyn_mask);
    w.U32(info.cbuf_mask);
    w.U32(info.attrib_in_mask);
    w.U32(info.rt_mask);
    w.U32(u32(info.writes_depth) | (u32(info.uses_gmem) << 1) | (u32(info.writes_gmem) << 2) |
          (u32(info.structured) << 3) | (u32(info.uses_loop) << 4));
    w.U32(u32(info.images.size()));
    for (u32 i : info.images)
        w.U32(i);
    w.U32(u32(info.unimplemented.size()));
    for (const auto& u : info.unimplemented)
        w.Str(u);
    return std::move(w.out);
}

bool ShaderCache::DecodeInfo(const std::vector<u8>& data, shader::TranslateResult& info) {
    if (data.empty())
        return false;
    InfoReader r{data};
    if (r.U32() != kInfoMagic || r.U32() != u32(kTranslatorVersion))
        return false;
    shader::TranslateResult o;
    o.ok = true;
    const u32 ntex = r.U32();
    for (u32 i = 0; i < ntex && i < 64 && r.ok; i++) {
        shader::TextureUse t;
        t.cbuf_offset = r.U32();
        const u32 f = r.U32();
        t.dim = shader::TexDim(f & 0xFF);
        t.array = f & 0x100, t.shadow = f & 0x200, t.is_int = f & 0x400;
        t.slot = r.U32();
        t.sampler = r.U32();
        o.textures.push_back(t);
    }
    for (u32& c : o.cbuf_rows)
        c = r.U32();
    o.cbuf_dyn_mask = r.U32();
    o.cbuf_mask = r.U32();
    o.attrib_in_mask = r.U32();
    o.rt_mask = r.U32();
    const u32 b = r.U32();
    o.writes_depth = b & 1, o.uses_gmem = b & 2, o.writes_gmem = b & 4, o.structured = b & 8, o.uses_loop = b & 16;
    const u32 nimg = r.U32();
    for (u32 i = 0; i < nimg && i < 64 && r.ok; i++)
        o.images.push_back(r.U32());
    const u32 nun = r.U32();
    for (u32 i = 0; i < nun && i < 64 && r.ok; i++)
        o.unimplemented.insert(r.Str());
    if (!r.ok)
        return false;
    info = std::move(o);
    return true;
}

std::pair<size_t, size_t> ShaderCache::MapPack() {
    const fs::path path = cache_dir_ / fmt::format("pack_v{}.bin", kTranslatorVersion);
    constexpr u32 kMagic = 0x314B5053; // 'SPK1'
    if (pack_)
        UnmapViewOfFile(pack_);
    if (pack_map_)
        CloseHandle(pack_map_);
    if (pack_file_)
        CloseHandle(pack_file_);
    pack_ = nullptr, pack_map_ = nullptr, pack_file_ = nullptr, pack_size_ = 0;
    for (auto* m : {&pack_dxbc_, &pack_info_, &pack_prog_[0], &pack_prog_[1], &pack_prog_[2], &pack_opt_, &pack_text_})
        m->clear();
    pack_fail_.clear();
    pack_file_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (pack_file_ != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER size{};
        GetFileSizeEx(pack_file_, &size);
        pack_size_ = size_t(size.QuadPart);
        if (pack_size_ >= 8) {
            pack_map_ = CreateFileMappingW(pack_file_, nullptr, PAGE_READONLY, 0, 0, nullptr);
            if (pack_map_)
                pack_ = static_cast<const u8*>(MapViewOfFile(pack_map_, FILE_MAP_READ, 0, 0, 0));
        }
    } else {
        pack_file_ = nullptr;
    }
    size_t entries = 0, pos = 0;
    std::vector<std::pair<u64, u64>> refs; // PackDxbcRef: program, TextKey
    std::vector<u64> dropped_dxbc, dropped_text; // (strict loop shaders: unoptimised entries left out)
    if (pack_) {
        // One sequential read of the whole pack: walking its entry headers through page faults read a 200 MB pack
        // from a hard disk in small pieces (24 s at launch, and the prewarm then faulted the bytecode in again).
        WIN32_MEMORY_RANGE_ENTRY range{const_cast<u8*>(pack_), pack_size_};
        PrefetchVirtualMemory(GetCurrentProcess(), 1, &range, 0);
        u32 magic = 0, version = 0;
        std::memcpy(&magic, pack_, 4);
        std::memcpy(&version, pack_ + 4, 4);
        pos = magic == kMagic && version == u32(kTranslatorVersion) ? 8 : pack_size_;
        while (pos + 13 <= pack_size_) { // kind u8, hash u64, size u32, data
            const u8 kind = pack_[pos];
            u64 hash;
            u32 size;
            std::memcpy(&hash, pack_ + pos + 1, 8);
            std::memcpy(&size, pack_ + pos + 9, 4);
            if (pos + 13 + size > pack_size_)
                break; // a partial entry at the end (crashed mid-write): ignored, overwritten by the next append
            // strict loop shaders: unoptimised bytecode is left out (built again; a later entry, optimised, wins)
            if ((kind == PackDxbc || kind == PackText) && strict_loops_ && HasSkipOptimization(pack_ + pos + 13, size))
                (kind == PackDxbc ? dropped_dxbc : dropped_text).push_back(hash);
            else if (kind == PackDxbc)
                pack_dxbc_[hash] = {pos + 13, size};
            else if (kind == PackInfo)
                pack_info_[hash] = {pos + 13, size};
            else if (kind == PackFail && size >= 1 && pack_[pos + 13] >= kFailGeneration)
                pack_fail_.insert(hash); // (older markers: retried once, the direct backend may build it now)
            else if (kind >= PackProgram && kind < PackProgram + 3)
                pack_prog_[kind - PackProgram][hash] = {pos + 13, size};
            else if (kind == PackOpt)
                pack_opt_[hash] = {pos + 13, size};
            else if (kind == PackText)
                pack_text_[hash] = {pos + 13, size};
            else if (kind == PackDxbcRef && size == 8) {
                u64 key;
                std::memcpy(&key, pack_ + pos + 13, 8);
                refs.emplace_back(hash, key);
            }
            pos += 13 + size;
            entries++;
        }
    }
    for (const auto& [hash, key] : refs) // (the same bytes as its PackText entry)
        if (auto t = pack_text_.find(key); t != pack_text_.end())
            pack_dxbc_[hash] = t->second;
    // Dropped entries the pack already has an optimised one for (built again in an earlier launch) are not missing.
    u32 missing_dxbc = 0, missing_text = 0;
    for (const u64 h : dropped_dxbc)
        missing_dxbc += !pack_dxbc_.count(h);
    for (const u64 h : dropped_text)
        missing_text += !pack_text_.count(h);
    strict_dropped_ = missing_dxbc + missing_text;
    if (strict_loops_ && (!dropped_dxbc.empty() || !dropped_text.empty()))
        LOG_INFO("Shader", "strict loop shaders: {} bytecodes and {} shared texts in the pack were built without FXC's "
                 "optimiser: {} and {} of them are left out (built again, optimised, at their next use), the rest were "
                 "built again already", dropped_dxbc.size(), dropped_text.size(), missing_dxbc, missing_text);
    return {pos, entries};
}

void ShaderCache::OpenPack() {
    const fs::path path = cache_dir_ / fmt::format("pack_v{}.bin", kTranslatorVersion);
    constexpr u32 kMagic = 0x314B5053; // 'SPK1'
    const auto [pos, entries] = MapPack();
    // Appends go after the last complete entry; a new or foreign-version pack starts over.
    const bool fresh = !pack_ || entries == 0; // (a foreign-version pack is rewritten)
    pack_out_ = _wfopen(path.c_str(), fresh ? L"wb" : L"r+b");
    if (pack_out_) {
        if (fresh) {
            const u32 hdr[2] = {kMagic, u32(kTranslatorVersion)};
            std::fwrite(hdr, 1, 8, pack_out_);
            std::fflush(pack_out_);
        } else {
            _fseeki64(pack_out_, s64(pos), SEEK_SET);
        }
    }
    LOG_INFO("Shader", "packed cache: {} entries ({} MB), {} bytecodes, {} infos, {} failures, {} programs", entries,
             pack_size_ >> 20, pack_dxbc_.size(), pack_info_.size(), pack_fail_.size(),
             pack_prog_[0].size() + pack_prog_[1].size() + pack_prog_[2].size());
    if (pack_prog_[0].empty() && pack_prog_[1].empty() && pack_prog_[2].empty()) {
        CarryPrograms();
        if (!carried_text_)
            return;
        // the bytecode by HLSL text was copied into this pack: mapped again to be read from it
        {
            std::lock_guard lk(pack_mutex_);
            if (pack_out_)
                std::fflush(pack_out_);
        }
        MapPack();
    }
}

void ShaderCache::CarryPrograms() {
    std::error_code ec;
    int best = -1;
    for (const auto& e : fs::directory_iterator(cache_dir_, ec)) {
        const std::string name = e.path().filename().string(); // pack_v<N>.bin
        if (!name.starts_with("pack_v") || !name.ends_with(".bin"))
            continue;
        const int v = std::atoi(name.c_str() + 6);
        if (v < kTranslatorVersion && v > best)
            best = v;
    }
    if (best < 0)
        return;
    const auto t0 = std::chrono::steady_clock::now();
    std::unordered_map<u64, std::pair<u64, u8>> legacy; // program -> its v33 HLSL hash, stage (1 pixel)
    if (best == kLegacyVersion)
        for (const LegacyHlsl& l : kLegacyHlslV33)
            legacy[l.prog] = {l.hlsl, l.stage};
    std::ifstream in(cache_dir_ / fmt::format("pack_v{}.bin", best), std::ios::binary);
    std::vector<char> buf(1 << 20);
    in.rdbuf()->pubsetbuf(buf.data(), std::streamsize(buf.size()));
    u32 hdr[2] = {};
    if (!in.read(reinterpret_cast<char*>(hdr), 8) || hdr[0] != 0x314B5053 || hdr[1] != u32(best))
        return;
    for (;;) {
        u8 kind = 0;
        u64 hash = 0;
        u32 size = 0;
        if (!in.read(reinterpret_cast<char*>(&kind), 1) || !in.read(reinterpret_cast<char*>(&hash), 8) ||
            !in.read(reinterpret_cast<char*>(&size), 4))
            break;
        const bool prog = kind >= PackProgram && kind < PackProgram + 3;
        if (kind == PackText) { // copied into the new pack as it is (valid in every version)
            std::vector<u8> data(size);
            if (size && !in.read(reinterpret_cast<char*>(data.data()), size))
                break;
            PackPut(PackText, hash, data);
            carried_text_++;
            continue;
        }
        // v33 (release v0.4.5, before PackText): its bytecode by program, keyed by the HLSL v33 made of the program
        // (kLegacyHlslV33). Only FXC's (its creator string: not the direct backend's or another compiler's).
        if (kind == PackDxbc && best == kLegacyVersion) {
            if (auto l = legacy.find(hash); l != legacy.end()) {
                std::vector<u8> data(size);
                if (size && !in.read(reinterpret_cast<char*>(data.data()), size))
                    break;
                static constexpr std::string_view kFxc = "Microsoft (R) HLSL Shader Compiler";
                if (std::search(data.begin(), data.end(), kFxc.begin(), kFxc.end()) != data.end()) {
                    PackPut(PackText, TextKey(l->second.first, l->second.second ? "ps_5_0" : "vs_5_0"), data);
                    carried_text_++;
                }
                continue;
            }
        }
        if (!prog && kind != PackOpt) {
            in.seekg(size, std::ios::cur);
            continue;
        }
        std::vector<u8> data(size);
        if (size && !in.read(reinterpret_cast<char*>(data.data()), size))
            break; // (a partial entry at the end)
        if (prog)
            carried_prog_[hash] = {kind - PackProgram, std::move(data)};
        else
            carried_opt_[hash] = std::move(data);
    }
    LOG_INFO("Shader", "shader cache version {} -> {}: {} programs, {} launch options and {} compiled shaders (by "
             "their HLSL text: reused where it did not change) carried over from the old pack in {:.1f} s", best,
             kTranslatorVersion, carried_prog_.size(), carried_opt_.size(), carried_text_,
             std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
}

bool ShaderCache::PackGet(PackKind kind, u64 hash, std::vector<u8>& out) const {
    const auto& map = kind == PackDxbc    ? pack_dxbc_
                      : kind == PackInfo  ? pack_info_
                      : kind == PackOpt   ? pack_opt_
                      : kind == PackText  ? pack_text_
                                          : pack_prog_[kind - PackProgram];
    const auto it = map.find(hash);
    if (it == map.end())
        return false;
    out.assign(pack_ + it->second.offset, pack_ + it->second.offset + it->second.size);
    return true;
}

void ShaderCache::PackPut(PackKind kind, u64 hash, std::span<const u8> data) {
    std::lock_guard lk(pack_mutex_);
    if (!pack_out_)
        return;
    const u32 size = u32(data.size());
    std::fwrite(&kind, 1, 1, pack_out_);
    std::fwrite(&hash, 1, 8, pack_out_);
    std::fwrite(&size, 1, 4, pack_out_);
    if (size)
        std::fwrite(data.data(), 1, size, pack_out_);
    std::fflush(pack_out_);
}

bool ShaderCache::HasBytecode(const HostShader& s) const {
    return pack_dxbc_.count(s.hash) || (!strict_loops_ && fs::exists(CachePath(s, StageTarget(s.stage))));
}

// The HLSL compiler's identity for TextKey: its file version and size (Microsoft's beside mua3.exe, or the system's:
// under Wine a different compiler, so different bytecode).
static u64 CompilerId() {
    static const u64 id = [] {
        // (delay-loaded: the hook's own choice of file, the one D3DCompile uses; no delayimp helper, so targets that
        // link this file without delayimp, MUA3Setup, still link)
        HMODULE m = GetModuleHandleW(L"d3dcompiler_47.dll");
        if (!m)
            m = LoadShaderCompiler();
        wchar_t path[MAX_PATH] = {};
        if (m)
            GetModuleFileNameW(m, path, MAX_PATH);
        std::error_code ec;
        const std::string v = m ? fmt::format("{} {}", FileVersion(path), u64(fs::file_size(path, ec))) : "none";
        return Hash64(v.data(), v.size());
    }();
    return id;
}

// `hlsl_hash`: Hash64 of the translator's HLSL (before the Wine rewrite, which the key's tail records)
u64 ShaderCache::TextKey(u64 hlsl_hash, const char* target) {
    constexpr u32 kFlags = D3DCOMPILE_OPTIMIZATION_LEVEL1 | D3DCOMPILE_IEEE_STRICTNESS; // (every FXC call's flags)
    const std::string tail = fmt::format("|{}|{:x}|{:016x}|{}", target, kFlags, CompilerId(), UnderWine() ? "wine" : "");
    return hlsl_hash * 0x9E3779B97F4A7C15ull ^ Hash64(tail.data(), tail.size());
}

// The renderer's choice (renderer_d3d11.cpp, compute dispatch): global memory helpers narrowed to the bound windows on
// AMD GPUs by default, [debug] gmem_narrow / MUA3_GMEM_NARROW overriding.
bool ShaderCache::NarrowsGmem() {
    static const bool on = [this] {
        int mode = core::SysIfAny() ? core::SysIfAny()->Cfg().gmem_narrow : -1;
        if (const char* e = std::getenv("MUA3_GMEM_NARROW"))
            mode = std::atoi(e) ? 1 : 0;
        u32 vendor = 0;
        ComPtr<IDXGIDevice> dd;
        ComPtr<IDXGIAdapter> ad;
        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(dev_->QueryInterface(IID_PPV_ARGS(&dd))) && SUCCEEDED(dd->GetAdapter(&ad)) && SUCCEEDED(ad->GetDesc(&desc)))
            vendor = desc.VendorId;
        return mode == 1 || (mode == -1 && vendor == 0x1002);
    }();
    return on;
}

// FXC marks what it built with D3DCOMPILE_SKIP_OPTIMIZATION (LoopFxcFlags, PCs with 8 logical CPUs or fewer) with a
// flag that tells the graphics driver to leave it unoptimised as well. Clears it and signs the container again;
// false: not set (or not a shader).
constexpr u32 kSkipOptimization = 1u << 15; // (D3D11_1_SB_GLOBAL_FLAG_SKIP_OPTIMIZATION)
// The offset of the shader's dcl_globalFlags token, or 0 (none, or not a shader).
static size_t GlobalFlagsAt(const u8* p, size_t n) {
    auto u32_at = [&](size_t o) { u32 v; std::memcpy(&v, p + o, 4); return v; };
    if (n < 32 || std::memcmp(p, "DXBC", 4) != 0)
        return 0;
    const u32 chunks = u32_at(28);
    for (u32 i = 0; i < chunks && 36 + size_t(i) * 4 <= n; i++) {
        const size_t c = u32_at(32 + i * 4);
        if (c + 16 > n || (std::memcmp(p + c, "SHEX", 4) != 0 && std::memcmp(p + c, "SHDR", 4) != 0))
            continue;
        const size_t end = std::min(n, c + 8 + size_t(u32_at(c + 4)));
        for (size_t o = c + 16; o + 4 <= end;) { // (after the version and the length; the flags are declared first)
            const u32 t = u32_at(o);
            const u32 op = t & 0x7FF, len = (t >> 24) & 0x7F;
            if (op == 0x6A) // dcl_globalFlags
                return o;
            if (op == 0x35 || !len) // (custom data: no flags before it)
                return 0;
            o += size_t(len) * 4;
        }
        return 0;
    }
    return 0;
}
static bool HasSkipOptimization(const u8* p, size_t n) {
    const size_t o = GlobalFlagsAt(p, n);
    u32 t = 0;
    if (o)
        std::memcpy(&t, p + o, 4);
    return o && (t & kSkipOptimization);
}
static bool ClearSkipOptimization(std::vector<u8>& blob) {
    if (!HasSkipOptimization(blob.data(), blob.size()))
        return false;
    const size_t o = GlobalFlagsAt(blob.data(), blob.size());
    u32 t;
    std::memcpy(&t, &blob[o], 4);
    t &= ~kSkipOptimization;
    std::memcpy(&blob[o], &t, 4);
    u32 sum[4];
    dxbc::Checksum(blob.data(), blob.size(), sum);
    std::memcpy(&blob[4], sum, 16);
    return true;
}

// A pixel shader whose only discard is the alpha test the translator appends (HostShader::alpha_cut): that instruction
// becomes NOPs and the container is signed again. False (blob unchanged) with no discard, or with more than one: the
// game's own discards stay, and such a shader gains nothing from losing ours.
static bool CutAlphaTestDiscard(std::vector<u8>& blob) {
    auto u32_at = [&](size_t o) { u32 v; std::memcpy(&v, &blob[o], 4); return v; };
    if (blob.size() < 32 || std::memcmp(blob.data(), "DXBC", 4) != 0)
        return false;
    const u32 chunks = u32_at(28);
    for (u32 i = 0; i < chunks && 36 + size_t(i) * 4 <= blob.size(); i++) {
        const size_t c = u32_at(32 + i * 4);
        if (c + 16 > blob.size() || (std::memcmp(&blob[c], "SHEX", 4) != 0 && std::memcmp(&blob[c], "SHDR", 4) != 0))
            continue;
        const size_t end = std::min(blob.size(), c + 8 + size_t(u32_at(c + 4)));
        size_t at = 0;
        u32 at_len = 0, discards = 0;
        for (size_t o = c + 16; o + 4 <= end;) {
            const u32 t = u32_at(o);
            const u32 op = t & 0x7FF;
            const u32 len = op == 0x35 ? (o + 8 <= end ? u32_at(o + 4) : 0) : (t >> 24) & 0x7F; // (custom data: its own length)
            if (!len || o + size_t(len) * 4 > end)
                return false;
            if (op == 0x0D) // discard
                discards++, at = o, at_len = len;
            o += size_t(len) * 4;
        }
        if (discards != 1)
            return false;
        const u32 nop = (1u << 24) | 0x3A;
        for (u32 k = 0; k < at_len; k++)
            std::memcpy(&blob[at + size_t(k) * 4], &nop, 4);
        u32 sum[4];
        dxbc::Checksum(blob.data(), blob.size(), sum);
        std::memcpy(&blob[4], sum, 16);
        return true;
    }
    return false;
}

// AMD's Windows driver gets no shader marked "do not optimise": an RX 580 on a PC with 8 logical CPUs hung on the title
// screen's lighting shader every time (report 20261223-044419-822146), the only AMD PC under Windows seen with marked
// shaders. The Steam Deck's driver ignores the mark; other cards keep the bytecode they have. MUA3_CLEAR_SKIPOPT=0/1.
bool ShaderCache::ForDriver(std::vector<u8>& blob) {
    static const bool on = [this] {
        if (const char* e = std::getenv("MUA3_CLEAR_SKIPOPT"); e && (*e == '0' || *e == '1'))
            return *e == '1';
        ComPtr<IDXGIDevice> dd;
        ComPtr<IDXGIAdapter> ad;
        DXGI_ADAPTER_DESC desc{};
        const bool amd = SUCCEEDED(dev_->QueryInterface(IID_PPV_ARGS(&dd))) && SUCCEEDED(dd->GetAdapter(&ad)) &&
                         SUCCEEDED(ad->GetDesc(&desc)) && desc.VendorId == 0x1002;
        return amd && !UnderWine();
    }();
    if (!on || !ClearSkipOptimization(blob))
        return false;
    static std::once_flag once;
    std::call_once(once, [] { LOG_INFO("Shader", "unoptimised loop shaders: the graphics driver may optimise them"); });
    return true;
}

// Strict loop shaders: bytecode stored without FXC's optimiser (see LoopFxcFlags: it draws wrongly, and hung AMD's Windows
// driver: RX 580, RX 9070 XT, report 20261224-192428-8c4e79) counts as missing. It is built again, in the setup's shader
// step at the next update or at its next use, and the newer entry later in the pack wins. MUA3_STRICT_LOOPS=0 keeps it;
// so does MUA3_FXC_SKIPOPT_LOOPS=1, which would only build it the same way again.
void ShaderCache::DecideStrictLoops() {
    const char* e = std::getenv("MUA3_STRICT_LOOPS");
    strict_loops_ = !(e && *e == '0') && !SkipLoopOptimisation();
}

bool ShaderCache::HasBytecodeFor(u64 hash, shader::Stage stage) const {
    // (strict: loose files are not trusted unread; the pack holds everything a current version wrote)
    return pack_dxbc_.count(hash) ||
           (!strict_loops_ &&
            fs::exists(cache_dir_ / fmt::format("{:016x}_{}_v{}.dxbc", hash, StageTarget(stage), kTranslatorVersion)));
}

bool ShaderCache::GetBytecode(const HostShader& s, std::vector<u8>& out) {
    if (PackGet(PackDxbc, s.hash, out)) {
        ForDriver(out);
        return true;
    }
    out = common::ReadFile(CachePath(s, StageTarget(s.stage)));
    if (strict_loops_ && HasSkipOptimization(out.data(), out.size()))
        out.clear(); // (strict loop shaders: built again, optimised; the new file replaces it)
    if (out.empty())
        return false;
    PackPut(PackDxbc, s.hash, out); // folded in: the next launch reads it from the pack
    ForDriver(out);
    return true;
}

bool ShaderCache::LoadInfoFor(const HostShader& s, shader::TranslateResult& info) {
    std::vector<u8> data;
    if (PackGet(PackInfo, s.hash, data))
        return DecodeInfo(data, info);
    data = common::ReadFile(InfoPath(s));
    if (!DecodeInfo(data, info))
        return false;
    PackPut(PackInfo, s.hash, data);
    return true;
}

void ShaderCache::SaveInfoFor(const HostShader& s, const shader::TranslateResult& info) {
    const auto data = EncodeInfo(info);
    PackPut(PackInfo, s.hash, data);
    common::WriteFile(InfoPath(s), data);
}

bool ShaderCache::HasFailed(u64 hash) const {
    {
        std::lock_guard lk(pack_mutex_);
        if (pack_fail_.count(hash))
            return true;
    }
    return fs::exists(cache_dir_ / fmt::format("{:016x}_v{}_g{}.fail", hash, kTranslatorVersion, kFailGeneration));
}

void ShaderCache::MarkFailed(u64 hash) {
    {
        std::lock_guard lk(pack_mutex_);
        pack_fail_.insert(hash);
    }
    const u8 generation = kFailGeneration;
    PackPut(PackFail, hash, std::span(&generation, 1));
    std::ofstream(cache_dir_ / fmt::format("{:016x}_v{}_g{}.fail", hash, kTranslatorVersion, kFailGeneration));
}

// A cached base shader skipped translation: its variants are rewritten from the HLSL, so translate it now.
void ShaderCache::EnsureHlsl(HostShader& base) { // (hlsl_mutex_ held)
    if (!base.info.hlsl.empty() || base.is_variant)
        return;
    std::vector<u8> code;
    if (!PackGet(PackKind(PackProgram + StageIndex(base.stage)), base.hash, code))
        code = common::ReadFile(dump_dir_ / fmt::format("{:016x}.{}.bin", base.hash, StageTag(base.stage)));
    if (code.empty())
        return;
    shader::TranslateOptions opt = base.opt;
    auto info = shader::Translate(base.stage, code.data(), code.size(), opt);
    if (info.ok && (info.uses_loop || base.stage == shader::Stage::Compute)) { // (as Build translates it)
        opt.force_lod0 = true;
        info = shader::Translate(base.stage, code.data(), code.size(), opt);
    }
    base.info.hlsl = std::move(info.hlsl);
}

fs::path ShaderCache::CachePath(const HostShader& s, const char* target) const {
    return cache_dir_ / fmt::format("{:016x}_{}_v{}.dxbc", s.hash, target, kTranslatorVersion);
}

bool ShaderCache::Compile(HostShader& s, const std::string& hlsl, std::string& err, bool out_of_process) {
    const char* target = StageTarget(s.stage);
    if (s.stage == shader::Stage::Compute && !ComputeViaFxc(s) && !s.direct_dxbc) {
        std::vector<u8> blob;
        std::string derr;
        std::string src = hlsl;
        const fs::path ovr = fs::path("shader_override") / fmt::format("{:016x}.cs.hlsl", s.hash);
        if (overrides_ && fs::exists(ovr)) {
            const auto text = common::ReadFile(ovr);
            src.assign(text.begin(), text.end());
            LOG_INFO("Shader", "using override {}", ovr.string());
        }
        if (dxbc::CompileHlsl(src, dxbc::Stage::Compute, blob, derr)) {
            // (#8) Where the renderer narrows the global memory helpers (AMD; the Steam Deck), a kernel that uses them is
            // dispatched through its narrowed variant: the base's own driver object (the 8-window form, the largest:
            // 5f7eecfb's took the Deck's shader compiler ~1 GB for nothing) is made only if a dispatch uses the base
            // itself (GetVariant).
            if (!s.is_variant && s.info.uses_gmem && NarrowsGmem() && !std::getenv("MUA3_DXBC_VERIFY")) {
                s.dxbc = std::move(blob);
                s.direct_dxbc = true;
                s.created = false;
                t_path = "cs-direct-deferred";
                return true;
            }
            HRESULT hr;
            {
                std::shared_lock dl(device_mutex_);
                const common::DriverShaderNote note("cs", s.hash, blob.size());
                hr = TestDeviceLost() ? DXGI_ERROR_DEVICE_REMOVED
                                      : dev_->CreateComputeShader(blob.data(), blob.size(), nullptr, &s.cs);
                if (SUCCEEDED(hr))
                    s.dxbc = blob; // (ResetDevice recreates it from this)
                else if (LostNotFailed(s, hr)) {
                    s.dxbc = std::move(blob);
                    s.direct_dxbc = true;
                    t_path = "cs-direct";
                    return true;
                }
            }
            if (SUCCEEDED(hr)) {
                s.direct_dxbc = true;
                t_path = "cs-direct";
                if (std::getenv("MUA3_DXBC_VERIFY")) {
                    // Reference build through FXC (out of process, bounded) for the renderer's A/B comparison.
                    ComPtr<ID3D11ComputeShader> mine = s.cs;
                    s.cs.Reset();
                    std::string ferr;
                    s.no_cache = true;
                    if (Compile(s, hlsl, ferr, true))
                        s.cs_ref = s.cs;
                    else
                        LOG_INFO("Shader", "cs {:016x}: no FXC reference ({})", s.hash, ferr.substr(0, 120));
                    s.cs = mine;
                }
                return true;
            }
            LOG_WARN("Shader", "cs {:016x}: driver rejected direct DXBC ({:#x}), using FXC", s.hash, u32(hr));
        } else {
            LOG_WARN("Shader", "cs {:016x}: direct DXBC failed ({}), using FXC", s.hash, derr);
        }
        s.direct_dxbc = true; // tried; the FXC path below runs once
    }
    fs::path cached = s.no_cache ? fs::path() : CachePath(s, target);
    std::vector<u8> blob;
    if (!s.no_cache && GetBytecode(s, blob))
        cache_hits++;
        t_path = "cache";
    // Debug aid: shader_override/<hash>.<vs|ps>.hlsl replaces the translated HLSL (never cached).
    std::string source = UnderWine() ? WithoutIsnan(hlsl) : hlsl;
    const fs::path override_path =
        fs::path("shader_override") / fmt::format("{:016x}.{}.hlsl", s.hash, StageTag(s.stage));
    if (overrides_ && fs::exists(override_path)) {
        const auto text = common::ReadFile(override_path);
        source.assign(text.begin(), text.end());
        blob.clear();
        cached.clear();
        LOG_INFO("Shader", "using override {}", override_path.string());
    }
    if (blob.empty() && !s.direct_blob.empty()) { // built by the direct backend in Build
        blob = std::move(s.direct_blob);
        t_path = s.text_reused ? "reused-text" : "direct-first";
        s.direct_blob.clear();
        if (!cached.empty()) {
            common::WriteFile(cached, blob);
            if (s.text_reused) { // (its PackText entry is in the pack already: referred to, not stored again)
                const u64 k = TextKey(Hash64(hlsl.data(), hlsl.size()), target);
                PackPut(PackDxbcRef, s.hash, std::span(reinterpret_cast<const u8*>(&k), 8));
            } else {
                PackPut(PackDxbc, s.hash, blob);
            }
        }
    }
    // FXC failed on a vertex / pixel shader (an internal compiler error on some, or a 2-minute timeout): the direct
    // backend builds it instead, so its draws are not left out.
    auto direct_fallback = [&]() {
        // (doubles: the direct backend has none, and its parse error would be a C++ exception the crash handler
        // logs with a stack trace. The only such programs are harvest hits on data no draw uses.)
        // FXC's own optimiser broke ("X8000: Internal Compiler Error: Invalid Bytecode: Abs / Negate modifier not
        // allowed", 13 pixel shaders): the same HLSL without optimisation compiles, and its bytecode is FXC's (the
        // direct backend's costs the drivers more), so that comes first.
        if (err.find("X8000") != std::string::npos) {
            ComPtr<ID3DBlob> code, errors;
            if (SUCCEEDED(D3DCompile(source.data(), source.size(), nullptr, nullptr, nullptr, "main", target,
                                     D3DCOMPILE_SKIP_OPTIMIZATION | D3DCOMPILE_IEEE_STRICTNESS, 0, &code, &errors))) {
                t_path = "fxc-skipopt-retry";
                LOG_INFO("Shader", "{} {:016x}: FXC's optimiser failed ({}), built without optimisation", StageTag(s.stage),
                         s.hash, err.substr(0, 200));
                blob.assign((const u8*)code->GetBufferPointer(), (const u8*)code->GetBufferPointer() + code->GetBufferSize());
                err.clear();
                // strict loop shaders: stored without the mark, or it would be dropped and built again at every launch
                // (the optimiser fails on it every time; these are not the loop shaders strict mode is for)
                if (strict_loops_)
                    ClearSkipOptimization(blob);
                if (!cached.empty()) {
                    common::WriteFile(cached, blob);
                    PackPut(PackDxbc, s.hash, blob);
                }
                return true;
            }
        }
        if (s.stage == shader::Stage::Compute || source.find("asdouble") != std::string::npos)
            return false;
        std::vector<u8> b;
        std::string derr;
        if (!dxbc::CompileHlsl(source, s.stage == shader::Stage::Vertex ? dxbc::Stage::Vertex : dxbc::Stage::Pixel, b,
                               derr))
            return false;
        t_path = "direct-fallback";
        LOG_INFO("Shader", "{} {:016x}: FXC failed ({}), built by the direct backend", StageTag(s.stage), s.hash,
                 err.substr(0, 200));
        blob = std::move(b);
        err.clear();
        if (!cached.empty()) {
            common::WriteFile(cached, blob);
            PackPut(PackDxbc, s.hash, blob);
        }
        return true;
    };
    // FXC in a child process we can kill: some loop shaders make it spin for many minutes. Each worker keeps one
    // compile server child for as long as there are loop shaders queued, instead of starting mua3.exe (240 MB) for
    // every one; the one-shot child is the fallback.
    // FXC's bytecode goes into the pack by its HLSL text (TextKey: the next translator version reuses it where the text
    // did not change), and the program refers to that entry (stored once)
    auto put_bytecode = [&] {
        const u64 k = TextKey(Hash64(hlsl.data(), hlsl.size()), target);
        if (!pack_text_.count(k))
            PackPut(PackText, k, blob);
        PackPut(PackDxbcRef, s.hash, std::span(reinterpret_cast<const u8*>(&k), 8));
    };
    bool served = false;
    if (blob.empty() && out_of_process) {
        if (const int r = FxcServerCompile(source, target, blob, err); r >= 0) {
            served = true;
            t_path = "fxc-server";
            if (r > 0 && !cached.empty()) {
                common::WriteFile(cached, blob);
                put_bytecode();
            }
            if (!err.empty() && !direct_fallback())
                return false;
        }
    }
    if (blob.empty() && out_of_process && !served) {
        const auto tmp = fs::temp_directory_path() / fmt::format("mua3_shader_{:016x}", s.hash);
        const fs::path in = tmp.string() + ".hlsl", out = tmp.string() + ".dxbc";
        common::WriteFile(in, std::span(reinterpret_cast<const u8*>(source.data()), source.size()));
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --compile-shader \"" + in.wstring() + L"\" \"" +
                           out.wstring() + L"\" " + std::wstring(target, target + std::strlen(target));
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | ServerPriority(),
                            nullptr, nullptr, &si, &pi)) {
            err = "could not start shader compiler process";
            return false;
        }
        DWORD code = 1;
        if (WaitForSingleObject(pi.hProcess, 120000) == WAIT_TIMEOUT) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 5000);
            err = "FXC timed out (2 min)";
        } else {
            GetExitCodeProcess(pi.hProcess, &code);
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        if (err.empty()) {
            if (code == 0) {
                blob = common::ReadFile(out);
                t_path = "fxc-oneshot";
                if (!cached.empty() && !blob.empty()) {
                    common::WriteFile(cached, blob);
                    put_bytecode();
                }
            } else {
                const auto e = common::ReadFile(out.string() + ".err");
                err.assign(e.begin(), e.end());
            }
        }
        std::error_code ec;
        fs::remove(in, ec);
        fs::remove(out, ec);
        fs::remove(out.string() + ".err", ec);
        if (!err.empty() && !direct_fallback())
            return false;
    }
    if (blob.empty()) {
        ComPtr<ID3DBlob> code, errors;
        const UINT flags = s.info.uses_loop ? LoopFxcFlags() : UINT(D3DCOMPILE_OPTIMIZATION_LEVEL1 | D3DCOMPILE_IEEE_STRICTNESS);
        const HRESULT hr = D3DCompile(source.data(), source.size(), nullptr, nullptr, nullptr, "main", target, flags, 0,
                                      &code, &errors);
        if (FAILED(hr)) {
            err = errors ? std::string((const char*)errors->GetBufferPointer(), errors->GetBufferSize()) : "D3DCompile failed";
            if (!direct_fallback())
                return false;
        } else {
            blob.assign((const u8*)code->GetBufferPointer(), (const u8*)code->GetBufferPointer() + code->GetBufferSize());
            t_path = "fxc-inproc";
            if (!cached.empty()) {
                common::WriteFile(cached, blob);
                put_bytecode();
            }
        }
    }
    if (s.stage != shader::Stage::Compute)
        ForDriver(blob);
    if (s.prewarm && s.stage != shader::Stage::Compute) {
        // Nobody is waiting for it: the driver object (~2.8 MB of driver memory each) is created at first use. Not
        // resident (by stage, another stage's): built into the pack only, read back at its first use.
        if (s.resident)
            s.dxbc = std::move(blob);
        s.created = false;
        return true;
    }
    return CreateObject(s, blob, err);
}

// A Create*Shader that failed because the device is gone (a driver reset) says nothing about the shader. It was taken
// for a failed one: its draws stayed skipped on the new device, and from a worker the failure marker kept it out of
// every later run (seen in report 20261224-003626-b01c3a).
static thread_local bool t_device_lost = false; // CreateObject on this thread found the device lost
bool ShaderCache::LostNotFailed(HostShader& s, long hr) {
    if (hr != DXGI_ERROR_DEVICE_REMOVED && hr != DXGI_ERROR_DEVICE_HUNG && hr != DXGI_ERROR_DEVICE_RESET &&
        hr != DXGI_ERROR_DRIVER_INTERNAL_ERROR && dev_->GetDeviceRemovedReason() == S_OK)
        return false;
    s.device_lost = true;
    s.created = false;
    LOG_INFO("Shader", "{} {:016x}: graphics device lost, made again on the new one", StageTag(s.stage), s.hash);
    return true;
}

// MUA3_TEST_SHADER_LOST=<from>-<to> (seconds from the first shader): no object can be made then, as after a driver
// reset. With MUA3_TEST_DEVICE_LOST a little later than <to>.
static bool TestDeviceLost() {
    static const char* const e = std::getenv("MUA3_TEST_SHADER_LOST");
    if (!e)
        return false;
    static const auto t0 = std::chrono::steady_clock::now();
    double from = 0, to = 0;
    const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    return std::sscanf(e, "%lf-%lf", &from, &to) == 2 && t >= from && t < to;
}

bool ShaderCache::CreateObject(HostShader& s, const std::vector<u8>& blob, std::string& err) {
    HRESULT hr;
    t_device_lost = false;
    std::shared_lock dl(device_mutex_); // (ResetDevice swaps the device only between creations)
    const auto k0 = std::chrono::steady_clock::now(); // the driver builds its native code here
    const common::DriverShaderNote note(StageTag(s.stage), s.hash, blob.size());
    if (TestDeviceLost())
        hr = DXGI_ERROR_DEVICE_REMOVED;
    else if (s.stage == shader::Stage::Vertex)
        hr = dev_->CreateVertexShader(blob.data(), blob.size(), nullptr, &s.vs);
    else if (s.stage == shader::Stage::Compute)
        hr = dev_->CreateComputeShader(blob.data(), blob.size(), nullptr, &s.cs);
    else {
        // MUA3_CUT_ALPHA_TEST=1 turns it on. Off by default: the Vulkan renderer gained 10 ms a frame from the same
        // change on a phone GPU, but on a desktop card the lighting draws cost 0.1-0.4 ms and showed no difference;
        // to be measured on the Steam Deck and on integrated graphics.
        static const bool keep = std::getenv("MUA3_CUT_ALPHA_TEST") == nullptr;
        std::vector<u8> cut;
        if (!keep) {
            cut = blob;
            if (!CutAlphaTestDiscard(cut))
                cut.clear();
        }
        s.ps_alpha.Reset();
        s.alpha_cut = !cut.empty();
        const auto& use = cut.empty() ? blob : cut;
        hr = dev_->CreatePixelShader(use.data(), use.size(), nullptr, &s.ps);
        if (s.alpha_cut)
            if (const u32 n = ++alpha_cut_count; n == 1 || n == 100 || n == 1000)
                LOG_INFO("Shader", "pixel shaders made without the alpha-test discard: {} so far", n);
    }
    if (&blob != &s.dxbc)
        s.dxbc = blob; // kept: input layouts (vertex), recreation after the object was released, ResetDevice
    if (s.key[6]) // a motion-vector variant has them if its signature names VELPREV (cached bytecode included)
        s.velocity = std::search(blob.begin(), blob.end(), std::begin("VELPREV"), std::end("VELPREV") - 1) != blob.end();
    const u64 kn = u64((std::chrono::steady_clock::now() - k0).count());
    create_ns += kn;
    if (FILE* times = TimesFile()) {
        std::lock_guard lk(g_times_mutex);
        std::fprintf(times, "%016llx,%s,%d,0,%zu,0,create,%.2f,%d,0\n", (unsigned long long)s.hash, StageTag(s.stage),
                     int(s.is_variant), blob.size(), kn / 1e6, int(SUCCEEDED(hr)));
        std::fflush(times);
    }
    if (FAILED(hr) && LostNotFailed(s, hr)) {
        t_device_lost = true;
        return true;
    }
    if (FAILED(hr)) {
        err = fmt::format("Create shader failed {:#x}", u32(hr));
        return false;
    }
    return true;
}

ID3D11PixelShader* ShaderCache::WithAlphaTest(HostShader* s) {
    if (!s->alpha_cut || !s->ps)
        return s->ps.Get();
    if (!s->ps_alpha) {
        if (s->dxbc.empty())
            GetBytecode(*s, s->dxbc);
        std::shared_lock dl(device_mutex_);
        const common::DriverShaderNote note("ps", s->hash, s->dxbc.size());
        if (FAILED(dev_->CreatePixelShader(s->dxbc.data(), s->dxbc.size(), nullptr, &s->ps_alpha)))
            return s->ps.Get(); // (the device is gone; the draw is dropped with it)
        if (const u32 n = ++alpha_kept_count; n == 1 || n == 100 || n == 1000)
            LOG_INFO("Shader", "pixel shaders also made with the alpha test (drawn with it on): {} so far", n);
    }
    return s->ps_alpha.Get();
}

void ShaderCache::Realize(HostShader* s) {
    if (s->created.load(std::memory_order_acquire))
        return;
    if (s->creating.exchange(true, std::memory_order_acq_rel)) { // CreateObjectsAhead is making it right now
        while (!s->created.load(std::memory_order_acquire)) {
            if (!s->creating.load(std::memory_order_acquire)) // (it gave up: the device was lost)
                return Realize(s);
            std::this_thread::yield();
        }
        return;
    }
    std::string err;
    const auto r0 = std::chrono::steady_clock::now();
    if (s->dxbc.empty()) // (not resident: from the pack, mapped)
        GetBytecode(*s, s->dxbc);
    s->resident = true;
    const bool made = CreateObject(*s, s->dxbc, err);
    realize_ns += u64((std::chrono::steady_clock::now() - r0).count());
    if (!made) {
        LOG_ERROR("Shader", "{} {:016x}: {}", StageTag(s->stage), s->hash, err);
        s->ok = false;
        s->state = HostShader::Failed;
    }
    realized++;
    live_objects++;
    s->created.store(true, std::memory_order_release);
}

void ShaderCache::CreateObjectsAhead(std::vector<HostShader*> list) {
    SetThreadDescription(GetCurrentThread(), L"ShaderObjectsAhead");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    const auto t0 = std::chrono::steady_clock::now();
    u32 n = 0;
    for (HostShader* s : list) {
        if (ahead_stop_)
            return;
        // (the GPU thread may have made it at a draw meanwhile; `creating` keeps the two from both making it)
        if (s->created.load(std::memory_order_acquire) || s->creating.exchange(true, std::memory_order_acq_rel))
            continue;
        if (s->dxbc.empty()) // (by stage: read back from the pack)
            GetBytecode(*s, s->dxbc);
        std::string err;
        if (!CreateObject(*s, s->dxbc, err)) {
            LOG_ERROR("Shader", "{} {:016x}: {}", StageTag(s->stage), s->hash, err);
            s->ok = false;
            s->state = HostShader::Failed;
        } else if (t_device_lost) { // (made at its first draw on the new device)
            s->creating.store(false, std::memory_order_release);
            continue;
        }
        live_objects++;
        created_ahead++;
        s->created.store(true, std::memory_order_release);
        // ~0.2 ms each from the driver's disk cache: a short pause now and then keeps the driver's locks free for
        // the GPU thread
        if (++n % 8 == 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    LOG_INFO("Shader", "driver objects created ahead: {} of the {} shaders drawn in earlier sessions in {:.2f} s", n,
             list.size(), std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
}

void ShaderCache::ResetDevice(ID3D11Device* dev) {
    const auto t0 = std::chrono::steady_clock::now();
    // Every Create*Shader (workers, CreateObjectsAhead, the driver re-warm, Realize) holds device_mutex_ shared: once
    // this has it, none is in flight on the old device, and those that follow use the new one.
    std::unique_lock dl(device_mutex_);
    dev_ = dev;
    u32 dropped = 0, compute = 0, lost = 0;
    for (auto& [hash, sp] : shaders_) {
        HostShader& s = *sp;
        s.cs_ref.Reset();
        const bool was_lost = s.device_lost.exchange(false);
        if (s.stage == shader::Stage::Compute) {
            if (!s.cs && !was_lost)
                continue; // not built yet (its worker creates it on the new device) or failed
            s.cs.Reset();
            const common::DriverShaderNote note("cs", hash, s.dxbc.size());
            const HRESULT hr = s.dxbc.empty() ? E_FAIL
                                              : dev_->CreateComputeShader(s.dxbc.data(), s.dxbc.size(), nullptr, &s.cs);
            if (SUCCEEDED(hr)) {
                s.created = true;
                compute++;
            } else if (!s.dxbc.empty() && LostNotFailed(s, hr)) { // (lost again already: at the next reset)
                lost++;
            } else {
                LOG_ERROR("Shader", "cs {:016x}: not recreated on the new device", hash);
                s.ok = false;
                s.state = HostShader::Failed;
                lost++;
            }
            continue;
        }
        if (s.vs || s.ps || was_lost) { // made again from the kept bytecode at its next draw (Realize), as after Tick's release
            s.vs.Reset();
            s.ps.Reset();
            s.ps_alpha.Reset();
            s.created = false;
            s.creating = false;
            dropped++;
        }
    }
    live_objects = 0;
    device_resets++;
    LOG_WARN("Shader", "device reset: {} vertex / pixel objects dropped (made again at their next draw), {} compute "
             "shaders recreated, {} lost, in {:.1f} ms", dropped, compute, lost,
             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
}

std::string DriverVersion(ID3D11Device* dev);

// Wine / Proton: the Linux side, read through the Z: drive.
static std::string WinePath(std::string unix_path) {
    std::replace(unix_path.begin(), unix_path.end(), '/', '\\');
    return "Z:" + unix_path;
}
// (Read until ReadFile returns 0 bytes: procfs files report size 0 and read a page at a time; a stream read of a Steam
// Deck's /proc/self/maps stopped after its first 4 KB.)
static std::string ReadUnixFile(const char* unix_path) {
    std::string out;
    const HANDLE h = CreateFileA(WinePath(unix_path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                 OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return out;
    char buf[16384];
    DWORD got = 0;
    while (out.size() < (64u << 20) && ReadFile(h, buf, sizeof(buf), &got, nullptr) && got)
        out.append(buf, got);
    CloseHandle(h);
    return out;
}
// The process's Linux environment (Wine's own may lack or rewrite some variables).
static std::string UnixEnv(const char* name) {
    static const std::string env = ReadUnixFile("/proc/self/environ");
    const std::string key = std::string(name) + "=";
    for (size_t at = 0; at < env.size();) {
        size_t e = env.find('\0', at);
        if (e == std::string::npos)
            e = env.size();
        if (env.compare(at, key.size(), key) == 0)
            return env.substr(at + key.size(), e - at - key.size());
        at = e + 1;
    }
    return {};
}
// A Linux file's "<name> <size> <modification time>" ("" when it cannot be read).
static std::string UnixFileId(const std::string& unix_path) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExA(WinePath(unix_path).c_str(), GetFileExInfoStandard, &a))
        return {};
    return fmt::format("{} {} {:x}", unix_path.substr(unix_path.rfind('/') + 1),
                       (u64(a.nFileSizeHigh) << 32) | a.nFileSizeLow,
                       (u64(a.ftLastWriteTime.dwHighDateTime) << 32) | a.ftLastWriteTime.dwLowDateTime);
}
// Under Wine the adapter's driver version is DXVK's fixed one (AMD: "32.0.65535.65535"), the same across Mesa updates.
// The Vulkan driver library tells them apart (its name, size and time): the one this process has loaded
// (/proc/self/maps), else the one the Vulkan loader's ICD file names (VK_DRIVER_FILES / VK_ICD_FILENAMES, else the
// usual icd.d folders; the ICD file itself when its library cannot be found).
static std::string WineVulkanDriver(u32 vendor) {
    static const std::string id = [vendor] {
        const std::string maps = ReadUnixFile("/proc/self/maps");
        u32 vulkan_lines = 0;
        for (size_t at = 0; at < maps.size();) {
            size_t e = maps.find('\n', at);
            if (e == std::string::npos)
                e = maps.size();
            std::string line = maps.substr(at, e - at);
            at = e + 1;
            const size_t slash = line.find('/');
            if (slash == std::string::npos)
                continue;
            std::string path = line.substr(slash);
            if (const size_t d = path.find(" (deleted)"); d != std::string::npos)
                path.resize(d);
            vulkan_lines += path.find("vulkan") != std::string::npos;
            const std::string name = path.substr(path.rfind('/') + 1);
            if (name.rfind("libvulkan_", 0) != 0 && name.find("nvidia-glcore") == std::string::npos)
                continue;
            const std::string f = UnixFileId(path);
            LOG_INFO("Shader", "Vulkan driver (loaded): {} [{}]", path, f);
            return f.empty() ? name : f;
        }
        LOG_INFO("Shader", "Vulkan driver: not in /proc/self/maps ({} bytes, {} lines naming vulkan); trying ICD files",
                 maps.size(), vulkan_lines);
        // ICD files: JSON with "library_path": "<path or file name>"
        std::vector<std::string> icds;
        auto split = [&](const std::string& v) {
            for (size_t at = 0; at <= v.size();) {
                size_t e = v.find(':', at);
                if (e == std::string::npos)
                    e = v.size();
                if (e > at)
                    icds.push_back(v.substr(at, e - at));
                at = e + 1;
            }
        };
        split(UnixEnv("VK_DRIVER_FILES"));
        split(UnixEnv("VK_ICD_FILENAMES"));
        const char* want = vendor == 0x1002 ? "radeon" : vendor == 0x8086 ? "intel" : vendor == 0x10de ? "nvidia" : "";
        if (icds.empty())
            for (const char* dir : {"/usr/share/vulkan/icd.d", "/etc/vulkan/icd.d", "/run/host/usr/share/vulkan/icd.d"}) {
                std::error_code ec;
                for (fs::directory_iterator it(WinePath(dir), ec), end; !ec && it != end; it.increment(ec)) {
                    const std::string n = it->path().filename().string();
                    if (*want && n.find(want) != std::string::npos && n.find("x86_64") != std::string::npos)
                        icds.push_back(std::string(dir) + "/" + n);
                }
            }
        for (const std::string& icd : icds) {
            if (*want && icd.find(want) == std::string::npos && icds.size() > 1)
                continue;
            const std::string json = ReadUnixFile(icd.c_str());
            std::string lib;
            if (const size_t k = json.find("\"library_path\""); k != std::string::npos) {
                const size_t q1 = json.find('"', json.find(':', k) + 1);
                const size_t q2 = q1 == std::string::npos ? q1 : json.find('"', q1 + 1);
                if (q2 != std::string::npos)
                    lib = json.substr(q1 + 1, q2 - q1 - 1);
            }
            std::vector<std::string> tries;
            if (!lib.empty() && lib[0] == '/')
                tries.push_back(lib);
            else if (!lib.empty()) {
                if (lib.find('/') != std::string::npos)
                    tries.push_back(icd.substr(0, icd.rfind('/') + 1) + lib);
                for (const char* d : {"/usr/lib/x86_64-linux-gnu/", "/usr/lib64/", "/usr/lib/",
                                      "/run/host/usr/lib/x86_64-linux-gnu/", "/run/host/usr/lib64/", "/run/host/usr/lib/"})
                    tries.push_back(d + lib);
            }
            for (const std::string& t : tries)
                if (std::string f = UnixFileId(t); !f.empty()) {
                    LOG_INFO("Shader", "Vulkan driver (ICD {}): {} [{}]", icd, t, f);
                    return f;
                }
            if (std::string f = UnixFileId(icd); !f.empty()) {
                LOG_INFO("Shader", "Vulkan driver: ICD file {} (library {} not found) [{}]", icd, lib, f);
                return f;
            }
        }
        LOG_INFO("Shader", "Vulkan driver: not identified ({} ICD files); driver key is the adapter's version only",
                 icds.size());
        return std::string();
    }();
    return id;
}
// Bytes in Mesa's shader disk cache (~0: not found). A cleared cache (Steam's "clear shader cache", a deleted
// ~/.cache) keeps the driver library, so driver_warmed.bin also keeps the cache size it saw: far smaller now means the
// driver has lost what it was handed. Measured at most every 30 s.
static u64 MesaCacheBytes(bool fresh = false) {
    static std::mutex m;
    static u64 bytes = ~0ull;
    static std::chrono::steady_clock::time_point at{};
    std::lock_guard lock(m);
    const auto now = std::chrono::steady_clock::now();
    if (!fresh && at != std::chrono::steady_clock::time_point{} && now - at < std::chrono::seconds(30))
        return bytes;
    at = now;
    // Mesa uses MESA_SHADER_CACHE_DIR alone when it is set (its mesa_shader_cache* folders inside), else
    // $XDG_CACHE_HOME, else ~/.cache
    std::vector<std::string> dirs;
    std::string base = UnixEnv("MESA_SHADER_CACHE_DIR");
    if (base.empty())
        base = UnixEnv("XDG_CACHE_HOME");
    if (base.empty() && !UnixEnv("HOME").empty())
        base = UnixEnv("HOME") + "/.cache";
    if (!base.empty())
        for (const char* sub : {"/mesa_shader_cache", "/mesa_shader_cache_db", "/mesa_shader_cache_sf"})
            dirs.push_back(base + sub);
    u64 total = 0;
    bool found = false;
    for (const std::string& d : dirs) {
        std::error_code ec;
        const fs::path p = WinePath(d);
        if (!fs::is_directory(p, ec))
            continue;
        found = true;
        for (fs::recursive_directory_iterator it(p, ec), end; !ec && it != end; it.increment(ec))
            if (it->is_regular_file(ec))
                total += it->file_size(ec);
    }
    bytes = found ? total : ~0ull;
    static bool logged = false;
    if (!logged) {
        logged = true;
        LOG_INFO("Shader", "Mesa shader cache: {} ({})", base.empty() ? "?" : base,
                 found ? fmt::format("{} MB", total >> 20) : std::string("not found"));
    }
    return bytes;
}
static constexpr const char* kCacheTag = "|mesa_cache=";

// The bytecode the graphics driver has been handed (its disk cache has the GPU code): shader_cache/driver_warmed.bin
// = u32 length + the driver's "<vendor> <version>" (under Wine also its Vulkan library and "|mesa_cache=<bytes>"),
// then Hash64 of each vertex / pixel bytecode blob. Another driver (an update, another GPU) or a cleared driver cache
// starts empty, so everything is handed over again; bytecode new to the pack (an update, a translator version) is the
// only thing handed over otherwise.
// Returns whether the record is this driver's (and, under Wine, its Mesa cache was not cleared since); `set` gets the
// hashes when it is.
static bool ReadWarmed(const fs::path& file, const std::string& version, std::unordered_set<u64>* set,
                       u64* saved_cache_bytes) {
    if (saved_cache_bytes)
        *saved_cache_bytes = ~0ull;
    const auto d = common::ReadFile(file);
    u32 len = 0;
    if (d.size() < 4 || (std::memcpy(&len, d.data(), 4), d.size() < 4 + size_t(len)))
        return false;
    std::string key(d.begin() + 4, d.begin() + 4 + len);
    u64 cache_bytes = ~0ull;
    if (const size_t t = key.find(kCacheTag); t != std::string::npos) {
        cache_bytes = std::strtoull(key.c_str() + t + std::strlen(kCacheTag), nullptr, 10);
        key.resize(t);
    }
    if (key != version)
        return false;
    if (UnderWine() && cache_bytes != ~0ull && cache_bytes >= (8ull << 20)) {
        const u64 now = MesaCacheBytes();
        if (now != ~0ull && now < cache_bytes / 4) {
            LOG_INFO("Shader", "graphics driver's shader cache was cleared ({} MB, {} MB when last prepared): every "
                     "shader handed over again", now >> 20, cache_bytes >> 20);
            return false;
        }
    }
    if (saved_cache_bytes)
        *saved_cache_bytes = cache_bytes;
    for (size_t p = 4 + len; set && p + 8 <= d.size(); p += 8) {
        u64 h;
        std::memcpy(&h, d.data() + p, 8);
        set->insert(h);
    }
    return true;
}
std::unordered_set<u64> ShaderCache::LoadWarmed(const std::string& version, u64* saved_cache_bytes) const {
    std::unordered_set<u64> set;
    ReadWarmed(cache_dir_ / "driver_warmed.bin", version, &set, saved_cache_bytes);
    return set;
}

void ShaderCache::SaveWarmed(const std::string& driver, const std::unordered_set<u64>& set) const {
    std::string version = driver;
    if (UnderWine())
        if (const u64 b = MesaCacheBytes(); b != ~0ull)
            version += fmt::format("{}{}", kCacheTag, b);
    std::vector<u8> d(4 + version.size() + set.size() * 8);
    const u32 len = u32(version.size());
    std::memcpy(d.data(), &len, 4);
    std::memcpy(d.data() + 4, version.data(), version.size());
    size_t p = 4 + version.size();
    for (const u64 h : set)
        std::memcpy(d.data() + p, &h, 8), p += 8;
    common::WriteFile(cache_dir_ / "driver_warmed.bin", d);
}

// Every vertex / pixel shader's driver object the driver has not had yet created once and released: the driver
// compiles each in the background and keeps the GPU code in its disk cache (setup step; GPU thread idle). Returns how
// many were handed over (already_warm: how many it had).
u32 ShaderCache::WarmDriverCache(u32* already_warm) {
    const std::string version = DriverVersion(dev_);
    auto warmed = LoadWarmed(version);
    u32 n = 0, had = 0;
    for (auto& [hash, sp] : shaders_) {
        HostShader& s = *sp;
        if (s.state != HostShader::Ready || !s.ok || s.dxbc.empty() || s.stage == shader::Stage::Compute)
            continue;
        const u64 h = Hash64(s.dxbc.data(), s.dxbc.size());
        if (!version.empty() && warmed.count(h)) {
            had++;
            continue;
        }
        const common::DriverShaderNote note(StageTag(s.stage), hash, s.dxbc.size());
        if (s.stage == shader::Stage::Vertex) {
            ComPtr<ID3D11VertexShader> o;
            dev_->CreateVertexShader(s.dxbc.data(), s.dxbc.size(), nullptr, &o);
        } else {
            ComPtr<ID3D11PixelShader> o;
            dev_->CreatePixelShader(s.dxbc.data(), s.dxbc.size(), nullptr, &o);
        }
        warmed.insert(h);
        n++;
    }
    // Compute kernels (and their variants): a driver compiles one at its first dispatch, not at its creation (DXVK:
    // the compute pipeline; a Steam Deck spent 27 and 67 s in a level's first dispatches of ~100 KB kernels). Each is
    // dispatched once, indirectly with zero thread groups: the pipeline is built, the GPU runs nothing.
    ComPtr<ID3D11DeviceContext> ctx;
    dev_->GetImmediateContext(&ctx);
    ComPtr<ID3D11Buffer> zero_args;
    {
        const u32 zeros[3] = {0, 0, 0};
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = sizeof(zeros);
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
        D3D11_SUBRESOURCE_DATA init{zeros, 0, 0};
        dev_->CreateBuffer(&bd, &init, &zero_args);
    }
    // Each dispatch is waited for (an event query): the time is the driver's pipeline compile, logged per kernel, and
    // the setup does not move on while compiles are still queued. MUA3_WARM_DISPATCH=1: a real Dispatch(1, 1, 1) with
    // nothing bound instead of the empty indirect one (test: whether a driver skips empty dispatches).
    const bool real_dispatch = [] {
        const char* e = std::getenv("MUA3_WARM_DISPATCH");
        return e && *e == '1';
    }();
    ComPtr<ID3D11Query> done;
    {
        D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
        dev_->CreateQuery(&qd, &done);
    }
    u32 kernels = 0;
    double total_ms = 0, slowest_ms = 0;
    // Progress on stdout (the setup's window): a big kernel can take a Steam Deck's driver over a minute, ~10 min for
    // all of them, so the player sees which one of how many, and that it is still working
    u32 to_do = 0;
    {
        std::unordered_set<u64> blobs; // (variants with the same bytecode as another: one compile)
        for (auto& [hash, sp] : shaders_)
            if (sp->stage == shader::Stage::Compute && sp->state == HostShader::Ready && sp->ok && !sp->dxbc.empty()) {
                const u64 h = Hash64(sp->dxbc.data(), sp->dxbc.size());
                if (!(!version.empty() && warmed.count(h)) && blobs.insert(h).second)
                    to_do++;
            }
    }
    const auto c0 = std::chrono::steady_clock::now();
    auto last_say = c0 - std::chrono::minutes(1);
    auto say = [&](const std::string& line) {
        std::fputs(line.c_str(), stdout);
        std::fputc(10, stdout); // newline
        std::fflush(stdout);
        LOG_INFO("Setup", "{}", line); // (build_shaders.log: under Proton the only place it is seen without the wizard)
        last_say = std::chrono::steady_clock::now();
    };
    for (auto& [hash, sp] : shaders_) {
        HostShader& s = *sp;
        if (!ctx || !zero_args || s.stage != shader::Stage::Compute || s.state != HostShader::Ready || !s.ok ||
            s.dxbc.empty())
            continue;
        const u64 h = Hash64(s.dxbc.data(), s.dxbc.size());
        if (!version.empty() && warmed.count(h)) {
            had++;
            continue;
        }
        const auto k0 = std::chrono::steady_clock::now();
        if (k0 - last_say >= std::chrono::seconds(10))
            say(fmt::format("Preparing compute programs in the graphics driver: {} of {} ({:.0f} s so far)...",
                            kernels + 1, to_do, std::chrono::duration<double>(k0 - c0).count()));
        ComPtr<ID3D11ComputeShader> cs = s.cs;
        if (!cs) {
            const common::DriverShaderNote note("cs", hash, s.dxbc.size());
            if (FAILED(dev_->CreateComputeShader(s.dxbc.data(), s.dxbc.size(), nullptr, &cs)))
                continue;
        }
        common::NoteFirstDispatch(hash);
        ctx->CSSetShader(cs.Get(), nullptr, 0);
        if (real_dispatch)
            ctx->Dispatch(1, 1, 1);
        else
            ctx->DispatchIndirect(zero_args.Get(), 0);
        if (done) {
            ctx->End(done.Get());
            ctx->Flush();
            BOOL fin = FALSE;
            const auto cap = k0 + std::chrono::minutes(5);
            while (ctx->GetData(done.Get(), &fin, sizeof(fin), 0) != S_OK && std::chrono::steady_clock::now() < cap) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                if (std::chrono::steady_clock::now() - last_say >= std::chrono::seconds(15))
                    say(fmt::format("Still preparing compute program {} of {} (a large one: {:.0f} s; this can take "
                                    "over a minute)...", kernels + 1, to_do,
                                    std::chrono::duration<double>(std::chrono::steady_clock::now() - k0).count()));
            }
        } else {
            ctx->Flush();
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - k0).count();
        total_ms += ms;
        slowest_ms = std::max(slowest_ms, ms);
        LOG_INFO("Shader", "driver warm-up: cs {:016x}{} ({} bytes) {:.0f} ms", s.hash,
                 s.base ? fmt::format(" (variant of {:016x})", s.base->hash) : std::string(), s.dxbc.size(), ms);
        warmed.insert(h);
        n++, kernels++;
    }
    if (kernels)
        LOG_INFO("Shader", "driver warm-up: {} compute kernels in {:.1f} s (slowest {:.1f} s){}", kernels,
                 total_ms / 1000, slowest_ms / 1000, real_dispatch ? ", real 1x1x1 dispatches" : "");
    if (ctx) {
        ctx->CSSetShader(nullptr, nullptr, 0);
        ctx->Flush();
    }
    if (kernels)
        LOG_INFO("Shader", "driver warm-up: {} compute kernels dispatched empty (their pipelines built)", kernels);
    if (!version.empty())
        SaveWarmed(version, warmed);
    if (already_warm)
        *already_warm = had;
    return n;
}

// The driver's compiler threads run in this process: done when its CPU time has stopped growing (under 3% of one
// CPU over 3 s). Returns the seconds waited.
// Under Wine GetProcessTimes misses the driver's own (Linux) threads, and Wine's own threads use ~0.1 CPU all along:
// /proc/self/stat's utime + stime (clock ticks, 100 a second) is read, and the Mesa disk cache's growth decides
// (below). Progress is printed every 30 s.
double WaitForDriverCompiles(std::chrono::seconds cap) {
    auto cpu_s = [] {
        if (UnderWine()) {
            const std::string st = ReadUnixFile("/proc/self/stat");
            const size_t paren = st.rfind(')');
            if (paren != std::string::npos) {
                // fields after "(comm)": state is field 3, utime 14, stime 15
                std::istringstream in(st.substr(paren + 1));
                std::string f;
                u64 utime = 0, stime = 0;
                for (int i = 3; i <= 15 && (in >> f); i++)
                    if (i == 14)
                        utime = std::strtoull(f.c_str(), nullptr, 10);
                    else if (i == 15)
                        stime = std::strtoull(f.c_str(), nullptr, 10);
                if (utime + stime)
                    return double(utime + stime) / 100.0;
            }
        }
        FILETIME c, e, k, u;
        GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
        auto v = [](const FILETIME& f) { return double((u64(f.dwHighDateTime) << 32) | f.dwLowDateTime) * 1e-7; };
        return v(k) + v(u);
    };
    const auto t0 = std::chrono::steady_clock::now();
    auto secs = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
    const double first = cpu_s();
    double last = first;
    int quiet = 0;
    // Wine: the driver's disk cache growing is the measure (a Steam Deck's CPU reading stayed low while DXVK had
    // thousands of compiles queued, and the setup stopped after 6 s with 2.8 MB written of ~57). Done when it has not
    // grown for 30 s, at least 30 s in; without a readable cache, the CPU rule (0.3 CPU over two samples), 30 s in.
    const bool wine = UnderWine();
    u64 cache = wine ? MesaCacheBytes(true) : ~0ull;
    const u64 cache0 = cache;
    double cache_changed = 0;
    auto next_log = t0 + std::chrono::seconds(30);
    while (std::chrono::steady_clock::now() - t0 < cap) {
        std::this_thread::sleep_for(std::chrono::seconds(3));
        const double now = cpu_s();
        const double t = secs();
        bool idle;
        if (!wine) {
            idle = now - last < 0.09; // under 3% of one CPU over 3 s
        } else {
            const bool cpu_quiet = now - last < 0.9;
            quiet = cpu_quiet ? quiet + 1 : 0;
            const u64 c = MesaCacheBytes(true);
            if (c != cache)
                cache = c, cache_changed = t;
            LOG_INFO("Shader", "driver wait {:.0f} s: {:.2f} CPU s in the last {:.0f} s, Mesa cache {}", t, now - last,
                     3.0, c == ~0ull ? std::string("?") : fmt::format("{:.1f} MB", double(c) / (1 << 20)));
            idle = t >= 30 && (c != ~0ull ? t - cache_changed >= 30 : quiet >= 2);
        }
        last = now;
        if (idle)
            break;
        if (std::chrono::steady_clock::now() >= next_log) {
            next_log += std::chrono::seconds(30);
            const std::string line = fmt::format(
                "The graphics driver is still compiling ({:.0f} s, {:.0f} CPU seconds so far{})...", t, now - first,
                cache != ~0ull ? fmt::format(", its cache {:.0f} MB", double(cache) / (1 << 20)) : std::string());
            LOG_INFO("Shader", "{}", line);
            std::fputs((line + "\n").c_str(), stdout);
            std::fflush(stdout);
        }
    }
    if (wine && cache != ~0ull)
        LOG_INFO("Shader", "driver wait done at {:.0f} s: Mesa cache {:.1f} -> {:.1f} MB, {:.0f} CPU s", secs(),
                 cache0 == ~0ull ? 0.0 : double(cache0) / (1 << 20), double(cache) / (1 << 20), last - first);
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

// "<vendor id> <driver version>" of the device's adapter ("" when unknown): a new driver starts with an empty cache.
static std::string AdapterDriverVersion(IDXGIAdapter* adapter) {
    DXGI_ADAPTER_DESC desc{};
    LARGE_INTEGER umd{};
    if (!adapter || FAILED(adapter->GetDesc(&desc)) ||
        FAILED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd)))
        return {};
    const u64 v = u64(umd.QuadPart);
    std::string s =
        fmt::format("{:04x} {}.{}.{}.{}", desc.VendorId, v >> 48, (v >> 32) & 0xFFFF, (v >> 16) & 0xFFFF, v & 0xFFFF);
    // Wine: DXVK's version is fixed; the Vulkan driver library changes with a Mesa / driver update
    if (UnderWine())
        if (const std::string lib = WineVulkanDriver(desc.VendorId); !lib.empty())
            s += " " + lib;
    return s;
}
std::string DriverVersion(ID3D11Device* dev) {
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&dxgi))) || FAILED(dxgi->GetAdapter(&adapter)))
        return {};
    return AdapterDriverVersion(adapter.Get());
}

// ---------------------------------------------------------------- first start under Wine
// A Steam Deck install is built on a Windows PC and copied over (the setup cannot build under Proton): its shader pack
// is complete, but the Deck's driver step (DXVK / RADV building the compute pipelines and the shaders into Mesa's
// cache, ~15 min) never ran, and a level's first dispatches of the big kernels froze it for 60-70 s each. On a start
// under Wine whose driver_warmed.bin is not this driver's (a copied PC install: "10de ..."; a Mesa update; a cleared
// cache), the setup's shader step runs first as a hidden child (`--build-shaders`: pack hits, then the driver step),
// behind a small window with its progress; then the game boots. Closing the window, a failure or 40 minutes: the
// game boots anyway (the old behaviour). MUA3_NO_FIRST_START_PREP=1 skips it (tests).
namespace {
struct PrepState {
    std::mutex m;
    std::string line = "Starting...";
    float frac = 0;
    std::chrono::steady_clock::time_point wait_start{};
};
PrepState* g_prep = nullptr;
HWND g_prep_wnd = nullptr;
bool g_prep_closed = false;

LRESULT CALLBACK PrepWndProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CLOSE:
        g_prep_closed = true;
        return 0;
    case WM_TIMER:
        InvalidateRect(w, nullptr, TRUE);
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(w, &ps);
        RECT rc;
        GetClientRect(w, &rc);
        FillRect(dc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(235, 235, 235));
        std::string line;
        float frac = 0;
        if (g_prep) {
            std::lock_guard lock(g_prep->m);
            line = g_prep->line;
            frac = g_prep->frac;
        }
        const int W = rc.right, pad = 24;
        HFONT big = CreateFontA(30, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0,
                                "Segoe UI");
        HFONT small_font = CreateFontA(19, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0,
                                  "Segoe UI");
        HGDIOBJ old = SelectObject(dc, big);
        RECT t{pad, 20, W - pad, 60};
        DrawTextA(dc, "Preparing shaders for your graphics driver", -1, &t, DT_LEFT | DT_SINGLELINE);
        SelectObject(dc, small_font);
        RECT t2{pad, 64, W - pad, 112};
        DrawTextA(dc,
                  "First start on this device: about 15 minutes, once. The game starts by itself when it is done.",
                  -1, &t2, DT_LEFT | DT_WORDBREAK);
        RECT bar{pad, 124, W - pad, 150};
        HBRUSH back = CreateSolidBrush(RGB(60, 60, 60)), fill = CreateSolidBrush(RGB(70, 140, 230));
        FillRect(dc, &bar, back);
        RECT f = bar;
        f.right = bar.left + LONG(float(bar.right - bar.left) * std::clamp(frac, 0.0f, 1.0f));
        FillRect(dc, &f, fill);
        DeleteObject(back);
        DeleteObject(fill);
        SetTextColor(dc, RGB(190, 190, 190));
        RECT t3{pad, 160, W - pad, 205};
        DrawTextA(dc, line.c_str(), -1, &t3, DT_LEFT | DT_WORDBREAK | DT_END_ELLIPSIS);
        SetTextColor(dc, RGB(140, 140, 140));
        RECT t4{pad, 212, W - pad, 252};
        DrawTextA(dc, "Closing this window skips it: some levels may then pause for up to a minute the first time.",
                  -1, &t4, DT_LEFT | DT_WORDBREAK);
        SelectObject(dc, old);
        DeleteObject(big);
        DeleteObject(small_font);
        EndPaint(w, &ps);
        return 0;
    }
    }
    return DefWindowProcA(w, msg, wp, lp);
}

// The child's stdout line -> the window's text and bar (the setup's stages: shaders 0-10%, compute 10-75%, the
// driver's cache settling 75-98%)
void PrepLine(PrepState& st, const std::string& line) {
    int a = 0, b = 0;
    double secs = 0;
    std::lock_guard lock(st.m);
    if (std::sscanf(line.c_str(), " %d of %d left", &a, &b) == 2 && b > 0) {
        st.frac = 0.10f * float(b - a) / float(b);
        st.line = fmt::format("Shaders: {} / {}", b - a, b);
    } else if ((std::sscanf(line.c_str(), "Preparing compute programs in the graphics driver: %d of %d", &a, &b) == 2 ||
                std::sscanf(line.c_str(), "Still preparing compute program %d of %d", &a, &b) == 2) &&
               b > 0) {
        st.frac = 0.10f + 0.65f * float(a - 1) / float(b);
        st.line = line.rfind("Still", 0) == 0 ? fmt::format("Graphics driver: {} / {} (a large one, this can take "
                                                            "over a minute)", a, b)
                                              : fmt::format("Graphics driver: {} / {}", a, b);
    } else if (line.rfind("Preparing ", 0) == 0 && line.find("shaders in the graphics driver") != std::string::npos) {
        st.frac = std::max(st.frac, 0.75f);
        st.wait_start = std::chrono::steady_clock::now();
        st.line = "Graphics driver: still working";
    } else if (std::sscanf(line.c_str(), "The graphics driver is still compiling (%lf s", &secs) == 1) {
        st.frac = std::max(st.frac, 0.75f + 0.23f * float(std::min(1.0, secs / 420.0)));
        st.line = "Graphics driver: still working";
    } else if (line.rfind("Compiling ", 0) == 0) {
        st.line = "Shaders: checking the shader pack";
    }
}
} // namespace

static void PrepareDriver(const fs::path& game_dir, int test) {
    if ((!UnderWine() && !test) || std::getenv("MUA3_NO_FIRST_START_PREP") || std::getenv("MUA3_NO_DRIVER_WARM"))
        return;
    std::error_code ec;
    const fs::path cache = "shader_cache";
    if (!fs::exists(cache / fmt::format("pack_v{}.bin", kTranslatorVersion), ec)) {
        LOG_INFO("Shader", "first start: no shader pack, no driver step (the game compiles shaders as it goes)");
        return;
    }
    // this driver's key, from the first adapter (DXVK: the GPU), without a device
    std::string version;
    {
        ComPtr<IDXGIFactory1> factory;
        ComPtr<IDXGIAdapter1> adapter;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->EnumAdapters1(0, &adapter)))
            version = AdapterDriverVersion(adapter.Get());
    }
    if (version.empty()) {
        LOG_WARN("Shader", "first start: graphics driver not identified, no driver step");
        return;
    }
    if (ReadWarmed(cache / "driver_warmed.bin", version, nullptr, nullptr)) {
        LOG_INFO("Shader", "first start: graphics driver {} already prepared", version);
        return;
    }
    LOG_INFO("Shader", "first start under Wine: the graphics driver ({}) has not had this install's shaders; running "
             "the setup's shader step first", version);
    // the child: hidden, its stdout through a pipe
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        LOG_WARN("Shader", "first start: no pipe ({}), no driver step", GetLastError());
        return;
    }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    wchar_t self[MAX_PATH]{};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(self) + L"\" --build-shaders \"" + game_dir.wstring() + L"\"";
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    // (stderr: the child's log lines, which its build_shaders.log has; stdout has its progress lines)
    const HANDLE nul = CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0,
                                   nullptr);
    si.hStdOutput = wr;
    si.hStdError = nul != INVALID_HANDLE_VALUE ? nul : wr;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    const BOOL started = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr,
                                        &si, &pi);
    CloseHandle(wr);
    if (nul != INVALID_HANDLE_VALUE)
        CloseHandle(nul);
    if (!started) {
        LOG_WARN("Shader", "first start: the shader step did not start ({}); booting", GetLastError());
        CloseHandle(rd);
        return;
    }
    PrepState st;
    g_prep = &st;
    std::atomic<bool> reader_done{false};
    std::thread reader([&] {
        std::string buf;
        char chunk[4096];
        DWORD got = 0;
        while (ReadFile(rd, chunk, sizeof(chunk), &got, nullptr) && got) {
            buf.append(chunk, got);
            for (size_t nl; (nl = buf.find('\n')) != std::string::npos;) {
                std::string line = buf.substr(0, nl);
                buf.erase(0, nl + 1);
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                if (line.empty())
                    continue;
                LOG_INFO("Shader", "first start: {}", line);
                PrepLine(st, line);
            }
        }
        reader_done = true;
    });
    // the window
    WNDCLASSA wc{};
    wc.lpfnWndProc = PrepWndProc;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "MUA3DriverPrep";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassA(&wc);
    const int ww = 760, wh = 300;
    g_prep_wnd = CreateWindowExA(0, wc.lpszClassName, "Marvel Ultimate Alliance 3: preparing shaders",
                                 WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | (test ? 0 : WS_VISIBLE),
                                 (GetSystemMetrics(SM_CXSCREEN) - ww) / 2, (GetSystemMetrics(SM_CYSCREEN) - wh) / 2, ww,
                                 wh, nullptr, nullptr, wc.hInstance, nullptr);
    if (g_prep_wnd) {
        SetTimer(g_prep_wnd, 1, 250, nullptr);
        if (test)
            ShowWindow(g_prep_wnd, SW_SHOWNOACTIVATE);
        else
            SetForegroundWindow(g_prep_wnd);
    } else {
        LOG_WARN("Shader", "first start: no progress window ({}); preparing anyway", GetLastError());
    }
    const auto t0 = std::chrono::steady_clock::now();
    const char* outcome = "done";
    for (;;) {
        const DWORD r = MsgWaitForMultipleObjects(1, &pi.hProcess, FALSE, 250, QS_ALLINPUT);
        if (r == WAIT_OBJECT_0)
            break;
        for (MSG msg; PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE);) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        if (g_prep_closed) {
            outcome = "skipped (window closed)";
            TerminateProcess(pi.hProcess, 1);
            break;
        }
        if (std::chrono::steady_clock::now() - t0 > std::chrono::minutes(40)) {
            outcome = "stopped after 40 minutes";
            TerminateProcess(pi.hProcess, 1);
            break;
        }
    }
    WaitForSingleObject(pi.hProcess, 10000);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    // (a compile server the child left running could hold the pipe open: the read is cancelled after 5 s)
    for (int i = 0; i < 50 && !reader_done; i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (!reader_done)
        CancelSynchronousIo(reader.native_handle());
    reader.join();
    CloseHandle(rd);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    if (g_prep_wnd)
        DestroyWindow(g_prep_wnd), g_prep_wnd = nullptr;
    UnregisterClassA(wc.lpszClassName, wc.hInstance);
    g_prep = nullptr;
    LOG_INFO("Shader", "first start: shader step {} in {:.0f} s (exit code {}){}", outcome,
             std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), code,
             std::strcmp(outcome, "done") == 0 && code != 0 ? "; booting anyway" : "");
}
void PrepareDriverOnFirstStart(const fs::path& game_dir) {
    // (MUA3_TEST_FIRST_START_PREP=1: the same on Windows, to test the window and the child, its window shown without
    // taking the focus; =2 also ends the process afterwards, whatever it did, instead of booting)
    const int test = [] {
        const char* e = std::getenv("MUA3_TEST_FIRST_START_PREP");
        return e && (*e == '1' || *e == '2') ? *e - '0' : 0;
    }();
    PrepareDriver(game_dir, test);
    if (test == 2) {
        LOG_INFO("Shader", "first start: test run (MUA3_TEST_FIRST_START_PREP=2), not booting");
        std::exit(0); // (flushes the log)
    }
}

// Wine: driver_warmed.bin's Mesa cache size kept current (the cache grows as the game plays and the driver finishes
// compiling), so a later clear is told apart from a cache that was never large.
void ShaderCache::RefreshDriverWarmed() {
    if (!UnderWine())
        return;
    const std::string version = DriverVersion(dev_);
    u64 saved = ~0ull;
    const auto warmed = LoadWarmed(version, &saved);
    const u64 now = MesaCacheBytes();
    if (version.empty() || warmed.empty() || now == ~0ull || (saved != ~0ull && now <= saved + saved / 4))
        return;
    SaveWarmed(version, warmed);
}

void SaveDriverVersion(ID3D11Device* dev) {
    const std::string v = DriverVersion(dev);
    if (!v.empty())
        common::WriteFile(fs::path("shader_cache") / "driver.txt", std::span((const u8*)v.data(), v.size()));
}

// Program type in a DXBC blob's SHEX/SHDR version token: 0 pixel, 1 vertex, 5 compute (~0u: not found).
static u32 DxbcProgramType(const u8* blob, u32 size) {
    if (size < 32 || std::memcmp(blob, "DXBC", 4))
        return ~0u;
    u32 n;
    std::memcpy(&n, blob + 28, 4);
    for (u32 c = 0; c < n && 32 + c * 4 + 4 <= size; c++) {
        u32 off;
        std::memcpy(&off, blob + 32 + c * 4, 4);
        if (off + 12 > size)
            break;
        if (!std::memcmp(blob + off, "SHEX", 4) || !std::memcmp(blob + off, "SHDR", 4)) {
            u32 version;
            std::memcpy(&version, blob + off + 8, 4);
            return version >> 16;
        }
    }
    return ~0u;
}

void ShaderCache::StartDriverRewarm() {
    if (!pack_ || std::getenv("MUA3_NO_DRIVER_WARM"))
        return;
    const std::string version = DriverVersion(dev_);
    if (version.empty())
        return;
    // The pack's vertex / pixel bytecode the driver has not been handed yet (driver_warmed.bin: all of it after a
    // driver change; after an update or a translator version, only the new bytecode), in pack order (append-only: the
    // same order every launch). Each blob once (programs with the same bytecode share it).
    auto warmed = LoadWarmed(version);
    std::vector<WarmBlob> blobs;
    std::unordered_set<size_t> seen;
    for (const auto& [hash, e] : pack_dxbc_) {
        if (!seen.insert(e.offset).second)
            continue;
        const u32 type = DxbcProgramType(pack_ + e.offset, e.size);
        if (type != 0 && type != 1)
            continue;
        std::vector<u8> b(pack_ + e.offset, pack_ + e.offset + e.size); // (as the driver gets it, see WarmDriverCache)
        ForDriver(b);
        const u64 h = Hash64(b.data(), b.size());
        if (!warmed.count(h))
            blobs.push_back({e.offset, e.size, h});
    }
    if (blobs.empty()) {
        RefreshDriverWarmed();
        return;
    }
    // An install from before driver_warmed.bin whose driver.txt names this driver: what its pack holds was handed over
    // then (the setup step, or a finished re-warm): recorded as such, not handed over again.
    std::error_code ec;
    const auto saved = common::ReadFile(cache_dir_ / "driver.txt");
    if (warmed.empty() && !fs::exists(cache_dir_ / "driver_warmed.bin", ec) &&
        std::string(saved.begin(), saved.end()) == version) {
        for (const WarmBlob& b : blobs)
            warmed.insert(b.hash);
        SaveWarmed(version, warmed);
        LOG_INFO("Shader", "graphics driver {}: {} shaders recorded as prepared (driver.txt)", version, blobs.size());
        return;
    }
    // Intel's Windows driver holds the device while it compiles, minutes for some shaders, and can crash on them: the
    // game stood still behind this hand-over. There each shader is compiled when it is first drawn instead.
    if (version.rfind("8086 ", 0) == 0 && !UnderWine()) {
        LOG_INFO("Shader", "graphics driver {}: Intel, {} shaders left until they are drawn", version, blobs.size());
        return;
    }
    std::sort(blobs.begin(), blobs.end(), [](const WarmBlob& a, const WarmBlob& b) { return a.offset < b.offset; });
    LOG_INFO("Shader", "graphics driver {}: handing it {} shaders it has not had ({} it has), until the first level "
             "loads", version, blobs.size(), warmed.size());
    rewarm_ = std::thread([this, blobs = std::move(blobs), version, warmed = std::move(warmed)]() mutable {
        DriverRewarm(std::move(blobs), version, std::move(warmed));
    });
}

void ShaderCache::DriverRewarm(std::vector<WarmBlob> blobs, std::string version, std::unordered_set<u64> warmed) {
    SetThreadDescription(GetCurrentThread(), L"ShaderDriverRewarm");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    // A level loading: its first frames create a hundred or more driver objects (the title about 40).
    constexpr u32 kLevelLoad = 100;
    // Recorded as handed over only some 50 shaders behind: the driver compiles on its own threads, and a launch that
    // stops meanwhile would otherwise mark compiles it never finished.
    size_t recorded = 0;
    auto record = [&](size_t upto) {
        for (; recorded < upto; recorded++)
            warmed.insert(blobs[recorded].hash);
        SaveWarmed(version, warmed);
    };
    size_t i = 0;
    for (; i < blobs.size(); i++) {
        if (rewarm_stop_ || realized >= kLevelLoad || shader::GameLoading()) {
            record(i > 50 ? i - 50 : 0);
            LOG_INFO("Shader", "driver shader re-warm paused at {} of {} (a movie or level is loading); next launch "
                     "goes on", i, blobs.size());
            return;
        }
        std::vector<u8> code(pack_ + blobs[i].offset, pack_ + blobs[i].offset + blobs[i].size);
        ForDriver(code);
        const u8* b = code.data();
        const u32 n = u32(code.size());
        std::shared_lock dl(device_mutex_);
        const bool vertex = DxbcProgramType(b, n) == 1;
        const common::DriverShaderNote note(vertex ? "vs bytecode" : "ps bytecode", blobs[i].hash, n);
        if (vertex) {
            ComPtr<ID3D11VertexShader> o;
            dev_->CreateVertexShader(b, n, nullptr, &o);
        } else {
            ComPtr<ID3D11PixelShader> o;
            dev_->CreatePixelShader(b, n, nullptr, &o);
        }
        dl.unlock();
        if (i % 50 == 49 && i >= 99)
            record(i - 49);
        // ~10 a second: the driver compiles each on its own threads (~0.1 s of CPU cold), about one CPU's worth
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    // all handed over: give the driver's threads time to finish before recording the rest
    for (int s = 0; s < 60 && !rewarm_stop_ && !shader::GameLoading(); s++)
        std::this_thread::sleep_for(std::chrono::seconds(1));
    if (rewarm_stop_ || shader::GameLoading()) {
        record(blobs.size() > 50 ? blobs.size() - 50 : 0);
        return;
    }
    record(blobs.size());
    common::WriteFile(cache_dir_ / "driver.txt", std::span((const u8*)version.data(), version.size()));
    LOG_INFO("Shader", "driver shader re-warm done: {} shaders", blobs.size());
}

// Programs the game set up since the last frame (most at boot): each is looked up, so a program that is in neither
// the pack nor the game's files (some are built at runtime) compiles now instead of at its first draw.
void ShaderCache::Anticipate() {
    constexpr size_t kPerFrame = 64; // programs looked up per frame (each a GPU memory read of its code)
    for (const u64 va : shader::TakeAnticipated())
        if (!on_demand_) // (on demand: compiled when a draw asks, not when the game sets them up)
            anticipate_pending_.push_back(va), anticipate_taken_++;
    if (frame % 600 == 0 && anticipate_taken_ != anticipate_logged_) {
        anticipate_logged_ = anticipate_taken_;
        LOG_INFO("Shader", "programs set up by the game: {}, looked up {}, {} of them new (compiled ahead), {} to go",
                 anticipate_taken_, anticipate_lookups_, anticipate_new_, anticipate_pending_.size());
    }
    static thread_local std::vector<u8> buf;
    for (size_t n = 0; n < kPerFrame && !anticipate_pending_.empty(); n++) {
        const u64 va = anticipate_pending_.front();
        anticipate_pending_.pop_front();
        // The header and first instructions first: the same program set up again (same code at the same address)
        // is skipped without reading all of it.
        u8 head[0x60];
        if (G().ReadGpuPartial(va, head, sizeof(head)) < sizeof(head))
            continue;
        u32 w0;
        std::memcpy(&w0, head, 4);
        // graphics programs only (SPH as the harvest checks it); compute programs have no header
        const u32 type = w0 & 0x1F, version = (w0 >> 5) & 0x1F, stype = (w0 >> 10) & 0xF, sass = (w0 >> 17) & 0xF;
        if (!((type == 1 && stype == 1) || (type == 2 && stype == 5)) || version != 3 || sass != 3)
            continue;
        const u64 head_hash = Hash64(head, sizeof(head));
        if (auto [it, fresh] = anticipate_seen_.try_emplace(va, head_hash); !fresh) {
            if (it->second == head_hash)
                continue;
            it->second = head_hash;
        }
        buf.assign(0x10000, 0);
        const size_t got = G().ReadGpuPartial(va, buf.data(), buf.size());
        if (got < 0x60)
            continue;
        if (staged_) { // by stage: a program the prewarm knows waits for its stage (or first use); new ones compile
            const shader::Stage st = type == 1 ? shader::Stage::Vertex : shader::Stage::Fragment;
            const u64 h = Hash64(buf.data(), shader::ProgramSize(buf.data(), got)) ^ (u64(st) << 60);
            if (known_files_.count(h) && !prepared_.count(h)) {
                anticipate_lookups_++;
                continue;
            }
        }
        const u32 before = new_programs;
        anticipating_ = true;
        Get(type == 1 ? shader::Stage::Vertex : shader::Stage::Fragment, buf.data(), got);
        anticipating_ = false;
        anticipate_lookups_++;
        anticipate_new_ += new_programs != before;
        new_programs = before; // (that count is programs first seen by a draw)
    }
}

HostShader* ShaderCache::Get(shader::Stage stage, const u8* code, size_t size, const shader::TranslateOptions* opt) {
    size = shader::ProgramSize(code, size);
    u64 hash = Hash64(code, size) ^ (u64(stage) << 60);
    if (opt && stage == shader::Stage::Compute) { // the launch shape is compiled into compute shaders
        const u32 shape[4] = {opt->block[0], opt->block[1], opt->block[2], opt->shared_bytes};
        hash ^= Hash64(shape, sizeof(shape)) * 0x9E3779B97F4A7C15ull;
    }
    // first use this launch and never listed: the next Prewarm starts with it (programs the game only set up don't
    // count: it sets up all of them at boot)
    if (!anticipating_ && ordered_.insert(hash).second)
        AppendLine(dump_dir_ / "order.txt", fmt::format("{:016x}\n", hash));
    if (!anticipating_ && !setup_ && session_seen_.insert(hash).second) // (this launch's first uses: the next prewarm)
        AppendLine(dump_dir_ / "session.txt", fmt::format("{:016x}\n", hash));
    if (!anticipating_ && !setup_)
        NoteStageUse(hash);
    auto it = shaders_.find(hash);
    if (it != shaders_.end()) {
        HostShader* found = it->second.get();
        // A program built with one constant buffer 1 (BRX jump table), looked up again with a different one: its
        // translation would use a stale table (logged once; tables have been per-program constants so far).
        if (opt && opt->cbuf1 && stage != shader::Stage::Compute && !found->cbuf1.empty() &&
            (found->cbuf1.size() != opt->cbuf1_size ||
             std::memcmp(found->cbuf1.data(), opt->cbuf1, found->cbuf1.size()) != 0)) {
            // Constant buffer 1 holds the program's other constants too: only a different jump table matters. Both
            // translated (milliseconds; once per program address and launch, the renderer caches the result): the
            // same code, the shader is right as it is; other code (#22/#28: a BRX switch that matches none of its
            // baked entries skips its code), a second version built with this table, kept like any program.
            shader::TranslateOptions o_old = found->opt, o_new = found->opt;
            o_old.cbuf1 = found->cbuf1.data(), o_old.cbuf1_size = u32(found->cbuf1.size());
            o_new.cbuf1 = opt->cbuf1, o_new.cbuf1_size = opt->cbuf1_size;
            const auto t_old = shader::Translate(stage, code, size, o_old), t_new = shader::Translate(stage, code, size, o_new);
            const bool table_differs = t_new.ok && t_old.hlsl != t_new.hlsl;
            if (!found->c1_differs) {
                found->c1_differs = true;
                LOG_WARN("Shader", "{} {:016x}: constant buffer 1 differs from the one it was built with: {}", StageTag(stage),
                         hash, table_differs ? "a different BRX jump table, built a second version with it"
                                             : "the same BRX jump table (other constants), shader kept");
            }
            if (table_differs) {
                const u64 alt = hash ^ (Hash64(opt->cbuf1, opt->cbuf1_size) * 0x9E3779B97F4A7C15ull) ^ 0x4231544142ull;
                if (auto a = shaders_.find(alt); a != shaders_.end())
                    return a->second.get();
                return Queue(stage, alt, code, size, opt, false, true);
            }
        }
        if (found->needs_c1 && !anticipating_ && opt && opt->cbuf1 && found->state == HostShader::Failed) {
            // a BRX program built without its jump table, and a draw brings constant buffer 1: build it again
            HostShader& s = *found;
            s.needs_c1 = false;
            s.cbuf1.assign(opt->cbuf1, opt->cbuf1 + opt->cbuf1_size);
            s.opt.cbuf1 = s.cbuf1.data();
            s.opt.cbuf1_size = u32(s.cbuf1.size());
            s.info = {};
            s.translated = false;
            s.direct_tried = false;
            s.claimed = false;
            s.slow = false;
            s.prewarm = false;
            s.seq = 0;
            s.persist = true; // (its options, with constant buffer 1, for the next launch's prewarm)
            {
                std::lock_guard lk(ready_mutex_);
                s.state = HostShader::Pending;
            }
            pending++;
            {
                std::lock_guard lk(mutex_);
                queue_.push_front(&s);
            }
            cv_.notify_all();
            return found;
        }
        if (found->quiet && !anticipating_) { // a draw asks for a program only set up so far: failures matter now
            std::lock_guard lk(ready_mutex_);
            found->quiet = false;
            if (found->state == HostShader::Failed)
                LOG_ERROR("Shader", "{} {:016x} failed: {}", StageTag(found->stage), found->hash, found->quiet_error);
        }
        if (found->prewarm && found->state == HostShader::Pending) { // still waiting in the prewarm backlog
            found->prewarm = false;
            std::lock_guard lk(mutex_);
            found->seq = 0; // (read by the workers under mutex_)
            // already translated and handed to the slow (loop shader) queue, or still in the normal one
            (found->translated && found->info.uses_loop ? slow_queue_ : queue_).push_front(found);
            cv_.notify_all();
        }
        return found;
    }
    if (HasFailed(hash) && FailureApplies(stage, hash)) { // failed in an earlier run (or the setup's shader step): not compiled and logged again
        auto s = std::make_unique<HostShader>();
        s->stage = stage;
        s->hash = hash;
        s->state = HostShader::Failed;
        s->quiet = anticipating_;
        s->quiet_error = "failed in an earlier run";
        if (!anticipating_)
            LOG_WARN("Shader", "{} {:016x} failed in an earlier run: its draws are skipped", StageTag(stage), hash);
        auto* raw = s.get();
        shaders_[hash] = std::move(s);
        return raw;
    }
    new_programs++;
    // A draw waits for this one: not prepared by the setup or an earlier run (one line per program and install; a
    // candidate for used_programs.inc)
    if (!setup_ && !anticipating_ && stage != shader::Stage::Compute && !HasBytecodeFor(hash, stage))
        LOG_INFO("Shader", "{} {:016x}: not prepared ahead, compiled at its first use", StageTag(stage), hash);
    HostShader* s = Queue(stage, hash, code, size, opt, false, true); // (the worker writes it to the dump and pack)
    return s;
}

HostShader* ShaderCache::Queue(shader::Stage stage, u64 hash, const u8* code, size_t size,
                               const shader::TranslateOptions* opt, bool prewarm, bool persist) {
    auto s = std::make_unique<HostShader>();
    s->prewarm = prewarm;
    s->seq = prewarm ? ++queued_ : 0;
    s->persist = persist;
    s->quiet = anticipating_ && !prewarm;
    s->stage = stage;
    s->hash = hash;
    s->resident = queue_resident_;
    s->code.assign(code, code + size);
    if (opt) {
        s->opt = *opt;
        if (opt->cbuf1 && (stage == shader::Stage::Compute || shader::UsesBrx(code, size)))
            s->cbuf1.assign(opt->cbuf1, opt->cbuf1 + opt->cbuf1_size);
        s->opt.cbuf1 = s->cbuf1.empty() ? nullptr : s->cbuf1.data();
        s->opt.cbuf1_size = u32(s->cbuf1.size());
    }
    auto* raw = s.get();
    shaders_[hash] = std::move(s);
    pending++;
    {
        std::lock_guard lk(mutex_);
        if (prewarm)
            queue_.push_back(raw);
        else
            queue_.push_front(raw); // the game is waiting for this one
    }
    cv_.notify_all(); // all: urgent-only workers skip backlog items
    return raw;
}

namespace {

bool IsIdent(char c) { return std::isalnum(u8(c)) || c == '_'; }

// Per-object motion vectors (VariantKey::velocity), added to a translated vertex or pixel shader's HLSL. Returns false
// (src then partly edited: the caller keeps its copy) when the program cannot take them.
//  Vertex: Run's body again as RunPrev, with the game's constant buffers 3..12 read from last frame's bytes (raw views
//   pcb<i> at t48+i; 0-2 are the driver's, the program's constants and the texture handles, the same both frames).
//   RunPrev runs first and keeps only its position; every static is reset and Run runs as before. The position goes
//   out as VELPREV in ATTR29's register: SV_Position and 30 ATTRs fill 31 of the 32 output registers, and the pixel
//   shader's front-face input takes the 32nd input, so there is no register to add (no MUA3 program writes ATTR29).
//  Pixel: VELPREV in, SV_Target7 = (last frame's pixel) - (this pixel without the jitter), in host pixels, y down.
bool AddMotionVectors(std::string& src, shader::Stage stage) {
    if (stage == shader::Stage::Vertex) {
        const size_t run = src.find("void Run() {\n");
        const size_t vsin = run == std::string::npos ? run : src.find("}\nstruct VSIn {", run);
        const size_t statics = src.find("static bool return_flag = false;");
        if (vsin == std::string::npos || statics == std::string::npos || statics > run ||
            src.find("o_attr29.") != std::string::npos)
            return false;
        const std::string_view body(src.data() + run + 13, vsin - (run + 13));
        // last frame's constant buffers: c<i>[row].<comp> -> pcb<i>.Load(byte), CbufLoad<i>( -> PCbufLoad<i>(
        std::string prev;
        prev.reserve(body.size() + body.size() / 8);
        u32 used = 0, used_dyn = 0;
        for (size_t i = 0; i < body.size();) {
            const bool word = i == 0 || !IsIdent(body[i - 1]);
            if (word && body[i] == 'c' && i + 1 < body.size() && std::isdigit(u8(body[i + 1]))) {
                size_t j = i + 1;
                u32 slot = 0;
                while (j < body.size() && std::isdigit(u8(body[j])) && slot < 100)
                    slot = slot * 10 + u32(body[j++] - '0');
                if (slot >= 3 && slot <= 12 && j + 1 < body.size() && body[j] == '[' && std::isdigit(u8(body[j + 1]))) {
                    size_t k = j + 1;
                    u32 row = 0;
                    while (k < body.size() && std::isdigit(u8(body[k])))
                        row = row * 10 + u32(body[k++] - '0');
                    const char* comps = "xyzw";
                    const char* c = k + 2 < body.size() && body[k] == ']' && body[k + 1] == '.' && body[k + 2]
                                        ? std::strchr(comps, body[k + 2]) : nullptr;
                    if (c && (k + 3 >= body.size() || !IsIdent(body[k + 3]))) {
                        prev += fmt::format("pcb{}.Load({}u)", slot, row * 16 + u32(c - comps) * 4);
                        used |= 1u << slot;
                        i = k + 3;
                        continue;
                    }
                }
            }
            if (word && body.compare(i, 8, "CbufLoad") == 0) {
                size_t j = i + 8;
                u32 slot = 0;
                while (j < body.size() && std::isdigit(u8(body[j])) && slot < 100)
                    slot = slot * 10 + u32(body[j++] - '0');
                if (slot >= 3 && slot <= 12 && j < body.size() && body[j] == '(') {
                    prev += fmt::format("PCbufLoad{}(", slot);
                    used_dyn |= 1u << slot;
                    i = j + 1;
                    continue;
                }
            }
            prev += body[i++];
        }
        // statics with an initializer go back to it between the two runs (inputs such as vin<i> and vertex_id have none)
        std::string reset;
        for (size_t at = statics; at < run;) {
            size_t eol = src.find('\n', at);
            if (eol == std::string::npos || eol > run)
                eol = run;
            std::string_view line(src.data() + at, eol - at);
            at = eol + 1;
            if (line.rfind("static ", 0) != 0)
                continue;
            line.remove_prefix(7);
            const size_t semi = line.find(';'), sp = line.find(' ');
            if (semi == std::string_view::npos || sp == std::string_view::npos || sp > semi)
                continue;
            std::string_view decls = line.substr(sp + 1, semi - sp - 1);
            int depth = 0;
            size_t from = 0;
            for (size_t q = 0; q <= decls.size(); q++) {
                const char ch = q < decls.size() ? decls[q] : ',';
                depth += ch == '(' ? 1 : ch == ')' ? -1 : 0;
                if (ch != ',' || depth)
                    continue;
                std::string_view d = decls.substr(from, q - from);
                from = q + 1;
                while (!d.empty() && d.front() == ' ')
                    d.remove_prefix(1);
                const size_t eq = d.find(" = ");
                if (eq != std::string_view::npos && d.substr(0, eq).find('[') == std::string_view::npos)
                    reset += fmt::format("    {} = {};\n", d.substr(0, eq), d.substr(eq + 3));
            }
        }
        const std::string out_decl = "    float4 a29 : ATTR29;\n};\n";
        const std::string main_run = "    Run();\n    VSOut o;\n    o.pos = o_pos;\n";
        const std::string out_copy = "    o.a29 = o_attr29;\n";
        const size_t vsout = src.find("struct VSOut {\n");
        const size_t od = vsout == std::string::npos ? vsout : src.find(out_decl, vsout);
        const size_t mr = src.find(main_run, vsin), oc = src.find(out_copy, vsin);
        if (od == std::string::npos || mr == std::string::npos || oc == std::string::npos || od > run)
            return false;
        // (back to front, so the earlier offsets stay valid)
        src.replace(oc, out_copy.size(), "    o.a29 = vel_prev;\n");
        src.replace(mr, main_run.size(),
                    "    RunPrev();\n    float4 vel_prev = o_pos; // last frame's position (only y flipped like o.pos)\n"
                    "    vel_prev.y *= drv_viewport.x;\n    ResetStatics();\n" + main_run);
        src.insert(vsin + 2, "void RunPrev() {\n" + prev + "}\nvoid ResetStatics() {\n" + reset + "}\n");
        src.replace(od, out_decl.size(), "    float4 a29 : VELPREV;\n};\n");
        std::string views = "// last frame's constant buffers (motion vectors)\n";
        for (u32 i = 3; i <= 12; i++) {
            if (!((used | used_dyn) >> i & 1))
                continue;
            views += fmt::format("ByteAddressBuffer pcb{0} : register(t{1});\n", i, 48 + i);
            if (used_dyn >> i & 1)
                views += fmt::format("uint PCbufLoad{0}(uint a) {{ return pcb{0}.Load(a & 0xFFFCu); }}\n", i);
        }
        src.insert(vsout, views);
        return true;
    }
    if (stage != shader::Stage::Fragment || src.find("SV_Target7") != std::string::npos ||
        src.find("in_attr29") != std::string::npos)
        return false;
    const size_t psin = src.find("struct PSIn {\n");
    const size_t a29 = psin == std::string::npos ? psin : src.find(" a29 : ATTR29;\n", psin);
    const size_t psout = src.find("struct PSOut {\n");
    const size_t mainp = src.find("PSOut main(PSIn i) {\n");
    const size_t out = mainp == std::string::npos ? mainp : src.find("    PSOut o;\n", mainp);
    if (a29 == std::string::npos || psout == std::string::npos || out == std::string::npos || a29 > psout)
        return false;
    const size_t line = src.rfind('\n', a29) + 1;
    src.replace(out, 13,
                "    // motion: where this pixel was last frame minus where it is without the jitter (host pixels, y down)\n"
                "    float4 vel_vp = float4(asfloat(vel_params.Load(0u)), asfloat(vel_params.Load(4u)),"
                " asfloat(vel_params.Load(8u)), asfloat(vel_params.Load(12u)));\n"
                "    float2 vel_jit = float2(asfloat(vel_params.Load(16u)), asfloat(vel_params.Load(20u)));\n"
                "    float4 vel_out = float4(65504.0f, 65504.0f, 0.0f, 1.0f); // (behind the camera last frame: none)\n"
                "    if (i.a29.w > 0.0f) {\n"
                "        float2 vel_ndc = i.a29.xy / i.a29.w;\n"
                "        float2 vel_was = (vel_vp.xy - vel_jit) + float2(vel_ndc.x * 0.5f + 0.5f, 0.5f - vel_ndc.y * 0.5f) * vel_vp.zw;\n"
                "        vel_out.xy = vel_was - (i.pos.xy - vel_jit);\n"
                "    }\n"
                "    PSOut o;\n    o.c7 = vel_out;\n");
    src.insert(psout + 15, "    float4 c7 : SV_Target7;\n");
    src.replace(line, a29 + 15 - line, "    float4 a29 : VELPREV;\n");
    src.insert(psin, "ByteAddressBuffer vel_params : register(t47); // motion vectors: viewport and jitter\n");
    return true;
}

} // namespace

// A variant's hash (its cache key): its base's, mixed with the variant fields (as GetVariant normalises them)
u64 ShaderCache::VariantHash(u64 base, const VariantKey& v) {
    // (hashed without the velocity field, so every variant keyed before it existed keeps its hash)
    u64 vh = Hash64(&v, offsetof(VariantKey, velocity));
    if (v.velocity)
        vh = ~vh ^ 0x56454C4F43495459ull;
    if (v.gmem_windows) // (likewise outside the first hash: variants keyed before it keep theirs)
        vh = (vh ^ (0x474D454D00000000ull | v.gmem_windows)) * 0xBF58476D1CE4E5B9ull;
    return base ^ (vh * 0x9E3779B97F4A7C15ull);
}

HostShader* ShaderCache::GetVariant(HostShader* base, const VariantKey& key_in) {
    if (!base || base->state != HostShader::Ready)
        return base;
    VariantKey v = key_in;
    // A pixel shader already writing RT7 has no room for the motion output.
    if (v.velocity && base->stage == shader::Stage::Fragment && (base->info.rt_mask & 0x80))
        v.velocity = 0;
    if (base->stage != shader::Stage::Compute || v.gmem_windows >= shader::kGmemWindows)
        v.gmem_windows = 0;
    if (!(v.attr_uint | v.attr_sint | v.attr_snorm10 | v.tex_uint | v.tex_sint | v.velocity | v.gmem_windows)) {
        if (base->stage == shader::Stage::Compute && !base->created.load(std::memory_order_acquire))
            Realize(base); // (a kernel whose driver object waited for a dispatch of the base itself: Compile)
        return base;
    }
    const u64 key = VariantHash(base->hash, v);
    auto it = shaders_.find(key);
    if (it != shaders_.end()) {
        HostShader* found = it->second.get();
        if (!replaying_ && found->prewarm && found->state == HostShader::Pending) { // a draw needs it now
            found->prewarm = false;
            std::lock_guard lk(mutex_);
            found->seq = 0; // (read by the workers under mutex_)
            queue_.push_front(found);
            cv_.notify_all();
        }
        return found;
    }
    auto s = std::make_unique<HostShader>();
    s->stage = base->stage;
    s->hash = key;
    s->is_variant = true;
    s->prewarm = replaying_; // replayed from variants.txt: part of the backlog until a draw asks for it
    s->seq = replaying_ ? ++queued_ : 0;
    s->base = base;
    s->key = {v.attr_uint, v.attr_sint, v.attr_scaled, v.attr_snorm10, v.tex_uint, v.tex_sint, v.velocity, v.gmem_windows};
    // newly seen (not replayed from the manifest): remember it for the next prewarm and the setup's driver warm-up.
    // Window-count variants too (variants.txt's 8th field): their direct build takes milliseconds, but the driver's
    // first-dispatch compile of one took a Steam Deck 97 s on ST110.
    s->record = !replaying_;
    new_variants += !replaying_;
    auto* raw = s.get();
    shaders_[key] = std::move(s);
    pending++;
    {
        std::lock_guard lk(mutex_);
        if (replaying_)
            queue_.push_back(raw);
        else
            queue_.push_front(raw);
    }
    cv_.notify_all(); // all: urgent-only workers skip backlog items
    return raw;
}

void ShaderCache::BuildVariantSource(HostShader& s) {
    HostShader* base = s.base;
    VariantKey v;
    v.attr_uint = s.key[0], v.attr_sint = s.key[1], v.attr_scaled = s.key[2], v.attr_snorm10 = s.key[3];
    v.tex_uint = s.key[4], v.tex_sint = s.key[5], v.velocity = s.key[6], v.gmem_windows = s.key[7];
    LOG_INFO("Shader", "variant {:016x} of {:016x} (tex uint {:#x} sint {:#x}{}{})", s.hash, base->hash, v.tex_uint, v.tex_sint,
             v.velocity ? ", motion vectors" : "", v.gmem_windows ? fmt::format(", {} gmem windows", v.gmem_windows) : "");
    if (s.record) {
        // Only lines the file does not have: On demand (Wine, small PCs) replays no variants, so every session saw them
        // as new and appended them again (a Steam Deck's 40 narrowed lines twice after one more session).
        static std::mutex m;
        static std::unordered_map<std::string, std::unordered_set<std::string>> have; // file -> its lines
        const fs::path file = dump_dir_ / (v.velocity ? "variants_vel.txt" : "variants.txt");
        const std::string line = fmt::format("{:016x} {:x} {:x} {:x} {:x} {:x} {:x}{}", base->hash, v.attr_uint,
                                             v.attr_sint, v.attr_scaled, v.attr_snorm10, v.tex_uint, v.tex_sint,
                                             v.gmem_windows ? fmt::format(" {:x}", v.gmem_windows) : std::string());
        bool add;
        {
            std::lock_guard lock(m);
            auto [it, fresh] = have.try_emplace(file.string());
            if (fresh) {
                std::ifstream in(file);
                for (std::string l; std::getline(in, l);)
                    it->second.insert(l);
            }
            add = it->second.insert(line).second;
        }
        if (add)
            AppendLine(file, line + "\n");
    }
    // Debug overrides of the base shader apply to its variants too.
    const fs::path override_path = fs::path("shader_override") /
        fmt::format("{:016x}.{}.hlsl", base->hash, base->stage == shader::Stage::Vertex ? "vs" : "ps");
    const bool overridden = overrides_ && fs::exists(override_path);
    {
        std::lock_guard lk(hlsl_mutex_);
        // Its bytecode is cached: Compile loads that, so only the base's resource layout is needed (re-translating
        // a base that was itself loaded from the cache costs tens of milliseconds the draw would wait for).
        // Not for compute: the direct backend compiles the HLSL below and never loads cached bytecode, so a compute
        // variant with a leftover cache entry was built from its base's float4 declarations (FLOAT views over UINT
        // texel buffers, #8).
        const bool loads_cache = s.stage != shader::Stage::Compute || ComputeViaFxc(s);
        if (!overridden && loads_cache && HasBytecode(s)) {
            s.info = base->info;
            return;
        }
        EnsureHlsl(*base);
        s.info = base->info;
        // (the base's text, translated again for this variant, is not kept: MBs for the big compute kernels; the next
        // variant translates it again, on its worker)
        if (!std::getenv("MUA3_CAPTURE"))
            std::string().swap(base->info.hlsl);
    }
    std::string& src = s.info.hlsl;
    if (overridden) {
        const auto text = common::ReadFile(override_path);
        src.assign(text.begin(), text.end());
        s.no_cache = true;
    }
    // Integer vertex attributes: integer inputs (the input assembler hands the integers through unchanged).
    const size_t vsin = src.find("struct VSIn {");
    for (u32 i = 0; i < 32 && vsin != std::string::npos; i++) {
        if (!((v.attr_uint | v.attr_sint) & (1u << i)))
            continue;
        const std::string decl = fmt::format("    float4 a{0} : ATTR{0};", i);
        const size_t at = src.find(decl, vsin);
        if (at == std::string::npos)
            continue;
        src.replace(at, decl.size(), fmt::format("    {}4 a{} : ATTR{};", (v.attr_sint >> i) & 1 ? "int" : "uint", i, i));
        if ((v.attr_scaled >> i) & 1) {
            const std::string load = fmt::format("    vin{0} = asuint(input.a{0});", i);
            const size_t l = src.find(load, vsin);
            if (l != std::string::npos)
                src.replace(l, load.size(), fmt::format("    vin{0} = asuint(float4(input.a{0}));", i));
        }
    }
    // Packed signed-normalized 10:10:10:2 attributes: raw bits in, sign extension and scaling here.
    for (u32 i = 0; i < 32 && vsin != std::string::npos; i++) {
        if (!((v.attr_snorm10 >> i) & 1))
            continue;
        const std::string decl = fmt::format("    float4 a{0} : ATTR{0};", i);
        const size_t at = src.find(decl, vsin);
        if (at == std::string::npos)
            continue;
        src.replace(at, decl.size(), fmt::format("    uint4 a{0} : ATTR{0};", i));
        const std::string load = fmt::format("    vin{0} = asuint(input.a{0});", i);
        const size_t l = src.find(load, vsin);
        if (l != std::string::npos)
            src.replace(l, load.size(), fmt::format("    vin{0} = asuint(Snorm1010102(input.a{0}));", i));
    }
    if (v.attr_snorm10 && vsin != std::string::npos)
        src.insert(vsin, "float4 Snorm1010102(uint4 v) {\n"
                         "    const int4 s = int4(v << uint4(22u, 22u, 22u, 30u)) >> int4(22, 22, 22, 30);\n"
                         "    return max(float4(s) / float4(511.0f, 511.0f, 511.0f, 1.0f), -1.0f);\n}\n");
    // Integer textures: typed declarations, and loads reinterpreted so the shader sees the raw integer bits.
    for (u32 t = 0; t < 32; t++) {
        if (!((v.tex_uint | v.tex_sint) & (1u << t)))
            continue;
        const std::string elem = (v.tex_sint >> t) & 1 ? "int4" : "uint4";
        const std::string reg = fmt::format("<float4> tex{} : register(t{});", t, t);
        const size_t d = src.find(reg);
        if (d == std::string::npos)
            continue;
        src.replace(d, reg.size(), fmt::format("<{}> tex{} : register(t{});", elem, t, t));
        const std::string call = fmt::format("tex{}.Load(", t);
        for (size_t at = 0; (at = src.find(call, at)) != std::string::npos;) {
            if (at > 0 && (std::isalnum(u8(src[at - 1])) || src[at - 1] == '_')) {
                at += call.size();
                continue;
            }
            size_t q = at + call.size();
            for (int depth = 1; q < src.size() && depth; q++)
                depth += src[q] == '(' ? 1 : src[q] == ')' ? -1 : 0;
            src.insert(q, ")");
            src.insert(at, "asfloat(");
            at = q + 9;
        }
    }
    // Compute: the global memory helpers over the first gmem_windows windows only (the rest are never bound for this
    // dispatch). Only inside the helpers: the program's own code may hold switches too.
    if (v.gmem_windows) {
        const std::string loop = fmt::format("[unroll] for (uint i = 0u; i < {}u; i++) {{", shader::kGmemWindows);
        const size_t first = src.find("uint GmemWindow(uint lo, uint hi, out uint off) {");
        const size_t atomic = src.find("uint GmemAtomic(uint op, uint lo, uint hi, uint v) {");
        const size_t last = atomic == std::string::npos ? atomic : src.find("\n}\n", atomic);
        const size_t lp = first == std::string::npos ? first : src.find(loop, first);
        if (lp != std::string::npos && last != std::string::npos && lp < last) {
            std::string helpers = src.substr(first, last + 3 - first), out;
            helpers.replace(helpers.find(loop), loop.size(),
                            fmt::format("[unroll] for (uint i = 0u; i < {}u; i++) {{", v.gmem_windows));
            bool skip = false;
            for (size_t at = 0; at < helpers.size();) {
                size_t nl = helpers.find('\n', at);
                nl = nl == std::string::npos ? helpers.size() : nl + 1;
                const std::string_view line(helpers.data() + at, nl - at);
                u32 window = 0;
                if (line.starts_with("    case ") && std::sscanf(std::string(line).c_str(), "    case %uu:", &window) == 1)
                    skip = window >= v.gmem_windows;
                else if (line.starts_with("    default:") || line.starts_with("    }"))
                    skip = false;
                if (!skip)
                    out += line;
                at = nl;
            }
            src.replace(first, last + 3 - first, out);
        } else {
            LOG_WARN("Shader", "variant {:016x}: global memory helpers not found, all windows kept", s.hash);
        }
    }
    if (v.velocity) {
        std::string with = src;
        if (AddMotionVectors(with, s.stage))
            src = std::move(with);
        else // (left the plain shader: s.velocity stays false, the renderer uses camera motion for its draws)
            LOG_INFO("Shader", "variant {:016x}: no motion vectors for this program", s.hash);
    }
}

// Small appends (order.txt, variants.txt) from the GPU thread, written by a background thread.
// stages.txt: which programs each stage has used ("<stage> <hash>"; "-" for boot / title / menus before the first
// stage), all launches merged: a stage's list is what its loading screen prepares.
void ShaderCache::LoadStagePrograms() {
    std::ifstream in(dump_dir_ / "stages.txt");
    size_t n = 0;
    for (std::string stage, hex; in >> stage >> hex;) {
        char* end = nullptr;
        const u64 h = std::strtoull(hex.c_str(), &end, 16);
        if (end && *end == 0 && h) {
            stage_programs_[stage == "-" ? std::string() : stage].insert(h);
            n++;
        }
    }
    if (n)
        LOG_INFO("Shader", "stage program lists: {} stages, {} entries", stage_programs_.size(), n);
}

// GPU thread: a program used (not just set up) under the current stage; new pairs go to stages.txt.
void ShaderCache::NoteStageUse(u64 hash) {
    if (const u32 seq = shader::StageSeq(); seq != stage_seq_) {
        auto [s, name] = shader::CurrentStage();
        stage_seq_ = s;
        stage_ = std::move(name);
    }
    if (stage_programs_[stage_].insert(hash).second)
        AppendLine(dump_dir_ / "stages.txt", fmt::format("{} {:016x}\n", stage_.empty() ? "-" : stage_, hash));
}

void ShaderCache::AppendLine(const fs::path& file, std::string line) {
    struct Appender {
        std::mutex mutex;
        std::condition_variable cv;
        std::deque<std::pair<fs::path, std::string>> lines;
        Appender() {
            std::thread([this] {
                SetThreadDescription(GetCurrentThread(), L"ShaderManifest");
                for (;;) {
                    std::pair<fs::path, std::string> one;
                    {
                        std::unique_lock lk(mutex);
                        cv.wait(lk, [&] { return !lines.empty(); });
                        one = std::move(lines.front());
                        lines.pop_front();
                    }
                    std::ofstream(one.first, std::ios::app) << one.second;
                }
            }).detach();
        }
    };
    static Appender a;
    {
        std::lock_guard lk(a.mutex);
        a.lines.emplace_back(file, std::move(line));
    }
    a.cv.notify_one();
}

bool CompileShaderFile(const char* in_path, const char* out_path, const char* target) {
    g_quiet_loader = true;
    const auto src = common::ReadFile(fs::u8path(in_path));
    ComPtr<ID3DBlob> code, errors;
    const HRESULT hr = D3DCompile(src.data(), src.size(), nullptr, nullptr, nullptr, "main", target,
                                  LoopFxcFlags(), 0, &code, &errors); // (the one-shot child only gets loop shaders)
    if (FAILED(hr)) {
        if (errors)
            common::WriteFile(fs::u8path(std::string(out_path) + ".err"),
                              std::span(static_cast<const u8*>(errors->GetBufferPointer()), errors->GetBufferSize()));
        return false;
    }
    common::WriteFile(fs::u8path(out_path),
                      std::span(static_cast<const u8*>(code->GetBufferPointer()), code->GetBufferSize()));
    return true;
}

void ShaderCache::Prewarm() {
    prewarm_start_ = std::chrono::steady_clock::now();
    size_t n = 0;
    std::error_code ec;
    // The last session's programs in the order it first used them (last_session.txt), then those of all sessions
    // in first-use order (order.txt, appended by Get), then the rest: a cold cache compiles the boot and title
    // shaders and those of the stage the player was last on first.
    using Prog = KnownProg;
    auto& files = known_files_; // (kept: a stage's preparation queues from it later)
    auto& opt_files = known_opt_files_;
    files.clear();
    opt_files.clear();
    std::vector<u64> order;
    for (int st = 0; st < 3; st++)
        for (const auto& [h, e] : pack_prog_[st])
            files[h] = {st, {}};
    for (const auto& [h, c] : carried_prog_)
        files[h] = {c.first, {}};
    for (const auto& e : fs::directory_iterator(dump_dir_, ec)) { // dumps not yet in the pack (older launches)
        const std::string name = e.path().filename().string(); // <16 hex>.<vs|ps>.bin
        if (name.size() == 23 && name.ends_with(".opt")) { // (listed: no attempt to open one that is not there)
            opt_files.insert(std::strtoull(name.substr(0, 16).c_str(), nullptr, 16));
            continue;
        }
        if (name.size() != 23 || !name.ends_with(".bin"))
            continue;
        const std::string tag = name.substr(17, 2);
        if (tag != "vs" && tag != "ps" && tag != "cs")
            continue;
        const u64 h = std::strtoull(name.substr(0, 16).c_str(), nullptr, 16);
        if (!files.count(h))
            files[h] = {tag == "vs" ? 0 : tag == "ps" ? 1 : 2, e.path()};
    }
    {
        std::unordered_set<u64> seen;
        {
            std::ifstream last(dump_dir_ / "last_session.txt");
            for (std::string line; std::getline(last, line);)
                if (const u64 h = std::strtoull(line.c_str(), nullptr, 16); files.count(h) && seen.insert(h).second)
                    order.push_back(h);
        }
        std::ifstream in(dump_dir_ / "order.txt");
        for (std::string line; std::getline(in, line);) {
            const u64 h = std::strtoull(line.c_str(), nullptr, 16);
            if (ordered_.insert(h).second)
                drawn_order_.push_back(h);
            if (files.count(h) && seen.insert(h).second)
                order.push_back(h);
        }
        for (auto& [h, p] : files)
            if (seen.insert(h).second)
                order.push_back(h);
    }
    // where queueing the prewarm spends its time (logged below)
    u64 t_check = 0, t_read = 0, t_put = 0, t_opt = 0, t_queue = 0;
    auto tick = [] { return u64(std::chrono::steady_clock::now().time_since_epoch().count()); };
    // Programs in neither pack: read ahead by a few threads, in file name order. Thousands of small files on a hard
    // disk cost ~14 ms each read one after another (55 s before the game could boot).
    std::unordered_map<u64, std::vector<u8>> read_ahead;
    {
        const u64 r0 = tick();
        std::vector<std::pair<fs::path, u64>> want;
        for (const u64 hash : order) {
            const Prog& prog = files[hash];
            if (!prog.path.empty() && !pack_prog_[prog.stage].count(hash) && !carried_prog_.count(hash))
                want.push_back({prog.path, hash});
        }
        std::sort(want.begin(), want.end());
        std::vector<std::vector<u8>> data(want.size());
        std::atomic<size_t> next{0};
        auto reader = [&] {
            for (size_t i; (i = next++) < want.size();)
                data[i] = common::ReadFile(want[i].first);
        };
        std::vector<std::thread> readers;
        for (int i = 0; i < (want.size() > 64 ? 8 : 0); i++)
            readers.emplace_back(reader);
        reader();
        for (auto& t : readers)
            t.join();
        for (size_t i = 0; i < want.size(); i++)
            read_ahead[want[i].second] = std::move(data[i]);
        if (!want.empty())
            LOG_INFO("Shader", "prewarm: {} program files read in {:.1f} s ({} from the last version's pack)",
                     want.size(), (tick() - r0) / 1e9, carried_prog_.size());
    }
    // On demand: nothing compiled ahead (programs carried from an older pack are still folded into this one). With stage
    // lists: staged as below, but only what the pack already has (QueueKnown): boot's set now, each stage's on its
    // loading screen, their driver objects made there too (objects ahead), so a Steam Deck's DXVK / ACO compile on the
    // loading screen, not at first draw in play. Without lists: nothing ahead.
    if (on_demand_ && (setup_ || std::getenv("MUA3_FULL_PREWARM") || stage_programs_.size() < 2)) {
        staged_ = false;
        u32 folded = 0;
        for (const u64 hash : order)
            folded += !carried_prog_.empty() && QueueKnown(hash, false, &read_ahead);
        prewarm_variants_.clear();
        deferred_variants_.clear();
        prewarm_reported_ = false;
        prewarm_total = 0;
        carried_prog_ = {};
        carried_opt_ = {};
        LOG_INFO("Shader", "prewarm: none, shader compiling on demand ({} known programs compile at their first use{})",
                 order.size(), folded ? fmt::format(", {} carried into the pack", folded) : std::string());
        return;
    }
    // Per stage: boot prepares the boot / title / menu programs ("" in stages.txt) and those at least half the stages
    // use; each stage's own when it loads (Tick: PrepareStage); the rest at their first use.
    staged_ = false;
    auto& boot_set = boot_set_;
    boot_set.clear();
    if (!setup_ && !std::getenv("MUA3_FULL_PREWARM") && stage_programs_.size() >= 2) { // (the setup builds them all)
        staged_ = true;
        std::unordered_map<u64, u32> uses;
        u32 stages = 0;
        for (const auto& [name, set] : stage_programs_) {
            if (name.empty())
                continue;
            stages++;
            for (const u64 h : set)
                uses[h]++;
        }
        if (auto it = stage_programs_.find(""); it != stage_programs_.end())
            boot_set = it->second;
        for (const auto& [h, k] : uses)
            if (stages >= 3 && k * 2 >= stages)
                boot_set.insert(h);
    }
    // The setup on a small PC: the programs known from play, and all compute programs (the direct backend's milliseconds
    // here, but up to a minute in an AMD driver at first dispatch). The others stay in shader_dump / the pack.
    std::unordered_set<u64> used;
    if (used_only) {
        for (const u64 h : shader::UsedPrograms())
            used.insert(h);
        for (const auto& [name, set] : stage_programs_)
            used.insert(set.begin(), set.end());
    }
    used_ready = left_for_first_use = 0;
    u32 folded = 0, background = 0;
    std::vector<u64> later; // (by stage: not resident now)
    for (const u64 hash : order) {
        if (staged_ && !boot_set.count(hash)) {
            later.push_back(hash);
            continue;
        }
        if (auto f = known_files_.find(hash); used_only && f != known_files_.end() && f->second.stage != 2) {
            if (!used.count(hash)) {
                left_for_first_use += !HasBytecodeFor(hash, f->second.stage == 0 ? shader::Stage::Vertex : shader::Stage::Fragment);
                folded += !carried_prog_.empty() && QueueKnown(hash, false, &read_ahead);
                continue;
            }
            used_ready++;
        }
        const u64 t0 = tick();
        if (QueueKnown(hash, true, &read_ahead))
            n++;
        t_queue += tick() - t0;
    }
    // By stage, every other program: already compiled (bytecode in the pack): nothing now, read back from the pack
    // when its stage loads or it is first used. Not compiled yet (a cold cache): compiled now in the background, into
    // the pack only, after the resident ones (its bytecode is not kept).
    for (const u64 hash : later) {
        auto f = known_files_.find(hash);
        const shader::Stage st = f == known_files_.end() || f->second.stage == 0 ? shader::Stage::Vertex
                                 : f->second.stage == 1                         ? shader::Stage::Fragment
                                                                                : shader::Stage::Compute;
        if (st != shader::Stage::Compute && !HasBytecodeFor(hash, st) && !on_demand_) { // (on demand: never compiled ahead)
            background += QueueKnown(hash, true, &read_ahead, false);
            continue;
        }
        folded += !carried_prog_.empty() && QueueKnown(hash, false, &read_ahead);
    }
    n += background;
    if (staged_)
        LOG_INFO("Shader", "prewarm by stage: {} programs resident now (boot, title, menus and shared), {} compiled into "
                 "the pack in the background, {} others with their stage ({} stage lists){}", n - background, background,
                 later.size() - background, stage_programs_.size() - (stage_programs_.count("") ? 1 : 0),
                 folded ? fmt::format(", {} carried into the pack", folded) : std::string());
    (void)t_check, (void)t_read, (void)t_put, (void)t_opt;
    // (motion-vector variants: their own list, only while DLSS is on)
    for (const char* list : {"variants.txt", "variants_vel.txt"}) {
        const bool vel = list[8] == '_';
        if (vel && !prewarm_velocity)
            continue;
        std::ifstream in(dump_dir_ / list);
        std::unordered_set<std::string> seen;
        for (std::string line; std::getline(in, line);) {
            VariantKey v;
            v.velocity = vel;
            unsigned long long base = 0;
            // (an 8th field: a compute variant's narrowed global memory windows, used where the renderer narrows)
            if (seen.insert(line).second &&
                std::sscanf(line.c_str(), "%llx %x %x %x %x %x %x %x", &base, &v.attr_uint, &v.attr_sint, &v.attr_scaled,
                            &v.attr_snorm10, &v.tex_uint, &v.tex_sint, &v.gmem_windows) >= 7) {
                if (!NarrowsGmem())
                    v.gmem_windows = 0;
                prewarm_variants_.emplace_back(base, v);
            }
        }
    }
    // The motion-vector variants of every program known from play, not only those an earlier session here drew: else a
    // new install met each one in the middle of a fight (#56: single long frames with FSR 3.1 or DLSS). A vertex or
    // pixel program takes the integer keys its own variants have. (A pixel program that turns out to write one target
    // only is no scene program: Tick leaves it out.)
    guessed_velocity_.clear();
    if (prewarm_velocity && !setup_) {
        std::unordered_set<u64> programs;
        for (const u64 h : shader::UsedPrograms())
            if (auto f = known_files_.find(h); f != known_files_.end() && f->second.stage != 2)
                programs.insert(h);
        std::vector<std::pair<u64, VariantKey>> more;
        for (const u64 h : programs) {
            VariantKey v;
            v.velocity = 1;
            more.emplace_back(h, v);
        }
        std::unordered_set<u64> have;
        for (const auto& [base, key] : prewarm_variants_) {
            if (key.velocity) {
                have.insert(VariantHash(base, key));
            } else if (!key.gmem_windows && programs.count(base)) {
                more.emplace_back(base, key);
                more.back().second.velocity = 1;
            }
        }
        for (const auto& pv : more)
            if (const u64 h = VariantHash(pv.first, pv.second); have.insert(h).second) {
                guessed_velocity_.insert(h);
                prewarm_variants_.push_back(pv);
            }
        LOG_INFO("Shader", "prewarm: {} more motion-vector variants, of the programs known from play", guessed_velocity_.size());
    }
    if (used_only) // (a program left out leaves its variants out)
        std::erase_if(prewarm_variants_, [&](const std::pair<u64, VariantKey>& pv) { return !shaders_.count(pv.first); });
    if (staged_) // (a variant waits for its base's stage)
        std::erase_if(prewarm_variants_, [&](const std::pair<u64, VariantKey>& pv) {
            if (prepared_.count(pv.first))
                return false;
            deferred_variants_.push_back(pv);
            return true;
        });
    prewarm_reported_ = false;
    prewarm_total = u32(n + prewarm_variants_.size());
    carried_prog_ = {};
    carried_opt_ = {};
    LOG_INFO("Shader", "prewarm: compiling {} programs and {} variants seen in earlier runs (queued in {:.1f} s: checks "
             "{:.1f}, program files {:.1f}, pack {:.1f}, options {:.1f}, queue {:.1f})", n, prewarm_variants_.size(),
             std::chrono::duration<double>(std::chrono::steady_clock::now() - prewarm_start_).count(), t_check / 1e9,
             t_read / 1e9, t_put / 1e9, t_opt / 1e9, t_queue / 1e9);
}

bool ShaderCache::QueueKnown(u64 hash, bool queue, std::unordered_map<u64, std::vector<u8>>* read_ahead, bool resident) {
    auto f = known_files_.find(hash);
    if (f == known_files_.end())
        return false;
    const KnownProg& prog = f->second;
    const shader::Stage stage = prog.stage == 0   ? shader::Stage::Vertex
                                : prog.stage == 1 ? shader::Stage::Fragment
                                                  : shader::Stage::Compute;
    if (queue && (shaders_.find(hash) != shaders_.end() || (HasFailed(hash) && FailureApplies(stage, hash))))
        return false;
    // on demand: only what the pack has (loaded, its driver object made ahead), nothing compiled (compute kernels: the
    // direct backend, milliseconds, are built from their program)
    if (queue && on_demand_ && stage != shader::Stage::Compute && !HasBytecodeFor(hash, stage))
        return false;
    std::vector<u8> code;
    if (!PackGet(PackKind(PackProgram + prog.stage), hash, code)) {
        if (auto c = carried_prog_.find(hash); c != carried_prog_.end())
            code = std::move(c->second.second);
        else if (read_ahead)
            if (auto r = read_ahead->find(hash); r != read_ahead->end())
                code = std::move(r->second);
        if (code.empty() && !prog.path.empty())
            code = common::ReadFile(prog.path);
        if (code.empty())
            return false;
        PackPut(PackKind(PackProgram + prog.stage), hash, code); // folded in for the next launch
    }
    // launch options: compute shapes, and a vertex / pixel program's constant buffer 1 (BRX), recorded at first use
    std::vector<u8> o;
    if (!PackGet(PackOpt, hash, o)) {
        if (auto c = carried_opt_.find(hash); c != carried_opt_.end())
            o = std::move(c->second);
        else if (known_opt_files_.count(hash))
            o = common::ReadFile(dump_dir_ / fmt::format("{:016x}.{}.opt", hash, prog.stage == 0 ? "vs" : prog.stage == 1 ? "ps" : "cs"));
        if (o.size() >= (stage == shader::Stage::Compute ? 16u : 17u))
            PackPut(PackOpt, hash, o);
    }
    if (!queue)
        return true;
    if (stage == shader::Stage::Compute && o.size() < 16) // (needs the launch options recorded next to it)
        return false;
    if (resident)
        prepared_.insert(hash);
    queue_resident_ = resident;
    shader::TranslateOptions opt;
    if (stage == shader::Stage::Compute) {
        u32 shape[4];
        std::memcpy(shape, o.data(), 16);
        opt.block[0] = shape[0], opt.block[1] = shape[1], opt.block[2] = shape[2], opt.shared_bytes = shape[3];
        opt.cbuf1 = o.size() > 16 ? o.data() + 16 : nullptr; // copied by Queue
        opt.cbuf1_size = u32(o.size() - 16);
        Queue(shader::Stage::Compute, hash, code.data(), code.size(), &opt, true);
    } else {
        opt.cbuf1 = o.size() > 16 ? o.data() + 16 : nullptr; // copied by Queue
        opt.cbuf1_size = o.size() > 16 ? u32(o.size() - 16) : 0;
        Queue(stage, hash, code.data(), code.size(), opt.cbuf1 ? &opt : nullptr, true);
    }
    queue_resident_ = true;
    return true;
}

// GPU thread (Tick), at a stage load: the stage's programs not prepared yet go to the compile workers (the loading
// screen's "Compiling shaders" counter counts them), and their integer variants follow their bases.
void ShaderCache::PrepareStage(const std::string& stage) {
    auto it = stage_programs_.find(stage);
    u32 n = 0;
    if (it != stage_programs_.end())
        for (const u64 hash : it->second) {
            if (prepared_.count(hash))
                continue;
            if (shaders_.count(hash)) // (compiled in the background, not resident: its objects are made ahead below)
                prepared_.insert(hash);
            else if (QueueKnown(hash, true, nullptr))
                n++;
        }
    // The previous stage's shaders (not boot / shared, not on this stage's list): driver objects released, bytecode
    // dropped (it stays in the pack; a first use reads it back). Compute kernels stay (few, and their dispatches wait).
    u32 evicted = 0;
    auto kept = [&](u64 h) { return boot_set_.count(h) || (it != stage_programs_.end() && it->second.count(h)); };
    for (auto& [hash, sp] : shaders_) {
        HostShader& s = *sp;
        const u64 base = s.is_variant && s.base ? s.base->hash : s.hash;
        if (s.stage == shader::Stage::Compute || s.state != HostShader::Ready || !s.ok || s.no_cache || kept(base))
            continue;
        if (s.created.load(std::memory_order_acquire)) {
            if (s.vs || s.ps)
                live_objects--;
            s.vs.Reset();
            s.ps.Reset();
            s.ps_alpha.Reset();
            s.created.store(false, std::memory_order_release);
        } else if (s.creating.exchange(true, std::memory_order_acq_rel)) {
            continue; // (CreateObjectsAhead is making it right now)
        }
        prepared_.erase(hash);
        if (!s.dxbc.empty() && HasBytecode(s)) {
            s.dxbc.clear();
            s.dxbc.shrink_to_fit();
        }
        s.resident = false;
        s.creating.store(false, std::memory_order_release);
        evicted++;
    }
    evicted_ += evicted;
    for (const u64 hash : boot_set_)
        prepared_.insert(hash);
    u32 v = 0;
    std::erase_if(deferred_variants_, [&](const std::pair<u64, VariantKey>& pv) {
        if (!prepared_.count(pv.first))
            return false;
        prewarm_variants_.push_back(pv);
        v++;
        return true;
    });
    prewarm_total += n + v;
    prewarm_reported_ = false; // (objects ahead for this stage)
    LOG_INFO("Shader", "stage {}: {} programs and {} variants to prepare ({} on its list), {} shaders of other stages "
             "released", stage.empty() ? "(none)" : stage, n, v, it == stage_programs_.end() ? 0 : it->second.size(), evicted);
}

void ShaderCache::Tick() {
    if (staged_) // a stage loading: prepare its programs (on its loading screen)
        if (const u32 seq = shader::StageSeq(); seq != prepared_seq_) {
            prepared_seq_ = seq;
            PrepareStage(shader::CurrentStage().second);
        }
    if (rescan_.exchange(false)) // new programs in the manifest (first-launch harvest)
        Prewarm();
    const u32 now = ++frame;
    Anticipate();
    // Every 600 frames: above kLiveObjects, release driver objects no draw has bound for 3,600 frames. (Not below
    // it: at 220 fps a menu passes 3,600 frames in 16 s, and coming back recreated 75-85 objects in one frame.)
    constexpr u32 kLiveObjects = 1536; // ~300 MB of driver memory
    if (now % 600 == 0) {
        u32 n = 0;
        for (auto& [hash, sp] : shaders_) {
            if (live_objects - n <= kLiveObjects)
                break;
            HostShader& s = *sp;
            if (!s.created || s.state != HostShader::Ready || s.dxbc.empty() || now - s.last_used < 3600 ||
                s.stage == shader::Stage::Compute)
                continue;
            s.vs.Reset();
            s.ps.Reset();
            s.ps_alpha.Reset();
            s.created = false;
            s.creating = false;
            n++;
        }
        released += n;
        live_objects -= n;
        if (now % 6000 == 0 || n) {
            // CPU memory the cache holds, by kind (capacities; approximate while workers build: read without their
            // locks): guest programs kept until compiled, bytecode (kept and direct builds), HLSL text, constant
            // buffer 1 copies. The pack is a file mapping (file-backed, not private memory): its size separately.
            size_t held = 0, resident = 0, code = 0, hlsl = 0, cb1 = 0;
            for (auto& [hash, sp] : shaders_) {
                held += sp->dxbc.capacity() + sp->direct_blob.capacity();
                code += sp->code.capacity();
                hlsl += sp->info.hlsl.capacity();
                cb1 += sp->cbuf1.capacity();
                resident += sp->resident.load(std::memory_order_relaxed);
            }
            const auto mb = [](size_t b) { return b / 1048576.0; };
            LOG_INFO("Shader", "shader objects: {} live, {} created by draws so far, {} ahead, {} released as unused; "
                     "{} shaders, {} resident, {:.1f} MB of bytecode held, {} released at stage changes; cache memory "
                     "{:.1f} MB (guest code {:.1f}, bytecode {:.1f}, HLSL {:.1f}, cbuf1 {:.1f}), pack mapped {:.0f} MB",
                     live_objects.load(), realized.load(), created_ahead.load(), released, shaders_.size(), resident,
                     mb(held), evicted_, mb(held + code + hlsl + cb1), mb(code), mb(held), mb(hlsl), mb(cb1),
                     mb(pack_size_));
        }
    }
    if (prewarm_reported_)
        return;
    replaying_ = true;
    std::erase_if(prewarm_variants_, [&](const std::pair<u64, VariantKey>& pv) {
        auto it = shaders_.find(pv.first);
        if (it == shaders_.end())
            return true;
        HostShader* base = it->second.get();
        if (base->state == HostShader::Pending)
            return false;
        // on demand: a vertex / pixel variant only from the pack (no FXC ahead); compute variants are the direct
        // backend's milliseconds, and making them here puts the driver's compile of them on the loading screen
        if (on_demand_ && base->stage != shader::Stage::Compute &&
            !HasBytecodeFor(VariantHash(pv.first, pv.second), base->stage))
            return true;
        if (pv.second.velocity && base->stage == shader::Stage::Fragment && std::popcount(base->info.rt_mask) < 2 &&
            guessed_velocity_.count(VariantHash(pv.first, pv.second)))
            return true;
        GetVariant(base, pv.second); // no-op for failed bases
        return true;
    });
    replaying_ = false;
    if (prewarm_variants_.empty() && pending == 0) {
        prewarm_reported_ = true;
        const double s = double(prewarm_end_ns.load() - prewarm_start_.time_since_epoch().count()) / 1e9;
        LOG_INFO("Shader", "prewarm complete: {} shaders ready after {:.1f} s ({} failed); {} from the bytecode cache, "
                           "{} by unchanged HLSL text, {} skipped translation; translation {:.1f} s, compilation {:.1f} s (driver shader creation "
                           "{:.1f} s) of worker time",
                 shaders_.size(), s, failures.load(), cache_hits.load(), text_hits.load(), info_hits.load(), translate_ns / 1e9,
                 compile_ns / 1e9, create_ns / 1e9);
        // the shaders earlier sessions drew (order.txt, in first-use order) and their integer variants
        // (variants.txt): driver objects made now, off the GPU thread, at most kAheadObjects (~200 MB of driver
        // memory; older caches list every program in order.txt)
        // (by stage: again after each stage's preparation, for its programs)
        if (ahead_.joinable() && ahead_done_.load(std::memory_order_acquire))
            ahead_.join();
        if (!setup_ && !ahead_.joinable() && !std::getenv("MUA3_NO_OBJECTS_AHEAD")) {
            constexpr size_t kAheadObjects = 1024;
            std::vector<HostShader*> list;
            auto take = [&](HostShader& s) { // (by stage: only what boot and the stages so far prepared)
                if (list.size() < kAheadObjects && s.stage != shader::Stage::Compute &&
                    (!staged_ || prepared_.count(s.is_variant && s.base ? s.base->hash : s.hash)) &&
                    s.state == HostShader::Ready && s.ok && !s.created &&
                    (!s.dxbc.empty() || (staged_ && HasBytecode(s))))
                    list.push_back(&s);
            };
            for (auto& [hash, sp] : shaders_)
                if (sp->is_variant)
                    take(*sp);
            for (const u64 hash : drawn_order_)
                if (auto it = shaders_.find(hash); it != shaders_.end())
                    take(*it->second);
            if (staged_)
                for (const u64 hash : prepared_)
                    if (auto it = shaders_.find(hash); it != shaders_.end())
                        take(*it->second);
            drawn_order_ = {};
            ahead_done_ = false;
            ahead_ = std::thread([this, list = std::move(list)]() mutable {
                CreateObjectsAhead(std::move(list));
                ahead_done_.store(true, std::memory_order_release);
            });
        }
    }
}

} // namespace gpu

namespace gpu {

int BuildShadersAhead(const fs::path& game_dir) {
    const auto t0 = std::chrono::steady_clock::now();
    // A log file of its own (under Proton, stdout does not reach the caller through Steam's wrapper): the progress
    // lines below and the shader cache's own lines (prewarm complete, direct-backend fallbacks, failures).
    common::SetLogFile("build_shaders.log");
    auto say = [](const std::string& s) {
        std::fputs((s + "\n").c_str(), stdout);
        std::fflush(stdout);
        LOG_INFO("Setup", "{}", s);
    };
    const fs::path dump = "shader_dump";
    std::error_code ec;
    fs::create_directories(dump, ec);
    // 1. vertex and pixel programs: every one the game ships (the same harvest a first launch would do)
    if (const fs::path shaders = game_dir / "romfs" / "SHADER", marker = dump / "harvested.txt"; !fs::exists(marker)) {
        if (!fs::exists(shaders)) {
            say("no romfs/SHADER in " + game_dir.string());
            return 1;
        }
        say("Finding the game's shader programs...");
        const size_t n = shader::HarvestPrograms(shaders, dump);
        say(fmt::format("{} vertex/pixel programs found in the game data", n));
        // A good copy of 4.0.1 has 3751; a copy decrypted with a wrong key gave 22 (#29). The setup stops on code 5.
        if (n < 1000) {
            say("Too few: the game's shader files look damaged (a good copy has 3751).");
            return 5;
        }
        std::ofstream(marker) << n << "\n";
    }
    // The levels' own programs, in packed level files. A mark of its own: an install from before this looks once more.
    if (const fs::path marker = dump / "harvested_stages.txt"; !fs::exists(marker)) {
        const auto t = std::chrono::steady_clock::now();
        size_t files = 0, damaged = 0;
        const size_t n = shader::HarvestStagePrograms(game_dir / "romfs", dump, &files, &damaged);
        say(fmt::format("{} more found in {} level files in {:.1f} s{}", n, files,
                        std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count(),
                        damaged ? fmt::format(" ({} could not be unpacked)", damaged) : std::string()));
        if (files && !damaged)
            std::ofstream(marker) << n << "\n";
    }
    // 2. programs the harvest cannot find (all compute programs, a few vertex/pixel ones): at the locations
    // learned from play, read from this install
    size_t cs_added = 0, cs_known = 0, cs_skipped = 0;
    {
        std::vector<u8> main_image;
        if (auto img = loader::LoadNso(common::ReadFile(game_dir / "exefs" / "main")))
            main_image = std::move(img->image);
        std::unordered_map<u16, std::vector<u8>> files;
        for (const auto& k : shader::KnownPrograms()) {
            if (!k.hash || k.stage > 2)
                continue;
            cs_known++;
            const bool compute = k.stage == 2;
            const fs::path bin = dump / fmt::format("{:016x}.{}.bin", k.hash, k.stage == 0 ? "vs" : compute ? "cs" : "ps");
            const fs::path opt_path = dump / fmt::format("{:016x}.cs.opt", k.hash);
            if (fs::exists(bin) && (!compute || fs::exists(opt_path)))
                continue;
            const std::vector<u8>* src = &main_image;
            if (k.file) {
                if (k.file >= shader::KnownFiles().size())
                    continue;
                auto& f = files[k.file];
                if (f.empty())
                    f = common::ReadFile(game_dir / "romfs" / fs::u8path(shader::KnownFiles()[k.file]));
                src = &f;
            }
            if (u64(k.offset) + k.size > src->size()) {
                cs_skipped++;
                continue;
            }
            if (!compute) {
                const u8* code = src->data() + k.offset;
                if ((Hash64(code, k.size) ^ (u64(k.stage) << 60)) != k.hash) {
                    cs_skipped++;
                    continue;
                }
                common::WriteFile(bin, std::span(code, k.size));
                cs_added++;
                continue;
            }
            std::vector<u8> code(0x50 + k.size, 0); // behind a zeroed SPH, as the renderer hands them over
            std::memcpy(code.data() + 0x50, src->data() + k.offset, k.size);
            const u32 shape[4] = {k.block[0], k.block[1], k.block[2], k.shared_bytes};
            const u64 hash = (Hash64(code.data(), code.size()) ^ (u64(shader::Stage::Compute) << 60)) ^
                             Hash64(shape, 16) * 0x9E3779B97F4A7C15ull;
            if (hash != k.hash) { // another game version, or the copy differs: leave it to the game
                cs_skipped++;
                continue;
            }
            std::vector<u8> opt(16);
            std::memcpy(opt.data(), shape, 16);
            if (k.cb_size == shader::kUnknownCbuf) {
                // Constant buffer 1 was never recorded: fine unless the program reads jump tables from it (BRX).
                bool brx = false;
                for (size_t off = 0x50 + 8; off + 8 <= code.size() && !brx; off += 8) {
                    if ((off - 0x50) % 32 == 0)
                        continue;
                    u64 insn;
                    std::memcpy(&insn, &code[off], 8);
                    brx = shader::Decode(insn) == shader::Op::BRX;
                }
                if (brx) {
                    cs_skipped++;
                    continue;
                }
            } else if (k.cb_size) {
                if (u64(k.cb_offset) + k.cb_size > main_image.size() ||
                    Hash64(main_image.data() + k.cb_offset, k.cb_size) != k.cb_hash) {
                    cs_skipped++;
                    continue;
                }
                opt.insert(opt.end(), main_image.begin() + k.cb_offset, main_image.begin() + k.cb_offset + k.cb_size);
            }
            common::WriteFile(bin, std::span(code.data(), code.size()));
            common::WriteFile(opt_path, std::span(opt.data(), opt.size()));
            cs_added++;
        }
    }
    // 3. integer variants
    size_t var_added = 0;
    {
        std::unordered_set<std::string> have;
        {
            std::ifstream in(dump / "variants.txt");
            for (std::string line; std::getline(in, line);)
                have.insert(line);
        }
        std::ofstream out(dump / "variants.txt", std::ios::app);
        for (const auto& v : shader::KnownVariants()) {
            if (!v.base)
                continue;
            const std::string line = fmt::format("{:016x} {:x} {:x} {:x} {:x} {:x} {:x}{}", v.base, v.key[0], v.key[1],
                                                 v.key[2], v.key[3], v.key[4], v.key[5],
                                                 v.gmem_windows ? fmt::format(" {:x}", v.gmem_windows) : std::string());
            if (have.insert(line).second) {
                out << line << "\n";
                var_added++;
            }
        }
    }
    say(fmt::format("{} more programs known from play ({} added from this install, {} could not be used); {} variants added",
                    cs_known, cs_added, cs_skipped, var_added));
    // 4. translate and compile all of it into the pack
    ComPtr<ID3D11Device> dev;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    const auto card = platform::PickAdapter(); // (the card the game will run on)
    const bool hardware =
        (card && SUCCEEDED(D3D11CreateDevice(card.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &fl, 1, D3D11_SDK_VERSION,
                                             &dev, nullptr, nullptr))) ||
        SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev,
                                    nullptr, nullptr));
    if (!hardware && FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &fl, 1, D3D11_SDK_VERSION,
                                              &dev, nullptr, nullptr))) {
        say("could not create a Direct3D 11 device");
        return 1;
    }
    u32 total = 0, failed = 0;
    size_t count = 0;
    {
        // Never destroyed: its out-of-process compile workers are detached threads (the process exits right after).
        // One worker of each kind per CPU this process may run on (the setup can limit it with an affinity mask).
        DWORD_PTR mask = 0, sys = 0;
        unsigned cpus = GetProcessAffinityMask(GetCurrentProcess(), &mask, &sys) ? unsigned(std::popcount(u64(mask))) : 0;
        if (!cpus)
            cpus = std::max(2u, std::thread::hardware_concurrency());
        // Memory, not cores, limits it: each worker pair can have FXC on a loop shader at once (one compile server
        // child each). A Steam Deck (8 threads, ~12 GB available): 8 pairs peaked at 11.7 GB, 3 at only 2.2 GB (and took
        // 118 min instead of 89): one pair per 2 GB of the memory available at the start, above 3 GB kept free (a Deck
        // gets 4). MUA3_SHADER_WORKERS overrides.
        unsigned workers = cpus;
        MEMORYSTATUSEX ms{sizeof(ms)};
        if (GlobalMemoryStatusEx(&ms)) {
            const u64 avail_mb = ms.ullAvailPhys >> 20;
            workers = std::min<unsigned>(workers, avail_mb > 5120 ? unsigned((avail_mb - 3072) / 2048) : 1u);
        }
        if (const char* e = std::getenv("MUA3_SHADER_WORKERS"); e && std::atoi(e) > 0)
            workers = unsigned(std::min(std::atoi(e), 32));
        // (the setup's worker setting, where the player chose fewer than automatic: a limit, never more than the above)
        if (const char* e = std::getenv("MUA3_SHADER_WORKERS_MAX"); e && std::atoi(e) > 0)
            workers = std::min(workers, unsigned(std::atoi(e)));
        workers = std::max(workers, 1u);
        ShaderCache& cache = *new ShaderCache(dev.Get(), workers);
        // A small PC compiles on demand in game, so only what play has used is prepared here (~500 of ~3,900 shaders: a
        // few minutes instead of up to an hour); any other PC would compile the rest during the first launch, so it
        // gets all of them now. MUA3_SETUP_SHADERS=used / all forces either.
        // (few workers, on a big PC whose memory is mostly in use: all of them would take over an hour)
        cache.used_only = SmallMachine() || workers <= 4;
        if (const char* e = std::getenv("MUA3_SETUP_SHADERS"); e && *e)
            cache.used_only = std::string_view(e) == "used";
        cache.Prewarm();
        total = cache.prewarm_total;
        if (cache.used_only)
            say(fmt::format("Preparing the shaders the game is known to use ({} of {}). Any other is prepared when it first "
                            "appears in the game.", cache.used_ready, cache.used_ready + cache.left_for_first_use));
        say(fmt::format("Compiling {} shaders with {} workers ({} CPUs, {:.1f} GB available{}; loop shaders {})...",
                        total, workers, cpus, double(ms.ullAvailPhys) / (1ull << 30), UnderWine() ? ", Wine" : "",
                        SkipLoopOptimisation() ? "unoptimised" : "optimised"));
        auto last = std::chrono::steady_clock::now();
        while (!cache.PrewarmDone()) {
            cache.Tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            if (std::chrono::steady_clock::now() - last > std::chrono::seconds(10)) {
                last = std::chrono::steady_clock::now();
                say(fmt::format("  {} of {} left", cache.pending.load(), total));
            }
        }
        failed = cache.failures;
        count = cache.Count();
        const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        say(fmt::format("Shaders ready: {} programs and variants ({} prepared, {} cannot be translated) in {:.0f} s",
                        count, total, failed, s));
        if (cache.used_only)
            say(fmt::format("Left for their first use: {} shaders", cache.left_for_first_use));
        // 5. the graphics driver's own shader cache. The driver turns this bytecode into GPU code at a shader's first
        // use (~0.1 s each cold, several seconds for a new area's shaders) and keeps the result on disk: creating
        // every object once here, and waiting for its compiler threads, makes the first launch use warm entries.
        if (hardware && !std::getenv("MUA3_NO_DRIVER_WARM")) {
            const auto w0 = std::chrono::steady_clock::now();
            u32 had = 0;
            const u32 n = cache.WarmDriverCache(&had);
            say(fmt::format("Preparing {} shaders in the graphics driver ({} it has already)...", n, had));
            const double secs = WaitForDriverCompiles(std::chrono::minutes(20));
            say(fmt::format("Graphics driver shaders prepared in {:.0f} s ({:.0f} s after the last one was handed over)",
                            std::chrono::duration<double>(std::chrono::steady_clock::now() - w0).count(), secs));
            SaveDriverVersion(dev.Get());
            cache.RefreshDriverWarmed();
            say("Closing the graphics device...");
        }
    }
    return 0;
}

int BenchShaders(unsigned build_workers) {
    auto say = [](const std::string& s) {
        std::fputs((s + "\n").c_str(), stdout);
        std::fflush(stdout);
    };
    ComPtr<ID3D11Device> dev;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    const auto card = platform::PickAdapter();
    if (FAILED(D3D11CreateDevice(card.Get(), platform::DriverTypeFor(card.Get()), nullptr, 0, &fl, 1, D3D11_SDK_VERSION,
                                 &dev, nullptr, nullptr))) {
        say("could not create a Direct3D 11 device");
        return 1;
    }
    DWORD_PTR mask = 0, sys = 0;
    const unsigned cpus = GetProcessAffinityMask(GetCurrentProcess(), &mask, &sys) ? unsigned(std::popcount(u64(mask))) : 0;
    const auto t0 = std::chrono::steady_clock::now();
    auto secs = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
    // Never destroyed (detached out-of-process workers, as in BuildShadersAhead).
    ShaderCache& cache = *new ShaderCache(dev.Get(), build_workers);
    cache.Prewarm();
    const u32 total = cache.prewarm_total;
    say(fmt::format("bench: {} shaders, {} CPUs in the affinity mask, {} (prewarm queued after {:.2f} s)", total, cpus,
                    build_workers ? fmt::format("{} workers of each kind (setup)", build_workers) : "in-game workers",
                    secs()));
    double at[11] = {};
    int next = 1;
    auto last = std::chrono::steady_clock::now();
    while (!cache.PrewarmDone()) {
        cache.Tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        const u32 left = cache.pending.load();
        while (next <= 10 && total && u64(total - std::min(left, total)) * 10 >= u64(total) * next)
            at[next++] = secs();
        if (std::chrono::steady_clock::now() - last > std::chrono::seconds(5)) {
            last = std::chrono::steady_clock::now();
            say(fmt::format("  {:.0f} s: {} of {} left", secs(), left, total));
        }
    }
    const double all = secs();
    std::string marks;
    for (int i = 1; i <= 10; i++)
        marks += fmt::format(" {}%:{:.1f}", i * 10, at[i] ? at[i] : all);
    say(fmt::format("bench done: {:.1f} s, {:.0f} shaders/s, {} failed; worker time: translation {:.1f} s, compilation "
                    "{:.1f} s; out of process (loop shaders): {} in {:.1f} s, longest {:.1f} s",
                    all, total / std::max(all, 1e-3), cache.failures.load(), cache.translate_ns / 1e9,
                    cache.compile_ns / 1e9, cache.slow_built.load(), cache.slow_ns / 1e9, cache.slow_max_ns / 1e9));
    say("bench progress:" + marks);
    std::fflush(nullptr);
    TerminateProcess(GetCurrentProcess(), 0); // (detached workers)
    return 0;
}

int TestMotionVectors(const fs::path& dump, int limit) {
    struct Prog {
        fs::path bin;
        shader::Stage stage;
    };
    std::vector<Prog> progs;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dump, ec)) {
        const std::string name = e.path().filename().string();
        if (name.size() == 23 && name.ends_with(".vs.bin"))
            progs.push_back({e.path(), shader::Stage::Vertex});
        else if (name.size() == 23 && name.ends_with(".ps.bin"))
            progs.push_back({e.path(), shader::Stage::Fragment});
    }
    std::sort(progs.begin(), progs.end(), [](const Prog& a, const Prog& b) { return a.bin < b.bin; });
    if (limit > 0 && progs.size() > size_t(limit)) { // an even spread over the hashes
        std::vector<Prog> pick;
        for (int i = 0; i < limit; i++)
            pick.push_back(progs[size_t(i) * progs.size() / size_t(limit)]);
        progs = std::move(pick);
    }
    const fs::path out_dir = "motion_test";
    fs::create_directories(out_dir, ec);
    std::atomic<size_t> next{0};
    std::atomic<u32> untranslated{0}, no_motion{0}, direct_ok{0}, direct_fail{0}, fxc_ok{0}, fxc_fail{0}, loops{0},
        no_sig{0}, base_fail{0};
    std::mutex log_mutex;
    auto note = [&](const Prog& p, const char* what, const std::string& hlsl, const std::string& err) {
        const std::string stem = p.bin.filename().string().substr(0, 19);
        common::WriteFile(out_dir / (stem + ".hlsl"), std::span(reinterpret_cast<const u8*>(hlsl.data()), hlsl.size()));
        const std::string e = std::string(what) + ": " + err;
        common::WriteFile(out_dir / (stem + "." + what + ".err"), std::span(reinterpret_cast<const u8*>(e.data()), e.size()));
        std::lock_guard lk(log_mutex);
        std::printf("%s %s: %s\n", stem.c_str(), what, err.substr(0, 160).c_str());
        std::fflush(stdout);
    };
    auto worker = [&]() {
        for (size_t i; (i = next++) < progs.size();) {
            const Prog& p = progs[i];
            const auto code = common::ReadFile(p.bin);
            const fs::path opt_path = fs::path(p.bin).replace_extension(".opt");
            const auto o = common::ReadFile(opt_path);
            shader::TranslateOptions opt;
            opt.cbuf1 = o.size() > 16 ? o.data() + 16 : nullptr;
            opt.cbuf1_size = o.size() > 16 ? u32(o.size() - 16) : 0;
            auto res = shader::Translate(p.stage, code.data(), code.size(), opt);
            if (!res.ok) {
                untranslated++;
                continue;
            }
            std::string src = res.hlsl;
            if ((p.stage == shader::Stage::Fragment && (res.rt_mask & 0x80)) || !AddMotionVectors(src, p.stage)) {
                no_motion++;
                continue;
            }
            {
                // one translated example of each stage, to read: motion_test/sample.vs.hlsl and sample.ps.hlsl
                static std::atomic<bool> wrote[2]{};
                if (!wrote[p.stage == shader::Stage::Vertex].exchange(true))
                    common::WriteFile(out_dir / (p.stage == shader::Stage::Vertex ? "sample.vs.hlsl" : "sample.ps.hlsl"),
                                      std::span(reinterpret_cast<const u8*>(src.data()), src.size()));
            }
            const char* target = StageTarget(p.stage);
            std::vector<u8> blob;
            std::string derr;
            const auto direct = [&](const std::string& h, std::vector<u8>& b, std::string& e) {
                try {
                    return dxbc::CompileHlsl(h, p.stage == shader::Stage::Vertex ? dxbc::Stage::Vertex : dxbc::Stage::Pixel,
                                             b, e);
                } catch (const std::exception& x) {
                    e = x.what();
                    return false;
                }
            };
            const auto fxc = [&](const std::string& h, std::string& e) {
                ComPtr<ID3DBlob> bc, errors;
                const HRESULT hr = D3DCompile(h.data(), h.size(), nullptr, nullptr, nullptr, "main", target,
                                              D3DCOMPILE_OPTIMIZATION_LEVEL1 | D3DCOMPILE_IEEE_STRICTNESS, 0, &bc, &errors);
                if (FAILED(hr))
                    e = errors ? std::string((const char*)errors->GetBufferPointer(), errors->GetBufferSize()) : "failed";
                return SUCCEEDED(hr);
            };
            if (direct(src, blob, derr)) {
                direct_ok++;
                if (std::search(blob.begin(), blob.end(), std::begin("VELPREV"), std::end("VELPREV") - 1) == blob.end()) {
                    no_sig++;
                    note(p, "direct-signature", src, "no VELPREV in the signature");
                }
            } else {
                std::vector<u8> b;
                std::string e;
                if (direct(res.hlsl, b, e)) { // (programs the plain shader already fails on are not counted)
                    direct_fail++;
                    note(p, "direct", src, derr);
                } else {
                    base_fail++;
                }
            }
            if (res.uses_loop) { // (FXC can take minutes on these: the direct backend's result has to do)
                loops++;
                continue;
            }
            std::string ferr, e2;
            if (fxc(src, ferr)) {
                fxc_ok++;
            } else if (fxc(res.hlsl, e2)) {
                fxc_fail++;
                note(p, "fxc", src, ferr);
            } else {
                base_fail++;
            }
        }
    };
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<std::thread> threads;
    for (unsigned i = 0; i < std::max(2u, std::thread::hardware_concurrency()); i++)
        threads.emplace_back(worker);
    for (auto& t : threads)
        t.join();
    std::printf("%zu programs: %u not translated, %u without motion vectors (ATTR29 or RT7 in use); "
                "direct backend %u ok / %u failed (%u without VELPREV); FXC %u ok / %u failed (%u loop programs left to "
                "the direct backend); %u failures the plain shader has too; in %.0f s\n",
                progs.size(), untranslated.load(), no_motion.load(), direct_ok.load(), direct_fail.load(), no_sig.load(),
                fxc_ok.load(), fxc_fail.load(), loops.load(), base_fail.load(),
                std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    return direct_fail || fxc_fail || no_sig ? 1 : 0;
}

} // namespace gpu
