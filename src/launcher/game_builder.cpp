#include "launcher/game_builder.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <fstream>
#include <optional>
#include <string_view>
#include <system_error>
#include <thread>

#include <windows.h>
#include <shellapi.h>

#include "loader/formats.h"
#include "loader/verify.h"

namespace builder {

namespace {

// Where each module of the game sits and how much of it is code (the layout the port loads it at), and main's
// build id: the port supports the last update (4.0.1).
struct Module {
    const char* name;
    const char* base;
    const char* size;
};
constexpr Module kModules[] = {
    {"rtld", "8000000", "19f0"},       {"main", "8004000", "159d340"},  {"sdk", "df54000", "51c600"},
    {"subsdk0", "cfc5000", "377110"},  {"subsdk1", "d6e5000", "4ce300"},
};
constexpr u8 kMainBuildId[8] = {0xe8, 0x53, 0xc4, 0x4f, 0xdf, 0x18, 0xb8, 0x8f};

const char* const kCompileFlags = "/c /nologo /O2 /Ob3 /GS- /EHsc /MT /std:c++20 /permissive- /bigobj /utf-8 /DNDEBUG";
// clang-cl, when installed (LLVM, or Visual Studio's "C++ Clang Compiler for Windows"), compiles the game's code about
// 10x faster than cl and the result runs faster (flags compares fold into cmp + jcc, half the register spills, big
// functions optimised too). Same MSVC ABI and headers; no FMA contraction (the guest rounds FMUL and FADD apart), no
// type-based alias analysis (guest memory is one byte array seen through many types), and the instruction sets
// recomp_rt.h needs anyway (SSE4.1 / SSSE3 / FMA intrinsics). Any part it fails on is compiled with cl.
const char* const kClangFlags = "/c /nologo /O2 /GS- /EHsc /MT /std:c++20 /bigobj /utf-8 /DNDEBUG -Wno-everything "
                                "-msse4.2 -mfma -mpopcnt -mpclmul -ffp-contract=off -fno-strict-aliasing";

// MUA3_CLANG (a path, or "0" for cl only), else LLVM's clang-cl, else Visual Studio's. Empty: cl only.
fs::path FindClangPath(const fs::path& vcvars) {
    std::vector<fs::path> c;
    if (const wchar_t* e = _wgetenv(L"MUA3_CLANG")) {
        if (std::wstring(e) == L"0")
            return {};
        c.push_back(e);
    }
    c.push_back(fs::path(_wgetenv(L"ProgramFiles") ? _wgetenv(L"ProgramFiles") : L"C:\\Program Files") / "LLVM" / "bin" /
                "clang-cl.exe");
    c.push_back(vcvars.parent_path().parent_path().parent_path() / "Tools" / "Llvm" / "x64" / "bin" / "clang-cl.exe");
    std::error_code ec;
    for (auto& p : c)
        if (fs::exists(p, ec))
            return p;
    return {};
}
const char* const kLibs[] = {
    // the port (sdk/lib)
    "nxcore.lib", "platform.lib", "nxloader.lib", "fmt.lib",
    "imgui.lib", "SDL3-static.lib",
    // Windows
    "dbghelp.lib", "bcrypt.lib", "mfplat.lib", "mfreadwrite.lib", "mfuuid.lib", "kernel32.lib", "user32.lib",
    "gdi32.lib", "imm32.lib", "ole32.lib", "oleaut32.lib", "version.lib", "uuid.lib", "advapi32.lib", "setupapi.lib",
    "shell32.lib", "dinput8.lib", "d3d11.lib", "dxgi.lib", "d3dcompiler.lib", "xinput.lib", "xaudio2.lib", "winmm.lib",
    "winspool.lib", "comdlg32.lib", "windowscodecs.lib",
};

std::wstring W(const std::string& s) { return fs::u8path(s).wstring(); }
std::string Q(const fs::path& p) { return "\"" + p.string() + "\""; }

// Runs a program hidden, its output into `log` (appended), and returns its exit code (-1: could not start).
int Run(const std::wstring& cmdline, const std::vector<wchar_t>* env, const fs::path& log, DWORD priority,
        std::atomic<bool>* cancel = nullptr, std::string* captured = nullptr) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE out = INVALID_HANDLE_VALUE, rd = nullptr, wr = nullptr;
    if (captured) {
        if (!CreatePipe(&rd, &wr, &sa, 0))
            return -1;
        SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
        out = wr;
    } else {
        out = CreateFileW(log.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_ALWAYS,
                          FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = out;
    si.hStdError = out;
    si.hStdInput = nullptr;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = cmdline;
    const BOOL started = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW | priority | (env ? CREATE_UNICODE_ENVIRONMENT : 0),
                                        env ? (void*)env->data() : nullptr, nullptr, &si, &pi);
    if (captured) {
        CloseHandle(wr);
        if (started) {
            char buf[4096];
            DWORD n = 0;
            while (ReadFile(rd, buf, sizeof(buf), &n, nullptr) && n)
                captured->append(buf, n);
        }
        CloseHandle(rd);
    } else if (out != INVALID_HANDLE_VALUE) {
        CloseHandle(out);
    }
    if (!started)
        return -1;
    while (WaitForSingleObject(pi.hProcess, 200) == WAIT_TIMEOUT)
        if (cancel && *cancel) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 5000);
            break;
        }
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return int(code);
}

// Whether this clang-cl compiles the SSE / FMA intrinsics inline, as recomp_rt.h needs. A clang-cl that does not find
// its own headers (an incomplete install) uses Microsoft's instead, where they are plain function declarations: every
// part compiles without a word and the link then fails on a hundred "_mm_..." symbols, hours later (GitHub #60).
// `extra`: more flags to try it with. The object it writes must not name an intrinsic.
bool ClangInlinesIntrinsics(const fs::path& clang, const std::string& extra, const std::vector<wchar_t>& env,
                            const fs::path& dir) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path src = dir / "clang_probe.cpp", o = dir / "clang_probe.obj";
    fs::remove(o, ec);
    {
        std::ofstream out(src);
        out << "#include <intrin.h>\n#include <immintrin.h>\n#include <nmmintrin.h>\n"
               "long long mua3_probe(long long x, double d) {\n"
               "    __m128i a = _mm_set1_epi64x(x);\n"
               "    a = _mm_shuffle_epi8(a, a);\n"
               "    a = _mm_clmulepi64_si128(a, a, 0);\n"
               "    __m128d f = _mm_fmadd_sd(_mm_set_sd(d), _mm_set_sd(d), _mm_set_sd(d));\n"
               "    return _mm_cvtsi128_si64(a) + (long long)_mm_crc32_u64(x, x) + (long long)_mm_cvtsd_f64(f);\n"
               "}\n";
    }
    const int rc = Run(W(Q(clang) + " " + kClangFlags + extra + " /Fo" + Q(o) + " " + Q(src)), &env,
                       dir / "clang_probe.log", BELOW_NORMAL_PRIORITY_CLASS);
    if (rc != 0 || !fs::exists(o, ec))
        return false;
    const auto bytes = common::ReadFile(o);
    const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    return text.find("_mm_set1_epi64x") == std::string_view::npos && text.find("_mm_crc32_u64") == std::string_view::npos;
}

// Our environment with only Windows' own folders in PATH. vcvars64.bat adds to PATH and stops ("The input line is too
// long", "... was unexpected at this time") when the PC's is near cmd's 8191 characters or has quotes in it (#41).
std::vector<wchar_t> CleanPathEnvironment() {
    std::vector<wchar_t> block;
    wchar_t* all = GetEnvironmentStringsW();
    for (const wchar_t* e = all; e && *e; e += wcslen(e) + 1)
        if (_wcsnicmp(e, L"PATH=", 5) != 0)
            block.insert(block.end(), e, e + wcslen(e) + 1);
    if (all)
        FreeEnvironmentStringsW(all);
    wchar_t win[MAX_PATH] = L"C:\\Windows";
    GetWindowsDirectoryW(win, MAX_PATH);
    const std::wstring w = win;
    const std::wstring path = L"PATH=" + w + L"\\System32;" + w + L";" + w + L"\\System32\\Wbem;" + w +
                              L"\\System32\\WindowsPowerShell\\v1.0";
    block.insert(block.end(), path.c_str(), path.c_str() + path.size() + 1);
    block.push_back(0);
    return block;
}

// What vcvars64.bat prints, for the log when it fails.
std::string VcvarsOutput(const fs::path& vcvars) {
    const std::vector<wchar_t> clean = CleanPathEnvironment();
    std::string out;
    const int rc = Run(L"cmd.exe /c \"\"" + vcvars.wstring() + L"\" 2>&1\"", &clean, {}, NORMAL_PRIORITY_CLASS, nullptr, &out);
    if (out.size() > 2000)
        out.erase(0, out.size() - 2000);
    return fmt::format("{} ended with code {}:\n{}", vcvars.string(), rc, out);
}

// The environment vcvars64.bat sets up (PATH, INCLUDE, LIB, ...), as a CreateProcess block.
bool CaptureEnvironment(const fs::path& vcvars, std::vector<wchar_t>& block, std::wstring& tools_dir) {
    const std::vector<wchar_t> clean = CleanPathEnvironment();
    std::string out;
    const std::wstring cmd = L"cmd.exe /u /c \"\"" + vcvars.wstring() + L"\" >nul 2>&1 && set\"";
    if (Run(cmd, &clean, {}, NORMAL_PRIORITY_CLASS, nullptr, &out) != 0 || out.size() < 2)
        return false;
    const std::wstring text(reinterpret_cast<const wchar_t*>(out.data()), out.size() / 2);
    block.clear();
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find(L'\n', at);
        if (end == std::wstring::npos)
            end = text.size();
        std::wstring line = text.substr(at, end - at);
        if (!line.empty() && line.back() == L'\r')
            line.pop_back();
        if (line.find(L'=') != std::wstring::npos && line[0] != L'=') {
            if (_wcsnicmp(line.c_str(), L"VCToolsInstallDir=", 18) == 0)
                tools_dir = line.substr(18);
            block.insert(block.end(), line.begin(), line.end());
            block.push_back(0);
        }
        at = end + 1;
    }
    block.push_back(0);
    return !tools_dir.empty();
}

u64 MTime(const fs::path& p) {
    std::error_code ec;
    const auto t = fs::last_write_time(p, ec);
    return ec ? 0 : u64(t.time_since_epoch().count());
}

} // namespace

fs::path FindClang(const fs::path& vcvars) { return FindClangPath(vcvars); }

void Progress::Stage(std::string s) {
    std::lock_guard lk(mutex);
    stage = s;
    log.push_back("== " + s);
}
void Progress::Log(std::string s) {
    std::lock_guard lk(mutex);
    log.push_back(std::move(s));
    if (log.size() > 400)
        log.erase(log.begin(), log.begin() + 100);
}
std::string Progress::GetStage() {
    std::lock_guard lk(mutex);
    return stage;
}
std::string Progress::GetError() {
    std::lock_guard lk(mutex);
    return error;
}
std::vector<std::string> Progress::Tail(size_t n) {
    std::lock_guard lk(mutex);
    return {log.end() - std::min(n, log.size()), log.end()};
}

namespace {

fs::path VsInstallerDir() {
    return fs::path(_wgetenv(L"ProgramFiles(x86)") ? _wgetenv(L"ProgramFiles(x86)") : L"C:\\Program Files (x86)") /
           "Microsoft Visual Studio" / "Installer";
}

// One Visual Studio / Build Tools install, as vswhere lists it.
struct VsInstance {
    fs::path path;
    std::string product; // Microsoft.VisualStudio.Product.BuildTools, ...Community, ...
    int major = 0;       // installationVersion: 18 = Visual Studio 2026
    bool cpp = false;    // has the C++ x64 tools
};

std::vector<VsInstance> ListVs(const wchar_t* extra) {
    std::string out;
    Run(L"\"" + (VsInstallerDir() / "vswhere.exe").wstring() + L"\" -all -prerelease -products * " + extra +
            L" -format text -utf8",
        nullptr, {}, NORMAL_PRIORITY_CLASS, nullptr, &out);
    std::vector<VsInstance> v;
    size_t at = 0;
    while (at < out.size()) {
        size_t end = out.find('\n', at);
        if (end == std::string::npos)
            end = out.size();
        std::string line = out.substr(at, end - at);
        at = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        const size_t c = line.find(": ");
        if (c == std::string::npos)
            continue;
        const std::string key = line.substr(0, c), val = line.substr(c + 2);
        if (key == "instanceId")
            v.emplace_back();
        else if (v.empty())
            continue;
        else if (key == "installationPath")
            v.back().path = fs::u8path(val);
        else if (key == "productId")
            v.back().product = val;
        else if (key == "installationVersion")
            v.back().major = std::atoi(val.c_str());
    }
    return v;
}

constexpr int kVsMajor = 18; // Visual Studio 2026: the version whose MSVC the prebuilt libraries come from

} // namespace

Toolchain FindToolchain() {
    Toolchain t;
    if (!fs::exists(VsInstallerDir() / "vswhere.exe")) {
        t.problem = "Microsoft C++ Build Tools are not installed.";
        t.fix = Toolchain::Fix::Install;
        return t;
    }
    // Every Visual Studio / Build Tools (also preview channels), not only the newest install: a PC can have Visual
    // Studio 2022 with C++ next to Build Tools 2026, and "-latest" alone picked one of them.
    auto all = ListVs(L"");
    for (const auto& c : ListVs(L"-requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64"))
        for (auto& a : all)
            if (a.path == c.path)
                a.cpp = true;
    // a Visual Studio 2026 without C++ (Build Tools first) that the C++ workload can be added to
    const VsInstance* bare = nullptr;
    for (const auto& a : all)
        if (!a.cpp && a.major >= kVsMajor && (!bare || a.product.find("BuildTools") != std::string::npos))
            bare = &a;

    Toolchain best;
    int best_minor = -1;
    const VsInstance* best_vs = nullptr;
    for (const auto& vs : all) {
        if (!vs.cpp)
            continue;
        Toolchain c;
        c.vcvars = vs.path / "VC" / "Auxiliary" / "Build" / "vcvars64.bat";
        std::ifstream ver(vs.path / "VC" / "Auxiliary" / "Build" / "Microsoft.VCToolsVersion.default.txt");
        std::string tools; // 14.51.36248: compiler 19.51
        std::getline(ver, tools);
        int major = 0, minor = 0;
        std::sscanf(tools.c_str(), "%d.%d", &major, &minor);
        c.version = tools.size() > 2 ? "19" + tools.substr(2) : tools; // tools 14.51.x = compiler 19.51.x
        LOG_INFO("Builder", "C++ tools: {} ({}, MSVC {})", vs.path.string(), vs.product, c.version);
        if (!fs::exists(c.vcvars) || major != 14 || minor <= best_minor)
            continue;
        best = c, best_minor = minor, best_vs = &vs;
    }
    auto add_cpp_or_install = [&] {
        if (bare)
            t.fix = Toolchain::Fix::AddCpp, t.fix_path = bare->path, t.fix_product = bare->product;
        else
            t.fix = Toolchain::Fix::Install;
    };
    if (best_minor < 0) {
        t.problem = all.empty() ? "Microsoft C++ Build Tools are not installed."
                    : bare      ? "Visual Studio is installed without its C++ tools (\"Desktop development with C++\")."
                                : "No Visual Studio 2026 with its C++ tools is installed.";
        add_cpp_or_install();
        return t;
    }
    t = best;
    t.fix_path = best_vs->path, t.fix_product = best_vs->product; // (for adding clang-cl to it)
    int min_compiler = kMinCompiler;
    if (const wchar_t* e = _wgetenv(L"MUA3_SETUP_MIN_MSVC")) // (developer test of the "too old" path, e.g. 1999)
        min_compiler = _wtoi(e);
    if (1900 + best_minor < min_compiler) {
        // (the prebuilt libraries come from MSVC kMinCompiler: an older linker and C++ library can't link them)
        t.problem = fmt::format("The C++ tools are too old (MSVC {}, MSVC {}.{} or newer is needed).", t.version,
                                min_compiler / 100, min_compiler % 100);
        if (best_vs->major >= kVsMajor)
            t.fix = Toolchain::Fix::Update;
        else
            add_cpp_or_install();
        return t;
    }
    t.ok = true;
    return t;
}

const char* FixLabel(const Toolchain& t) {
    switch (t.fix) {
    case Toolchain::Fix::Install: return "Install for me";
    case Toolchain::Fix::Update: return "Update for me";
    case Toolchain::Fix::AddCpp: return "Add C++ for me";
    default: return "";
    }
}

namespace {

// Starts a program the way Explorer would (so Windows asks for admin rights when it needs them), and waits.
int RunElevatable(const fs::path& exe, const std::wstring& args, std::string& error) {
    SHELLEXECUTEINFOW sei{sizeof(sei)};
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.lpFile = exe.c_str();
    sei.lpParameters = args.c_str();
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei) || !sei.hProcess) {
        const DWORD e = GetLastError();
        error = e == ERROR_CANCELLED ? "Windows' admin prompt was declined: the C++ tools need it to install."
                                     : fmt::format("Microsoft's installer could not start (error {}).", e);
        return -1;
    }
    WaitForSingleObject(sei.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(sei.hProcess, &code);
    CloseHandle(sei.hProcess);
    return int(code);
}

} // namespace

bool FixTools(const Toolchain& t, bool clang, const std::function<void(const std::string&)>& note, std::string& error) {
    // the C++ workload (Build Tools: VCTools; Visual Studio: NativeDesktop) with its recommended parts (the Windows
    // SDK), and clang-cl: the game builds about 10x faster with it
    const std::wstring clang_parts = L" --add Microsoft.VisualStudio.Component.VC.Llvm.Clang"
                                     L" --add Microsoft.VisualStudio.Component.VC.Llvm.ClangToolset";
    auto workload = [](const std::string& product) {
        return std::wstring(product.find("BuildTools") != std::string::npos ? L" --add Microsoft.VisualStudio.Workload.VCTools"
                                                                            : L" --add Microsoft.VisualStudio.Workload.NativeDesktop") +
               L" --includeRecommended";
    };
    const std::wstring quiet = L" --passive --norestart"; // Microsoft's progress window, no questions, no restart
    const fs::path installer = VsInstallerDir() / "setup.exe";
    fs::path exe;
    std::wstring args;
    switch (t.ok ? (clang ? Toolchain::Fix::AddCpp : Toolchain::Fix::None) : t.fix) {
    case Toolchain::Fix::Install: {
        // Microsoft's Build Tools 2026 installer (a small download that fetches the rest)
        std::error_code ec;
        const fs::path dir = fs::temp_directory_path(ec) / "MUA3Native";
        fs::create_directories(dir, ec);
        exe = dir / "vs_buildtools.exe";
        fs::remove(exe, ec);
        note("Downloading Microsoft's Build Tools installer");
        wchar_t sys[MAX_PATH];
        GetSystemDirectoryW(sys, MAX_PATH);
        const int dl = Run(L"\"" + (fs::path(sys) / "curl.exe").wstring() + L"\" -L -f -s -o \"" + exe.wstring() +
                               L"\" https://aka.ms/vs/18/stable/vs_buildtools.exe",
                           nullptr, dir / "download.log", NORMAL_PRIORITY_CLASS);
        if (dl != 0 || !fs::exists(exe, ec) || fs::file_size(exe, ec) < 100000) {
            error = "Could not download Microsoft's Build Tools installer. Check the internet connection, or install "
                    "\"Build Tools for Visual Studio 2026\" from visualstudio.microsoft.com.";
            return false;
        }
        args = L"--wait" + quiet + workload("BuildTools") + clang_parts;
        note("Installing Microsoft's C++ Build Tools (about 5 GB)");
        break;
    }
    case Toolchain::Fix::Update:
        exe = installer;
        args = L"update --installPath \"" + t.fix_path.wstring() + L"\"" + quiet;
        note("Updating Visual Studio's C++ tools");
        break;
    case Toolchain::Fix::AddCpp:
        exe = installer;
        args = L"modify --installPath \"" + t.fix_path.wstring() + L"\"" + (t.ok ? L"" : workload(t.fix_product)) +
               clang_parts + quiet;
        note(t.ok ? "Adding clang-cl to Visual Studio" : "Adding the C++ tools to Visual Studio");
        break;
    default: return true;
    }
    if (!fs::exists(exe)) {
        error = "Microsoft's Visual Studio Installer was not found.";
        return false;
    }
    LOG_INFO("Builder", "C++ tools fix: \"{}\" {}", exe.string(), fs::path(args).string());
    const int code = RunElevatable(exe, args, error);
    LOG_INFO("Builder", "C++ tools fix: exit code {}", code);
    if (code == -1)
        return false;
    if (code != 0 && code != 3010) { // (3010: done, a restart is recommended)
        error = code == 1602 || code == 5007 ? "Microsoft's installer was cancelled."
                                             : fmt::format("Microsoft's installer stopped (code {}). Run it again, or "
                                                           "open the Visual Studio Installer to finish.",
                                                           code);
        return false;
    }
    return true;
}

Paths DefaultPaths(const fs::path& game_dir) {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const fs::path dir = fs::path(exe).parent_path();
    Paths p;
    p.game_dir = game_dir;
    p.sdk_dir = dir / "sdk";
    p.work_dir = dir / "build_game";
    p.out_exe = dir / "mua3.exe";
    return p;
}

int DefaultJobs() {
    MEMORYSTATUSEX ms{sizeof(ms)};
    GlobalMemoryStatusEx(&ms);
    const int by_ram = std::max(1, int(ms.ullTotalPhys / (2560ull << 20)));
    const int cores = std::max(1, int(std::thread::hardware_concurrency()) - 1);
    return std::clamp(std::min(cores, by_ram), 1, 32);
}

bool GameBuilt(const Paths& p) {
    return fs::exists(p.out_exe) && MTime(p.out_exe) >= MTime(p.sdk_dir / "lib" / "nxcore.lib");
}

bool ReplaceExe(const fs::path& built, const fs::path& out, std::string& error) {
    // The new exe replaces the old one in one step, or not at all (issue #8: a failed remove used to leave the old
    // game in place without a word). It is copied next to it first (the build folder can be on another drive), then
    // swapped in; a virus scanner may hold either for a moment.
    std::error_code ec;
    const fs::path fresh = out.parent_path() / (out.filename().wstring() + L".new");
    fs::copy_file(built, fresh, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        error = fmt::format("Could not copy the new game into {}: {}", out.parent_path().string(), ec.message());
        return false;
    }
    DWORD err = 0;
    for (int attempt = 0; attempt < 10; attempt++) {
        if (MoveFileExW(fresh.c_str(), out.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            return true;
        err = GetLastError();
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    fs::remove(fresh, ec);
    error = fmt::format("The old {} could not be replaced ({}): close the game and anything else using it, then build "
                        "again. The installed game was left as it was.",
                        out.string(), std::system_category().message(int(err)));
    return false;
}

bool CheckTools(std::string& text) {
    const Toolchain tc = FindToolchain();
    if (!tc.ok) {
        text = tc.problem;
        return false;
    }
    std::vector<wchar_t> env;
    std::wstring tools_dir;
    if (!CaptureEnvironment(tc.vcvars, env, tools_dir)) {
        text = "Could not set up the C++ tools. " + VcvarsOutput(tc.vcvars);
        return false;
    }
    const fs::path cl = fs::path(tools_dir) / "bin" / "Hostx64" / "x64" / "cl.exe";
    text = fmt::format("MSVC {} at {}", tc.version, cl.string());
    if (const fs::path clang = FindClang(tc.vcvars); !clang.empty()) {
        std::error_code ec;
        const fs::path dir = fs::temp_directory_path(ec) / "mua3_clang_probe";
        text += fmt::format("\nclang-cl at {}: {}", clang.string(),
                            ClangInlinesIntrinsics(clang, "", env, dir) ? "works"
                                                                        : "does not compile the processor intrinsics "
                                                                          "(an incomplete install?)");
        fs::remove_all(dir, ec);
    }
    return fs::exists(cl);
}

bool BuildGame(const Paths& p, int jobs, Progress& prog) {
    prog.running = true;
    prog.finished = false;
    prog.ok = false;
    prog.done = 0;
    prog.total = 0;
    std::error_code ec;
    fs::create_directories(p.work_dir, ec);
    const fs::path log = p.work_dir / "build.log";
    fs::remove(log, ec);
    auto fail = [&](std::string why) {
        {
            std::lock_guard lk(prog.mutex);
            prog.error = why;
        }
        prog.Log("FAILED: " + why);
        std::ofstream(log, std::ios::app) << "FAILED: " << why << "\n";
        prog.running = false;
        prog.finished = true;
        return false;
    };
    auto note = [&](const std::string& s) {
        prog.Log(s);
        std::ofstream(log, std::ios::app) << s << "\n";
    };
    auto stage = [&](const std::string& s) {
        prog.Stage(s);
        std::ofstream(log, std::ios::app) << "== " << s << "\n";
    };
    const auto t0 = std::chrono::steady_clock::now();

    // 1. the C++ tools
    stage("Checking the C++ tools");
    const Toolchain tc = FindToolchain();
    if (!tc.ok)
        return fail(tc.problem);
    std::vector<wchar_t> env;
    std::wstring tools_dir;
    if (!CaptureEnvironment(tc.vcvars, env, tools_dir)) {
        note(VcvarsOutput(tc.vcvars));
        return fail("Could not set up the C++ tools (vcvars64.bat).");
    }
    const fs::path bin = fs::path(tools_dir) / "bin" / "Hostx64" / "x64";
    const fs::path cl = bin / "cl.exe", link = bin / "link.exe";
    if (!fs::exists(cl) || !fs::exists(link))
        return fail("cl.exe / link.exe not found in " + bin.string());
    note(fmt::format("MSVC {} at {}", tc.version, bin.string()));
    fs::path clang = FindClang(tc.vcvars);
    note(clang.empty() ? std::string("clang-cl not found: compiling with cl (slower)") : "clang-cl at " + clang.string());
    // clang-cl is tried on a few lines first (ClangInlinesIntrinsics): one that fails is tried with its own header
    // folder named, and left out if that fails too. Parts an unusable clang-cl compiled before are compiled again.
    std::string clang_extra;
    if (!clang.empty() && !ClangInlinesIntrinsics(clang, "", env, p.work_dir / "probe")) {
        bool found = false;
        const fs::path up = clang.parent_path().parent_path(); // (.../Llvm/x64 or .../LLVM)
        for (const fs::path& lib : {up / "lib" / "clang", up.parent_path() / "lib" / "clang"}) {
            for (auto& e : fs::directory_iterator(lib, ec)) {
                if (found || !fs::exists(e.path() / "include" / "immintrin.h", ec))
                    continue;
                const std::string flag = " /clang:-resource-dir=" + Q(e.path());
                if (ClangInlinesIntrinsics(clang, flag, env, p.work_dir / "probe")) {
                    clang_extra = flag, found = true;
                    note("clang-cl did not find its own headers: using " + e.path().string());
                }
            }
        }
        if (!found) {
            note("clang-cl at " + clang.string() + " is unusable (it does not compile the processor intrinsics; an "
                 "incomplete install?): compiling with cl (much slower). Repairing \"C++ Clang Compiler for Windows\" "
                 "in the Visual Studio Installer, or installing LLVM, brings the fast build back.");
            clang.clear();
        }
        // what it compiled before this check existed cannot be linked (once: a marker says it was done)
        const fs::path stale = p.work_dir / "obj", marker = stale / "clang_checked.txt";
        if (!fs::exists(marker, ec)) {
            int removed = 0;
            for (auto& e : fs::directory_iterator(stale, ec))
                if (e.path().extension() == ".obj")
                    removed += fs::remove(e.path(), ec) ? 1 : 0;
            if (removed)
                note(fmt::format("{} parts compiled by the unusable clang-cl are compiled again", removed));
            fs::create_directories(stale, ec);
            std::ofstream(marker) << "parts here were compiled after the clang-cl check\n";
        }
    }
    for (const char* need : {"include/core/cpu/recomp/recomp_rt.h", "lib/nxcore.lib", "obj/main.obj", "tools/recomp.exe"})
        if (!fs::exists(p.sdk_dir / need))
            return fail("The release is incomplete: " + (p.sdk_dir / need).string() + " is missing.");

    std::vector<fs::path> shards;
    const fs::path obj = p.work_dir / "obj";
    if (!p.prebuilt_code.empty()) { // developers: the game's code compiled already (steps 2-4 skipped)
        if (!fs::exists(p.prebuilt_code))
            return fail("Prebuilt code not found: " + p.prebuilt_code.string());
        stage("Compiling the game (developer: prebuilt " + p.prebuilt_code.filename().string() + ")");
        note("Translating and compiling skipped: linking " + p.prebuilt_code.string());
    } else {
    // 2. the game's code, from the install
    stage("Unpacking the game's code from your install");
    const fs::path nso = p.work_dir / "nso";
    fs::create_directories(nso, ec);
    for (const Module& m : kModules) {
        const auto data = common::ReadFile(p.game_dir / "exefs" / m.name);
        if (data.empty())
            return fail(fmt::format("{} is missing: install the game first.", (p.game_dir / "exefs" / m.name).string()));
        auto img = loader::LoadNso(data);
        if (!img)
            return fail(fmt::format("Could not read {} from the install.", m.name));
        if (std::string(m.name) == "main" && std::memcmp(img->module_id.data(), kMainBuildId, 8) != 0)
            return fail("The installed game is not update 4.0.1, the version this port supports. Install the 4.0.1 "
                        "update with the game.");
        common::WriteFile(nso / (std::string(m.name) + ".bin"), img->image);
    }
    if (prog.cancel)
        return fail("Cancelled.");

    // 3. translate it to C++
    stage("Translating the game's code to C++ (several minutes)");
    const fs::path gen = p.work_dir / "gen";
    fs::create_directories(gen, ec);
    std::string args = Q(p.sdk_dir / "tools" / "recomp.exe") + " " + Q(gen);
    for (const Module& m : kModules)
        args += " " + Q(nso / (std::string(m.name) + ".bin")) + " " + m.base + " " + m.size;
    std::vector<fs::path> lists;
    for (auto& e : fs::directory_iterator(p.sdk_dir / "recomp", ec))
        lists.push_back(e.path());
    std::sort(lists.begin(), lists.end());
    for (auto& l : lists) {
        const std::string n = l.filename().string();
        if (n.rfind("prof", 0) == 0)
            args += " --profile " + Q(l);
        else if (n.rfind("missing", 0) == 0)
            args += " --missing " + Q(l);
    }
    args += " --all 1 --sweep 1 --noopt " + Q(p.sdk_dir / "recomp" / "noopt.txt") + " --skip " +
            Q(p.sdk_dir / "recomp" / "skip.txt") + " --nogm " + Q(p.sdk_dir / "recomp" / "nogm.txt");
    if (fs::exists(p.sdk_dir / "recomp" / "hugeopt.txt"))
        args += " --hugeopt " + Q(p.sdk_dir / "recomp" / "hugeopt.txt");
    // every block start enterable (no "not recompiled yet" stop where a register branch lands), and the functions no
    // profile saw run in files of their own that compile more cheaply (kColdFlags)
    args += " --enter-all 1 --cold-split 1";
    if (const int rc = Run(W(args), nullptr, log, BELOW_NORMAL_PRIORITY_CLASS, &prog.cancel); rc != 0)
        return fail(prog.cancel ? "Cancelled." : fmt::format("recomp.exe failed (code {}); see {}", rc, log.string()));

    // 4. compile it
    for (auto& e : fs::directory_iterator(gen, ec)) {
        const std::string n = e.path().filename().string();
        if (n.rfind("recomp_", 0) == 0 && e.path().extension() == ".cpp")
            shards.push_back(e.path());
    }
    std::sort(shards.begin(), shards.end());
    if (shards.empty())
        return fail("recomp.exe produced no code.");
    fs::create_directories(obj, ec);
    prog.total = int(shards.size());
    stage(fmt::format("Compiling the game ({} parts, {} at a time)", shards.size(), jobs));
    const u64 header_time = MTime(p.sdk_dir / "include" / "core" / "cpu" / "recomp" / "recomp_rt.h");
    // Big functions (300 KB .. 1 MB of C++) come in files of their own, recomp_<shard>_<entry>.cpp: MSVC compiles them
    // with no optimisation at all unless told to (/d2OptimizeHugeFunctions). The flag costs minutes and about 5 GB per
    // MB of C++, so only the hot ones get it (hugeopt.txt; recomp marks their files' first line). Those start first,
    // together within half the RAM free now; everything else follows largest first, so no long part is left to the end.
    auto is_huge = [](const fs::path& f) {
        if (f.stem().string().find('_', 7) == std::string::npos)
            return false;
        std::ifstream in(f);
        std::string first;
        std::getline(in, first);
        return first.rfind("// mua3: optimise huge", 0) == 0;
    };
    std::vector<size_t> order(shards.size());
    std::vector<u64> need(shards.size(), 0), size(shards.size(), 0); // need: estimated bytes, marked files only
    for (size_t i = 0; i < shards.size(); i++) {
        order[i] = i;
        size[i] = fs::file_size(shards[i], ec);
        if (clang.empty() && is_huge(shards[i])) // (clang-cl: under 1 GB for any part)
            need[i] = std::max<u64>(1ull << 30, u64(double(size[i]) * 5.0 * 1024.0));
    }
    std::stable_sort(order.begin(), order.end(),
                     [&](size_t a, size_t b) { return need[a] != need[b] ? need[a] > need[b] : size[a] > size[b]; });
    MEMORYSTATUSEX ms{sizeof(ms)};
    GlobalMemoryStatusEx(&ms);
    const u64 budget = ms.ullAvailPhys / 2;
    const int big_total = int(std::count_if(need.begin(), need.end(), [](u64 n) { return n != 0; }));
    std::atomic<int> big_done{0};
    if (big_total)
        note(fmt::format("{} large functions to optimise, within {:.1f} GB of memory", big_total, budget / double(1ull << 30)));
    std::mutex sched_mutex;
    std::condition_variable sched_cv;
    std::vector<bool> taken(shards.size(), false);
    u64 reserved = 0; // memory of the big files compiling now
    std::atomic<bool> broken{false};
    std::string broken_why;
    std::mutex broken_mutex;
    // the next part to compile: the first one not taken whose memory fits (one big file always may start alone)
    auto take = [&]() -> std::optional<size_t> {
        std::unique_lock lk(sched_mutex);
        for (;;) {
            if (broken || prog.cancel)
                return std::nullopt;
            bool left = false;
            for (size_t i : order) {
                if (taken[i])
                    continue;
                left = true;
                if (need[i] && reserved && reserved + need[i] > budget)
                    continue;
                taken[i] = true;
                reserved += need[i];
                return i;
            }
            if (!left)
                return std::nullopt;
            sched_cv.wait(lk);
        }
    };
    auto release = [&](size_t i) {
        {
            std::lock_guard lk(sched_mutex);
            reserved -= need[i];
        }
        sched_cv.notify_all();
    };
    auto worker = [&] {
        for (;;) {
            const auto next = take();
            if (!next)
                return;
            const size_t i = *next;
            struct Release {
                std::function<void()> f;
                ~Release() { f(); }
            } rel{[&, i] { release(i); }};
            const fs::path& src = shards[i];
            const fs::path o = obj / src.filename().replace_extension(".obj");
            if (fs::exists(o) && MTime(o) > MTime(src) && MTime(o) > header_time && fs::file_size(o, ec) > 0) {
                prog.done++;
                continue;
            }
            const fs::path shard_log = obj / src.filename().replace_extension(".log");
            fs::remove(shard_log, ec);
            const std::string base = Q(cl) + " " + kCompileFlags + " /I " + Q(p.sdk_dir / "include") + " /I " + Q(gen) +
                                     " /Fo" + Q(o) + " " + Q(src);
            int rc = -1;
            if (!clang.empty()) {
                // cold-function files (recomp --cold-split marks them): no SLP vectorizer, ~40% of clang's time here
                std::string first;
                {
                    std::ifstream in(src);
                    std::getline(in, first);
                }
                const bool cold = first.rfind("// mua3: cold", 0) == 0;
                rc = Run(W(Q(clang) + " " + kClangFlags + (cold ? " /clang:-fno-slp-vectorize" : "") + clang_extra + " /I " + Q(p.sdk_dir / "include") + " /I " + Q(gen) + " /Fo" +
                           Q(o) + " " + Q(src)),
                         &env, shard_log, BELOW_NORMAL_PRIORITY_CLASS, &prog.cancel);
                if (rc != 0 && !prog.cancel)
                    note(fmt::format("{}: clang-cl failed (code {}), compiling it with cl", src.filename().string(), rc));
            }
            if (rc == 0 || prog.cancel) {
            } else if (need[i]) {
                rc = Run(W(base + " /d2OptimizeHugeFunctions"), &env, shard_log, BELOW_NORMAL_PRIORITY_CLASS, &prog.cancel);
                if (rc != 0 && !prog.cancel) { // out of memory (C1002 / C1060) or a crash: as before, unoptimised
                    std::ifstream in(shard_log);
                    const std::string text{std::istreambuf_iterator<char>(in), {}};
                    if (rc != 2 || text.find("C1002") != std::string::npos || text.find("C1060") != std::string::npos) {
                        note(fmt::format("{}: not enough memory to optimise it, compiling it as before", src.filename().string()));
                        rc = Run(W(base), &env, shard_log, BELOW_NORMAL_PRIORITY_CLASS, &prog.cancel);
                    }
                }
            } else {
                rc = Run(W(base), &env, shard_log, BELOW_NORMAL_PRIORITY_CLASS, &prog.cancel);
            }
            if (rc != 0 && rc != 2 && !prog.cancel) { // the optimizer crashed: this part without optimisation
                note(fmt::format("{}: compiler error {:#x}, retrying without optimisation", src.filename().string(), u32(rc)));
                std::string slow = base;
                slow.replace(slow.find("/O2 /Ob3"), 8, "/Od");
                rc = Run(W(slow), &env, shard_log, BELOW_NORMAL_PRIORITY_CLASS, &prog.cancel);
            }
            if (rc != 0) {
                if (!prog.cancel) {
                    std::lock_guard lk(broken_mutex);
                    broken_why = fmt::format("Compiling {} failed (code {}); see {}", src.filename().string(), rc,
                                             shard_log.string());
                    broken = true;
                }
                fs::remove(o, ec);
                return;
            }
            fs::remove(shard_log, ec);
            const int d = ++prog.done;
            if (need[i])
                note(fmt::format("optimising large functions ({}/{})", ++big_done, big_total));
            else
                note(fmt::format("compiled {} ({}/{})", src.filename().string(), d, shards.size()));
        }
    };
    std::vector<std::thread> pool;
    for (int k = 0; k < std::max(1, jobs); k++)
        pool.emplace_back(worker);
    for (auto& t : pool)
        t.join();
    if (prog.cancel)
        return fail("Cancelled (finished parts are kept; building again continues).");
    if (broken)
        return fail(broken_why);
    } // (not prebuilt)

    // 5. link mua3.exe
    stage("Linking mua3.exe");
    // the icon, as a resource (rc.exe from the Windows SDK that vcvars64 set up); without it the exe keeps the default
    fs::path res;
    {
        std::wstring sdk_bin;
        for (const wchar_t* e = env.data(); *e; e += wcslen(e) + 1)
            if (_wcsnicmp(e, L"WindowsSdkVerBinPath=", 21) == 0)
                sdk_bin = e + 21;
        const fs::path rc = fs::path(sdk_bin) / "x64" / "rc.exe";
        const fs::path rc_src = p.work_dir / "mua3_icon.rc";
        // (files beside the .rc, by name only: rc.exe reads it in the PC's code page, whatever the folder is called)
        std::error_code rec;
        std::ofstream rcf(rc_src);
        if (!p.icon.empty() && fs::exists(p.icon) &&
            fs::copy_file(p.icon, p.work_dir / "mua3_icon.ico", fs::copy_options::overwrite_existing, rec))
            rcf << "1 ICON \"mua3_icon.ico\"\n";
        // paths as UTF-8 in the game too (src/utf8.manifest)
        std::ofstream(p.work_dir / "mua3_utf8.manifest")
            << "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
               "<assembly xmlns=\"urn:schemas-microsoft-com:asm.v1\" manifestVersion=\"1.0\">\n"
               "<trustInfo xmlns=\"urn:schemas-microsoft-com:asm.v3\"><security><requestedPrivileges>"
               "<requestedExecutionLevel level=\"asInvoker\" uiAccess=\"false\"/></requestedPrivileges></security></trustInfo>\n"
               "<application xmlns=\"urn:schemas-microsoft-com:asm.v3\"><windowsSettings><activeCodePage "
               "xmlns=\"http://schemas.microsoft.com/SMI/2019/WindowsSettings\">UTF-8</activeCodePage>"
               "</windowsSettings></application>\n</assembly>\n";
        rcf << "1 24 \"mua3_utf8.manifest\"\n";
        rcf.close();
        res = p.work_dir / "mua3_icon.res";
        if (sdk_bin.empty() || !fs::exists(rc) ||
            Run(W(Q(rc) + " /nologo /fo " + Q(res) + " " + Q(rc_src)), &env, log, BELOW_NORMAL_PRIORITY_CLASS) != 0) {
            note("Could not compile the icon and manifest resource: mua3.exe keeps the default icon.");
            res.clear();
        }
    }
    const fs::path rsp = p.work_dir / "link.rsp";
    {
        std::ofstream r(rsp, std::ios::binary);
        r << "\xEF\xBB\xBF"; // (UTF-8: link.exe reads the PC's code page without the mark)
        r << "/MANIFEST:NO /NOLOGO /MACHINE:X64 " << (p.windowed ? "/SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup" : "/SUBSYSTEM:CONSOLE")
          << " /INCREMENTAL:NO /OPT:REF /OPT:NOICF\n"
          << "/DELAYLOAD:d3dcompiler_47.dll delayimp.lib\n"; // (the HLSL compiler next to mua3.exe first: shader_cache.cpp)
        if (!res.empty())
            r << Q(res) << "\n";
        r << "/OUT:" << Q(p.work_dir / "mua3.exe") << "\n/LIBPATH:" << Q(p.sdk_dir / "lib") << "\n";
        {   // every app object the release ships (main, alloc_trace, debug_chapter, ...): issue #2
            std::vector<fs::path> objs;
            std::error_code oec;
            for (auto& e : fs::directory_iterator(p.sdk_dir / "obj", oec))
                if (e.path().extension() == ".obj")
                    objs.push_back(e.path());
            std::sort(objs.begin(), objs.end());
            for (auto& o : objs)
                r << Q(o) << "\n";
        }
        for (auto& s : shards)
            r << Q(obj / s.filename().replace_extension(".obj")) << "\n";
        if (!p.prebuilt_code.empty())
            r << Q(p.prebuilt_code) << "\n";
        for (const char* l : kLibs)
            r << l << "\n";
    }
    if (const int rc = Run(W(Q(link) + " @" + Q(rsp)), &env, log, BELOW_NORMAL_PRIORITY_CLASS, &prog.cancel); rc != 0) {
        // Parts a clang-cl without its own headers compiled (see ClangInlinesIntrinsics; from a build before that
        // check, or before clang-cl was repaired): they are removed, so the next build compiles them again.
        const auto text = common::ReadFile(log);
        const std::string_view all(reinterpret_cast<const char*>(text.data()), text.size());
        if (all.find("unresolved external symbol _mm_") != std::string_view::npos) {
            for (auto& e : fs::directory_iterator(obj, ec))
                if (e.path().extension() == ".obj")
                    fs::remove(e.path(), ec);
            return fail("Linking failed: the game's parts were compiled by a clang-cl that is not installed completely. "
                        "They were removed. Press Build again: the parts are compiled again, with a working compiler.");
        }
        return fail(fmt::format("Linking failed (code {}); see {}", rc, log.string()));
    }
    if (std::string why; !ReplaceExe(p.work_dir / "mua3.exe", p.out_exe, why))
        return fail(why);
    // 6. the game's shaders, translated and compiled now so none is built while playing (shader_cache/, made from
    // the player's own install like the game itself). Not fatal: the game builds whatever is missing as it runs.
    stage("Preparing the game's shaders (up to half an hour on a hard disk)");
    if (const int rc = Run(W(Q(p.out_exe) + " --build-shaders " + Q(fs::absolute(p.game_dir))), nullptr, log,
                           BELOW_NORMAL_PRIORITY_CLASS, &prog.cancel);
        rc == 5) // (the harvest found almost none of the game's shader programs: damaged game files)
        return fail(std::string("Your game files look damaged: the game's shader programs could not be read (see "
                                "build_shaders.log). ") + loader::kRedumpAdvice);
    else if (rc != 0)
        note(prog.cancel ? "Shader preparation cancelled: the game prepares them as it runs."
                         : fmt::format("Shader preparation failed (code {}): the game prepares them as it runs.", rc));
    const double mins = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() / 60.0;
    stage(fmt::format("Done: {} built in {:.0f} minutes", p.out_exe.filename().string(), mins));
    prog.ok = true;
    prog.running = false;
    prog.finished = true;
    return true;
}

} // namespace builder
