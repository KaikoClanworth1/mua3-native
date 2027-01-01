// Exefs mods: IPS patches of main, applied natively (docs/mods.md, "Code patches").
//
// The game's code is recompiled ahead of time, so a patch that changes code needs those functions recompiled too:
//  - records go into guest memory as on the console (data patches need nothing else);
//  - mua3.exe's own copy of every function the records change no longer matches its hash and turns itself off (the
//    same check the runtime always does, cpu_dynarmic.cpp Verify);
//  - a patch module, recompiled from the patched code, takes over those functions (and new code the patch put in
//    padding): recomp.exe --module writes it, the player's C++ tools compile it into a DLL, built once per set of
//    patches and kept in mods\.exefs\<key>\. Turning a mod off means its patches are not written: the game's own
//    functions match again and no module is loaded. No interpreter: code with no recompiled version stops the game
//    with a log line, as everywhere else.
// A mod can bring code modules of its own (exefs\subsdk0..9, NSO files like the game's): its patch renames some of the
// names main imports, and the game's linker (rtld) connects those to the module that exports the new names. They are
// recompiled into the same patch module, whole, and mapped behind the game's own modules (core/system.cpp).
#include "core/hle/mods_exefs.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <set>

#include <windows.h>

#include "common/cpp_tools.h"
#include "core/cpu/cpu.h"
#include "core/cpu/recomp/recomp_module.h"
#include "core/hle/mods.h"
#include "core/hle/mods_notice.h"
#include "core/ips.h"
#include "core/ips_move.h"
#include "core/memory.h"
#include "loader/formats.h"

namespace hle::mods {
namespace {

std::string U8(const fs::path& p) {
    const auto s = p.u8string();
    return std::string(s.begin(), s.end());
}
std::string Upper(std::string s) {
    for (char& c : s)
        if (c >= 'a' && c <= 'z')
            c = char(c - 'a' + 'A');
    return s;
}
u64 Fnv(u64 h, const void* p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        h ^= static_cast<const u8*>(p)[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

// Runs `cmd` with no window (the owner plays on this PC: nothing may take focus), below normal priority, output into
// `log`. Returns the exit code, or -1 when it could not start.
int RunHidden(const std::wstring& cmd, const fs::path& log, const fs::path& dir) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE out = CreateFileW(log.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = out;
    si.hStdInput = nullptr;
    PROCESS_INFORMATION pi{};
    std::wstring c = cmd;
    // a job that ends the program (and the compiler it starts) with the game: left running, it would write into the
    // files of the next start's build
    static const HANDLE job = [] {
        HANDLE j = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (j)
            SetInformationJobObject(j, JobObjectExtendedLimitInformation, &li, sizeof(li));
        return j;
    }();
    const BOOL ok = CreateProcessW(nullptr, c.data(), nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW | CREATE_SUSPENDED | BELOW_NORMAL_PRIORITY_CLASS,
                                   nullptr, dir.empty() ? nullptr : dir.c_str(), &si, &pi);
    if (out != INVALID_HANDLE_VALUE)
        CloseHandle(out);
    if (!ok)
        return -1;
    if (job)
        AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return int(code);
}
std::wstring Q(const fs::path& p) { return L"\"" + p.wstring() + L"\""; }

// ---- what a module build needs: the release's sdk (recomp.exe, its lists, the two headers) and the C++ tools
struct Sdk {
    fs::path dir;
    bool Valid() const {
        std::error_code ec;
        return !dir.empty() && fs::exists(dir / "tools" / "recomp.exe", ec) &&
               fs::exists(dir / "include" / "core" / "cpu" / "recomp" / "recomp_module.h", ec) &&
               fs::exists(dir / "recomp", ec);
    }
};
Sdk FindSdk() {
    std::vector<fs::path> cands;
    if (const char* e = std::getenv("MUA3_SDK"); e && *e)
        cands.push_back(fs::u8path(e));
    // the setup records where its sdk is (setup.ini in the install folder, "sdk_dir=")
    if (std::ifstream ini("setup.ini"); ini)
        for (std::string line; std::getline(ini, line);)
            if (line.rfind("sdk_dir=", 0) == 0) {
                while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
                    line.pop_back();
                cands.push_back(fs::u8path(line.substr(8)));
            }
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    cands.push_back(fs::path(exe).parent_path() / "mod_sdk"); // kept there by the setup
    cands.push_back(fs::path(exe).parent_path() / "sdk");
    cands.push_back(fs::current_path() / "sdk");
    for (auto& c : cands)
        if (Sdk s{fs::absolute(c)}; s.Valid()) // (absolute: the compile runs in the module's own folder)
            return s;
    return {};
}
struct Tools {
    fs::path vcvars, clang;
};
Tools FindTools() { // (what the setup finds: common/cpp_tools.h)
    if (const char* e = std::getenv("MUA3_TEST_NO_CPP_TOOLS"); e && *e == '1') // (tests: a PC without them)
        return {};
    const auto all = common::ListVisualStudio();
    const int best = common::NewestCpp(all);
    if (best < 0)
        return {};
    return {all[best].vcvars, common::FindClangCl(all[best].vcvars)};
}

// One build at a time per mods folder, across processes: a player who starts the game again while the first start is
// still building must not start a second build into the same files.
std::wstring BuildMutexName() {
    std::error_code ec;
    std::wstring dir = fs::weakly_canonical(fs::absolute(ModsDir(), ec), ec).wstring();
    CharLowerBuffW(dir.data(), DWORD(dir.size()));
    const u64 h = Fnv(0xcbf29ce484222325ull, dir.data(), dir.size() * sizeof(wchar_t));
    return L"Local\\MUA3NativeModBuild_" + fs::u8path(fmt::format("{:016x}", h)).wstring();
}
class BuildLock {
public:
    BuildLock() : h_(CreateMutexW(nullptr, FALSE, BuildMutexName().c_str())) {
        if (!h_ || WaitForSingleObject(h_, 0) != WAIT_TIMEOUT)
            return;
        LOG_INFO("Mods", "another start of the game is building the patch module: waiting for it");
        BuildNotice notice(true);
        WaitForSingleObject(h_, INFINITE); // (abandoned when that game is closed: then it is ours)
    }
    ~BuildLock() {
        if (h_) {
            ReleaseMutex(h_);
            CloseHandle(h_);
        }
    }
    BuildLock(const BuildLock&) = delete;
    BuildLock& operator=(const BuildLock&) = delete;

private:
    HANDLE h_ = nullptr;
};

// The game's modules where the recompiler maps them (as the setup's builder does): code images for recomp.exe.
struct NsoModule {
    const char* name;
    const char* base;
    const char* size;
};
constexpr NsoModule kModules[] = {
    {"rtld", "8000000", "19f0"},      {"main", "8004000", "159d340"},  {"sdk", "df54000", "51c600"},
    {"subsdk0", "cfc5000", "377110"}, {"subsdk1", "d6e5000", "4ce300"},
};

// The code modules to map behind the game's own, and what rtld needs to know of each.
struct NsoSymbols {
    std::set<std::string> exports, imports;
    std::map<u64, std::string> import_at; // image offset of the name -> name
    std::map<std::string, u64> export_at; // name -> image offset of the function
};
struct Extra {
    CodeModule m;
    std::string file_name; // "subsdk5"
    std::vector<u8> image;
    u32 text_size = 0;
    NsoSymbols sym;
};
std::vector<CodeModule> g_code_modules;

// The names a flat module image exports and imports (.dynsym). False when it is not laid out as rtld needs it.
bool ReadSymbols(std::span<const u8> img, NsoSymbols& out) {
    auto rd = [&](u64 a, auto& v) {
        if (a > img.size() || img.size() - a < sizeof(v))
            return false;
        std::memcpy(&v, &img[size_t(a)], sizeof(v));
        return true;
    };
    u32 mod0 = 0, magic = 0;
    s32 dyn = 0;
    if (!rd(4, mod0) || !rd(mod0, magic) || magic != 0x30444F4D || !rd(u64(mod0) + 4, dyn)) // "MOD0"
        return false;
    u64 symtab = 0, strtab = 0, strsz = 0;
    for (u64 p = u64(s64(mod0) + dyn);; p += 16) {
        u64 tag = 0, val = 0;
        if (!rd(p, tag) || !rd(p + 8, val))
            return false;
        if (tag == 0)
            break;
        (tag == 6 ? symtab : tag == 5 ? strtab : tag == 10 ? strsz : tag) = val;
    }
    if (!symtab || strtab <= symtab || strtab > img.size() || strsz > img.size() - strtab)
        return false;
    for (u64 e = symtab + 24; e + 24 <= strtab; e += 24) { // (the strings follow the symbols, as in main)
        u32 name = 0;
        u16 shndx = 0;
        if (!rd(e, name) || !rd(e + 6, shndx) || name >= strsz)
            break;
        const char* s = reinterpret_cast<const char*>(&img[size_t(strtab + name)]);
        const std::string n(s, strnlen(s, size_t(strsz - name)));
        if (!n.empty())
            (shndx ? out.exports : out.imports).insert(n);
        if (!n.empty() && !shndx)
            out.import_at.emplace(strtab + name, n);
        if (u64 value = 0; !n.empty() && shndx && rd(e + 8, value))
            out.export_at.emplace(n, value);
    }
    return true;
}

// Where the game's own modules end once all are loaded (core/system.cpp maps them one after the other): `next` is the
// end of main.
u64 GameModulesEnd(const fs::path& game_dir, u64 next) {
    for (const char* name : {"subsdk0", "subsdk1", "subsdk2", "subsdk3", "subsdk4", "subsdk5", "subsdk6", "subsdk7",
                             "subsdk8", "subsdk9", "sdk"}) {
        std::ifstream f(game_dir / "exefs" / name, std::ios::binary);
        u32 h[16] = {};
        if (!f.read(reinterpret_cast<char*>(h), sizeof(h)))
            continue;
        next += common::AlignUp(u64(h[0x34 / 4]) + h[0x38 / 4] + h[0x3C / 4], 0x1000); // data: offset, size; bss
    }
    return next;
}

// Builds the patch module for `ips` (in order) and the mods' code modules into `dir`\module.dll. `why` gets the reason
// on failure. `main_text`: the size of main's code, with the space behind it when a patch adds code there.
bool BuildModule(const std::vector<fs::path>& ips, const std::vector<Extra>& extra, u64 main_text, const fs::path& game_dir,
                 const fs::path& dir, std::string& why, NoCode& problem) {
    problem = NoCode::SdkMissing;
    const Sdk sdk = FindSdk();
    if (!sdk.Valid()) {
        why = "the setup's sdk folder was not found (set MUA3_SDK, or rebuild the game with the setup)";
        return false;
    }
    problem = NoCode::ToolsMissing;
    const Tools tools = FindTools();
    if (tools.vcvars.empty()) {
        why = "the C++ tools (Visual Studio Build Tools, as the setup uses) were not found";
        return false;
    }
    problem = NoCode::Failed;
    std::error_code ec;
    fs::create_directories(dir, ec);
    // the code images, made once from the install
    const fs::path nso = ModsDir() / ".exefs" / "nso";
    fs::create_directories(nso, ec);
    for (const NsoModule& m : kModules) {
        const fs::path bin = nso / (std::string(m.name) + ".bin");
        if (fs::exists(bin, ec))
            continue;
        auto img = loader::LoadNso(common::ReadFile(game_dir / "exefs" / m.name));
        if (!img) {
            why = "could not read " + (game_dir / "exefs" / m.name).string();
            return false;
        }
        common::WriteFile(bin, img->image);
    }
    const auto t0 = std::chrono::steady_clock::now();
    std::wstring args = Q(sdk.dir / "tools" / "recomp.exe") + L" " + Q(fs::absolute(dir));
    for (const NsoModule& m : kModules)
        args += L" " + Q(fs::absolute(nso / (std::string(m.name) + ".bin"))) + L" " + fs::u8path(m.base).wstring() + L" " +
                fs::u8path(std::string_view(m.name) == "main" ? fmt::format("{:x}", main_text) : m.size).wstring();
    for (size_t i = 0; i < extra.size(); i++) {
        const fs::path bin = dir / fmt::format("code{}.bin", i);
        common::WriteFile(bin, extra[i].image);
        args += L" " + Q(fs::absolute(bin)) + fs::u8path(fmt::format(" {:x} {:x}", extra[i].m.base, extra[i].text_size)).wstring();
    }
    for (auto& e : fs::directory_iterator(sdk.dir / "recomp", ec)) {
        const std::string n = U8(e.path().filename());
        if (n.rfind("prof", 0) == 0 && n.ends_with(".txt"))
            args += L" --profile " + Q(e.path());
        else if (n.rfind("missing", 0) == 0 && n.ends_with(".txt"))
            args += L" --missing " + Q(e.path());
    }
    args += L" --all 1 --sweep 1 --enter-all 1";
    for (const char* list : {"noopt", "skip", "nogm"})
        if (fs::exists(sdk.dir / "recomp" / (std::string(list) + ".txt"), ec))
            args += L" --" + fs::u8path(list).wstring() + L" " + Q(sdk.dir / "recomp" / (std::string(list) + ".txt"));
    for (const fs::path& p : ips)
        args += L" --ips " + Q(fs::absolute(p));
    args += L" --module module";
    for (const Extra& x : extra)
        args += fs::u8path(fmt::format(" --code-module {:x}", x.m.base)).wstring();
    LOG_INFO("Mods", "building the patch module for {} IPS file(s){}: recompiling the patched functions", ips.size(),
             extra.empty() ? "" : fmt::format(" and {} code module(s)", extra.size()));
    if (const int rc = RunHidden(args, dir / "generate.log", {}); rc != 0) {
        why = "recomp.exe failed (code " + std::to_string(rc) + "): see " + (dir / "generate.log").string();
        return false;
    }
    // compile and link: the setup's compiler (clang-cl when installed, else cl)
    const fs::path bat = dir / "build.bat";
    {
        std::ofstream b(bat);
        // (a short PATH: vcvars64.bat stops when the PC's is very long or has quotes in it)
        b << "@echo off\r\nchcp 65001 >nul 2>&1\r\nset \"PATH=%SystemRoot%\\System32;%SystemRoot%;%SystemRoot%\\System32\\Wbem\"\r\n";
        b << "call \"" << U8(tools.vcvars) << "\" >nul\r\ncd /d \"" << U8(fs::absolute(dir)) << "\"\r\n";
        // (the setup's flags for the game's code, launcher/game_builder.cpp kClangFlags / kCompileFlags)
        const char* const link = "link /nologo /DLL /OUT:module.tmp.dll module.obj";
        if (!tools.clang.empty()) // (a clang-cl without its own headers compiles, but does not link (#60): then cl)
            b << "\"" << U8(tools.clang) << "\" /c /nologo /O2 /GS- /EHsc /MT /std:c++20 /bigobj /utf-8 /DNDEBUG "
                 "-Wno-everything -msse4.2 -mfma -mpopcnt -mpclmul -ffp-contract=off -fno-strict-aliasing /I \""
              << U8(sdk.dir / "include") << "\" /Fomodule.obj module.cpp && " << link << " && exit /b 0\r\n";
        b << "cl /c /nologo /O2 /Ob3 /GS- /EHsc /MT /std:c++20 /permissive- /bigobj /utf-8 /DNDEBUG /I \""
              << U8(sdk.dir / "include") << "\" /Fomodule.obj module.cpp || exit /b 1\r\n";
        b << link << " || exit /b 2\r\n";
    }
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    if (const int rc = RunHidden(Q(fs::path(sys) / "cmd.exe") + L" /c \"" + Q(fs::absolute(bat)) + L"\"", dir / "compile.log", dir);
        rc != 0) {
        why = "compiling the patch module failed (code " + std::to_string(rc) + "): see " + (dir / "compile.log").string();
        return false;
    }
    fs::rename(dir / "module.tmp.dll", dir / "module.dll", ec);
    if (ec) {
        why = "could not write " + (dir / "module.dll").string();
        return false;
    }
    for (size_t i = 0; i < extra.size(); i++)
        fs::remove(dir / fmt::format("code{}.bin", i), ec);
    for (const char* junk : {"module.obj", "module.tmp.exp", "module.tmp.lib", "not_enterable.txt", "uncovered.txt",
                             "unresolved_br.txt"})
        fs::remove(dir / junk, ec);
    LOG_INFO("Mods", "patch module built in {:.0f} s",
             std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    return true;
}

// Loaded modules stay for the whole run (their code is in the native table).
struct LoadedModule {
    HMODULE dll = nullptr;
    const recomp::Table* table = nullptr;
};
recomp::ModuleApi g_api;

bool LoadModule(const fs::path& dll, LoadedModule& out, std::string& why) {
    out.dll = LoadLibraryW(fs::absolute(dll).c_str());
    if (!out.dll) {
        why = "could not load " + dll.string() + " (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    auto init = reinterpret_cast<recomp::ModuleInitFn>(GetProcAddress(out.dll, "RecompModuleInit"));
    auto table = reinterpret_cast<recomp::ModuleTableFn>(GetProcAddress(out.dll, "RecompModuleTable"));
    g_api = recomp::MakeModuleApi();
    if (!init || !table || !init(&g_api)) {
        why = dll.string() + " is not a patch module of this version";
        FreeLibrary(out.dll);
        out.dll = nullptr;
        return false;
    }
    out.table = table();
    return true;
}

struct Item {
    std::string mod;
    fs::path file;
    ips::Patch patch;
    std::vector<u8> bytes;
    size_t code = 0, data = 0, refused = 0;
};

// The names and symbols main's imports are linked by (.dynsym and .dynstr), as offsets in main; empty when not found.
// A patch there breaks the game's link to the system library: the import has no address and the game stops at boot
// (seen with a "Loose Files Reader" patch: nn::fs::OpenFile's name damaged).
std::pair<u64, u64> ImportTables(const core::Memory& mem, u64 base, u64 size) {
    const u64 mod0 = mem.Read<u32>(base + 4);
    if (mod0 + 8 > size || mem.Read<u32>(base + mod0) != 0x30444F4D) // "MOD0"
        return {};
    u64 symtab = 0, strtab = 0, strsz = 0;
    for (u64 p = mod0 + s64(s32(mem.Read<u32>(base + mod0 + 4))); p + 16 <= size; p += 16) {
        const s64 tag = mem.Read<s64>(base + p);
        const u64 val = mem.Read<u64>(base + p + 8);
        if (tag == 0)
            break;
        if (tag == 6)
            symtab = val;
        else if (tag == 5)
            strtab = val;
        else if (tag == 10)
            strsz = val;
    }
    if (!symtab || strtab <= symtab || strtab + strsz > size)
        return {};
    return {symtab, strtab + strsz};
}

} // namespace

namespace {

// Connects main's calls to the mods' modules before the game starts. rtld would do it at each function's first call,
// and that step does not keep x9 and up: Quick Ability Swap's patch puts a call in the middle of a function and hands
// its module x9. The slot gets the address, and its relocation becomes "none" (rtld wants every slot it still has to
// connect to start out alike).
int BindModuleCalls(core::Memory& mem, u64 base, u64 size, const std::vector<Extra>& extra) {
    const u64 mod0 = mem.Read<u32>(base + 4);
    u64 symtab = 0, strtab = 0, strsz = 0, jmprel = 0, pltrelsz = 0, other = 0;
    for (u64 p = mod0 + s64(s32(mem.Read<u32>(base + mod0 + 4))); p + 16 <= size; p += 16) {
        const u64 tag = mem.Read<u64>(base + p), val = mem.Read<u64>(base + p + 8);
        if (tag == 0)
            break;
        (tag == 6 ? symtab : tag == 5 ? strtab : tag == 10 ? strsz : tag == 23 ? jmprel : tag == 2 ? pltrelsz : other) = val;
    }
    if (!symtab || !strtab || !jmprel || jmprel > size || pltrelsz > size - jmprel)
        return 0;
    int n = 0;
    for (u64 r = jmprel; r + 24 <= jmprel + pltrelsz; r += 24) {
        const u64 slot = mem.Read<u64>(base + r), info = mem.Read<u64>(base + r + 8);
        const u64 sym = symtab + (info >> 32) * 24;
        if (u32(info) != 1026 || sym + 24 > size || slot + 8 > size) // R_AARCH64_JUMP_SLOT
            continue;
        const u32 name = mem.Read<u32>(base + sym);
        if (name >= strsz || strtab + name >= size)
            continue;
        const std::string s = mem.ReadString(base + strtab + name, 512);
        for (const Extra& x : extra) // (rtld takes the first module that has the name, too)
            if (const auto e = x.sym.export_at.find(s); e != x.sym.export_at.end()) {
                mem.Write<u64>(base + slot, x.m.base + e->second);
                mem.Write<u64>(base + r + 8, info & ~0xFFFFFFFFull); // (type 0: none)
                n++;
                break;
            }
    }
    return n;
}

// New characters and changed abilities for Slot Expansion: a folder the game itself never opens.
bool HasSlots(const Mod& m) {
    std::error_code ec;
    return !m.romfs.empty() && fs::is_directory(m.romfs / "SLOTS", ec);
}
// The patch is Slot Expansion's, whatever its folder is called: it changes the code of the hero select screen (the loops
// over the game's 52 heroes, main+0x615c58 and on). None of the other patches seen so far do.
bool IsSlotExpansion(const ips::Patch& p) {
    return std::any_of(p.records.begin(), p.records.end(),
                       [](const ips::Record& r) { return r.offset < 0x61e600 && r.offset + r.bytes.size() > 0x615c00; });
}

} // namespace

const std::vector<CodeModule>& CodeModules() { return g_code_modules; }

bool BuildRunning() {
    HANDLE h = OpenMutexW(SYNCHRONIZE, FALSE, BuildMutexName().c_str());
    if (h)
        CloseHandle(h);
    return h != nullptr;
}

void ApplyExefs(core::Memory& mem, cpu::CoreFactory& cpu, u64 base, u64 text_size, u64 image_size,
                std::span<const u8> build_id, const fs::path& game_dir) {
    std::vector<std::string> log;
    if (!Enabled()) {
        SetExefsResult({}, {});
        return;
    }
    std::vector<Mod> mods = Scan(false);
    std::string bid;
    for (u8 b : build_id)
        bid += fmt::format("{:02X}", b);
    const std::pair<u64, u64> imports = ImportTables(mem, base, image_size);
    g_code_modules.clear();
    // the mods' own code modules
    std::vector<Extra> extra;
    std::vector<std::pair<std::string, std::string>> left_out;
    {
        NsoSymbols game;
        std::vector<u8> image(size_t(image_size), 0);
        mem.ReadBlock(base, image.data(), image_size);
        ReadSymbols(image, game);
        for (Mod& m : mods) {
            if (!m.enabled || m.ips.empty())
                continue;
            for (const fs::path& f : m.modules) {
                Extra x;
                x.file_name = U8(f.filename());
                x.m.mod = m.name;
                x.m.name = x.file_name + " (" + m.name + ")";
                x.m.file = common::ReadFile(f);
                auto img = loader::LoadNso(x.m.file);
                if (!img || img->text_off != 0 || !ReadSymbols(img->image, x.sym)) {
                    left_out.emplace_back(m.name, "its code module exefs\\" + x.file_name + " can't be read");
                    break;
                }
                x.image = std::move(img->image);
                x.text_size = img->text_size;
                // Two mods with the same module: the console has room for one subsdk8, the later mod's. Where that one
                // also has everything the earlier one offers (another version of the same loader), it serves both.
                bool drop = false;
                for (size_t i = 0; i < extra.size() && !drop;) {
                    Extra& o = extra[i];
                    const bool shared = Upper(o.file_name) == Upper(x.file_name) ||
                                        std::any_of(o.sym.exports.begin(), o.sym.exports.end(),
                                                    [&](auto& s) { return x.sym.exports.count(s) != 0; });
                    if (o.m.mod == m.name || !shared) {
                        i++;
                        continue;
                    }
                    if (o.m.file == x.m.file) {
                        drop = true;
                        break;
                    }
                    if (std::includes(x.sym.exports.begin(), x.sym.exports.end(), o.sym.exports.begin(), o.sym.exports.end())) {
                        log.push_back(fmt::format("{} and {} both bring the code module {}: the one of {} is used (it is "
                                                  "lower in the list)", o.m.mod, m.name, x.file_name, m.name));
                        LOG_INFO("Mods", "{}", log.back());
                        extra.erase(extra.begin() + s64(i));
                        continue;
                    }
                    const std::string gone = o.m.mod;
                    left_out.emplace_back(gone, fmt::format("it can't be used together with {}: both bring a code module of "
                                                            "their own for the same job. Turn one of them off", m.name));
                    std::erase_if(extra, [&](const Extra& e) { return e.m.mod == gone; });
                    i = 0;
                }
                if (!drop)
                    extra.push_back(std::move(x));
            }
        }
        std::erase_if(extra, [&](const Extra& x) {
            return std::any_of(left_out.begin(), left_out.end(), [&](auto& l) { return l.first == x.m.mod; });
        });
    }
    auto is_left_out = [&](const std::string& mod) {
        return std::any_of(left_out.begin(), left_out.end(), [&](auto& l) { return l.first == mod; });
    };
    // Mods made for Slot Expansion stay out with it. When it is not loaded: new characters, and its hero select screen brought
    // by another mod (HERO SELECT in the menu never opens with that and without the code: seen in play). When it is off or
    // not there: only those with the screen; a SLOTS folder alone is never read then, and the rest of the mod works.
    std::vector<Item> items;
    std::vector<LeftOut> no_slots;
    auto leave_out_dependents = [&] {
        const Mod* slots = nullptr; // Slot Expansion: one that is on before one that is off
        for (const Mod& m : mods) {
            if (m.ips.empty() || !(Upper(m.name).find("SLOT EXPANSION") != std::string::npos ||
                                   std::any_of(items.begin(), items.end(), [&](const Item& it) {
                                       return it.mod == m.name && IsSlotExpansion(it.patch);
                                   }) || (!m.enabled && HasSlotScreens(m))))
                continue;
            if (m.enabled && !is_left_out(m.name))
                return;
            if (!slots || m.enabled)
                slots = &m;
        }
        LeftOut g{{}, slots ? NoCode::SlotsOff : NoCode::SlotsNotThere};
        for (const Mod& m : mods) {
            if (!m.enabled || is_left_out(m.name))
                continue;
            if (slots && slots->enabled) {
                if (HasSlots(m) || HasSlotScreens(m))
                    left_out.emplace_back(m.name, "it needs " + slots->name + ", which is not loaded");
            } else if (HasSlotScreens(m)) {
                left_out.emplace_back(m.name, slots ? "it uses the hero select screen of " + slots->name + ", which is off. Turn "
                                                      "that on, or this mod off"
                                                    : "it uses the hero select screen of Slot Expansion, which is not installed. "
                                                      "Install that too, or turn this mod off");
                g.mods.push_back(m.name);
            }
        }
        if (!g.mods.empty())
            no_slots.push_back(std::move(g));
    };
    auto tell = [&](LeftOut no_code) {
        const bool heroes = std::any_of(mods.begin(), mods.end(), [&](const Mod& m) { return is_left_out(m.name) && HasSlots(m); });
        std::vector<LeftOut> groups = no_slots;
        groups.insert(groups.begin(), std::move(no_code));
        TellLeftOut(groups, heroes, U8(ModsDir() / ".exefs" / "left_out_told.txt"));
    };
    // The names this patch gives main's imports that no code module exports: rtld would find nothing there.
    auto unknown_import = [&](const ips::Patch& p) {
        std::vector<u8> image(size_t(image_size), 0);
        mem.ReadBlock(base, image.data(), image_size);
        NsoSymbols before, after;
        ReadSymbols(image, before);
        for (const ips::Record& r : p.records)
            if (r.offset < imports.second && r.offset + r.bytes.size() <= image.size())
                std::memcpy(&image[size_t(r.offset)], r.bytes.data(), r.bytes.size());
        if (!ReadSymbols(image, after))
            return true;
        for (const std::string& n : after.imports)
            if (!before.imports.count(n) &&
                std::none_of(extra.begin(), extra.end(), [&](const Extra& x) { return x.sym.exports.count(n) != 0; }))
                return true;
        return false;
    };
    // Patches also add code in the unused rest of main's last code page (executable, like the code before it).
    const u64 code_end = common::AlignUp(text_size, 0x1000);
    u64 main_text = text_size;
    // every enabled mod's patches of this build of main, in load order
    for (Mod& m : mods) {
        if (!m.enabled || m.ips.empty() || is_left_out(m.name))
            continue;
        for (const fs::path& f : m.ips) {
            const std::string stem = Upper(U8(f.stem()));
            if (stem.size() < 16 || bid.rfind(stem.substr(0, std::min(stem.size(), bid.size())), 0) != 0) {
                log.push_back(fmt::format("{}: exefs\\{} is for another game version (build id {}; this game's is {}): "
                                          "skipped",
                                          m.name, U8(f.filename()), stem, bid.substr(0, 32)));
                LOG_WARN("Mods", "{}", log.back());
                continue;
            }
            Item it;
            it.mod = m.name;
            it.file = f;
            it.bytes = common::ReadFile(f);
            it.patch = ips::Parse(it.bytes);
            if (!it.patch.error.empty()) {
                log.push_back(fmt::format("{}: exefs\\{}: {}: skipped", m.name, U8(f.filename()), it.patch.error));
                LOG_WARN("Mods", "{}", log.back());
                continue;
            }
            // Renamed imports send the game's calls to a code module of the mod (exefs\subsdk8, ...). When the download
            // came without it the game's own functions are used, and the rest of the patch works.
            const bool renames = std::any_of(it.patch.records.begin(), it.patch.records.end(), [&](const ips::Record& r) {
                return r.offset < imports.second && r.offset + r.bytes.size() > imports.first;
            });
            if (renames && unknown_import(it.patch) && std::erase_if(it.patch.records, [&](const ips::Record& r) {
                    return r.offset < imports.second && r.offset + r.bytes.size() > imports.first;
                })) {
                log.push_back(fmt::format("{}: exefs\\{} replaces some of the game's system functions with a code module "
                                          "(subsdk file) the mod does not have: that part is left out", m.name, U8(f.filename())));
                LOG_WARN("Mods", "{}", log.back());
                if (it.patch.records.empty())
                    continue;
            }
            for (const ips::Record& r : it.patch.records) {
                if (ips::TouchesPortPatches(r.offset, r.bytes.size()))
                    it.refused++;
                else if (r.offset < code_end) {
                    it.code++;
                    if (r.offset + r.bytes.size() > text_size)
                        main_text = code_end;
                } else
                    it.data++;
            }
            items.push_back(std::move(it));
        }
    }
    // Mods keep code of their own in the game's free space: the zero words between its functions and the rest of the last
    // code page. With different code of two mods in the same place the hooks of one run into the code of the other, which
    // crashes the game, whichever is lower in the list. The code of one of them moves to free space nobody uses
    // (core/ips_move.h); where that can't be done safely, that mod stays out. A mod with a code module stays as it is (the
    // module may know the addresses), then Slot Expansion (the new characters need it), then the one lower in the list.
    // Changes of the game's own instructions are left to the overlap check below.
    {
        const ips::CodeImage img{[&](u64 a) { return mem.Read<u32>(base + a); }, text_size, code_end, base};
        auto patches_of = [&](const std::string& mod) {
            std::vector<ips::Patch*> out;
            for (Item& it : items)
                if (it.mod == mod)
                    out.push_back(&it.patch);
            return out;
        };
        auto has_module = [&](const std::string& mod) {
            return std::any_of(extra.begin(), extra.end(), [&](const Extra& x) { return x.m.mod == mod; });
        };
        std::vector<std::string> keep; // most wanted first
        std::set<u64> used;
        for (auto m = mods.rbegin(); m != mods.rend(); ++m)
            if (const auto p = patches_of(m->name); !p.empty()) {
                keep.push_back(m->name);
                for (const auto& [a, v] : ips::CodeWords(p, img))
                    used.insert(a);
            }
        std::stable_sort(keep.begin(), keep.end(), [&](const std::string& a, const std::string& b) {
            auto rank = [&](const std::string& n) {
                return has_module(n) ? 0 : Upper(n).find("SLOT EXPANSION") != std::string::npos ? 1 : 2;
            };
            return rank(a) < rank(b);
        });
        ips::Words taken;
        std::map<u64, std::string> taken_by;
        ips::Moved moved;
        for (const std::string& name : keep) {
            const auto patches = patches_of(name);
            ips::Words words = ips::CodeWords(patches, img);
            const auto clash = std::find_if(words.begin(), words.end(), [&](const auto& w) {
                const auto t = taken.find(w.first);
                return t != taken.end() && t->second != w.second && img.Free(w.first);
            });
            if (clash != words.end()) {
                const std::string other = taken_by.at(clash->first);
                std::string why = "it has a code module of its own";
                const auto n = has_module(name) ? std::nullopt : ips::MoveAside(patches, taken, used, moved, img, why);
                if (!n) {
                    log.push_back(fmt::format("{} and {} both put code of their own in the same free place of the game "
                                              "(main+{:#x}), and it can't be moved: {}", name, other, clash->first, why));
                    LOG_WARN("Mods", "{}", log.back());
                    left_out.emplace_back(name, fmt::format("it can't be used together with {}: both add code in the same "
                                                            "place. Turn one of them off or look for newer versions", other));
                    std::erase_if(items, [&](const Item& it) { return it.mod == name; });
                    continue;
                }
                log.push_back(fmt::format("{} and {} both put code of their own in the same free place of the game "
                                          "(main+{:#x}): {} piece(s) of {}'s code moved to unused space, both work",
                                          name, other, clash->first, *n, name));
                LOG_INFO("Mods", "{}", log.back());
                words = ips::CodeWords(patches, img);
            }
            for (const auto& [a, v] : words) // (a game instruction two mods change goes to the one lower in the list)
                if (taken.try_emplace(a, v).second)
                    taken_by.emplace(a, name);
        }
    }
    leave_out_dependents();
    std::erase_if(items, [&](const Item& it) { return is_left_out(it.mod); });
    for (const auto& [mod, reason] : left_out) {
        log.push_back(mod + ": not loaded: " + reason);
        LOG_ERROR("Mods", "{}", log.back());
    }
    // a module whose mod has no usable patch would never be called
    std::erase_if(extra, [&](const Extra& x) {
        return std::none_of(items.begin(), items.end(), [&](const Item& it) { return it.mod == x.m.mod; });
    });
    if (items.empty()) {
        tell({{}, NoCode::Failed});
        SetExefsResult({}, std::move(log), std::move(left_out));
        return;
    }
    if (!extra.empty()) {
        u64 at = GameModulesEnd(game_dir, base + image_size);
        for (Extra& x : extra) {
            x.m.base = at;
            at += x.image.size();
        }
    }
    // Two mods that send the same system function to modules of their own: where one's module hands on to the other's,
    // the game has to call the first of the chain, whichever mod is lower in the list, or that module never runs.
    if (!extra.empty()) {
        std::vector<u8> plain(size_t(image_size), 0);
        mem.ReadBlock(base, plain.data(), image_size);
        std::map<u64, std::pair<std::string, std::string>> named; // name offset -> new name, mod
        std::set<std::string> chained_mods;
        for (Item& it : items) {
            std::vector<u8> image = plain;
            for (const ips::Record& r : it.patch.records)
                if (r.offset < imports.second && r.offset + r.bytes.size() <= image.size())
                    std::memcpy(&image[size_t(r.offset)], r.bytes.data(), r.bytes.size());
            NsoSymbols before, after;
            if (!ReadSymbols(plain, before) || !ReadSymbols(image, after))
                continue;
            for (const auto& [at, name] : after.import_at) {
                const auto was = before.import_at.find(at);
                if (was == before.import_at.end() || was->second == name)
                    continue;
                auto [o, fresh] = named.try_emplace(at, name, it.mod);
                if (fresh || o->second.first == name)
                    continue;
                const auto& [first, first_mod] = o->second;
                const bool chained = std::any_of(extra.begin(), extra.end(), [&](const Extra& x) {
                    return x.sym.exports.count(first) != 0 && x.sym.imports.count(name) != 0;
                });
                if (!chained || first.size() != name.size()) {
                    o->second = {name, it.mod};
                    continue;
                }
                for (ips::Record& r : it.patch.records)
                    for (size_t k = 0; k < r.bytes.size(); k++)
                        if (r.offset + k >= at && r.offset + k < at + first.size())
                            r.bytes[k] = u8(first[size_t(r.offset + k - at)]);
                if (chained_mods.insert(first_mod + "|" + it.mod).second) {
                    log.push_back(fmt::format("{} and {} both take over the game's file functions: the code of {} runs "
                                              "first and hands on to the other", first_mod, it.mod, first_mod));
                    LOG_INFO("Mods", "{}", log.back());
                }
            }
        }
    }
    // overlaps between mods (the later one wins, as in RomFS). Bytes two mods write with the same value are no conflict
    // (a mod that has another one built in: Slot Expansion holds No ISO Lock's whole patch).
    {
        struct Owner {
            std::string mod;
            u8 value;
        };
        std::map<u64, Owner> owner; // byte -> mod, value
        std::set<std::string> said;
        std::map<std::string, std::pair<u64, u64>> same; // "A|B" -> bytes B writes as A did, bytes B writes in all
        std::map<std::string, u64> total;
        for (const Item& it : items)
            for (const ips::Record& r : it.patch.records)
                for (u64 a = r.offset; a < r.offset + r.bytes.size(); a++) {
                    const u8 b = r.bytes[size_t(a - r.offset)];
                    total[it.mod]++;
                    auto [o, fresh] = owner.try_emplace(a, Owner{it.mod, b});
                    if (fresh || o->second.mod == it.mod) {
                        o->second.value = b;
                        continue;
                    }
                    if (o->second.value == b) {
                        same[o->second.mod + "|" + it.mod].first++;
                    } else {
                        const std::string k = o->second.mod + "|" + it.mod;
                        if (said.insert(k).second) {
                            log.push_back(fmt::format("conflict: {} and {} patch the same code (main+{:#x}): {} wins",
                                                      o->second.mod, it.mod, a, it.mod));
                            LOG_WARN("Mods", "{}", log.back());
                        }
                    }
                    o->second = Owner{it.mod, b};
                }
        for (auto& [k, v] : same) {
            const std::string a = k.substr(0, k.find('|')), b = k.substr(k.find('|') + 1);
            const u64 n = v.first;
            if (n == total[a] || n == total[b]) { // one holds the other's whole patch
                const std::string& small = n == total[a] ? a : b;
                // (a mod that also has game files still does its work: two characters made with the same tool)
                const bool files = std::any_of(mods.begin(), mods.end(), [&](const Mod& m) { return m.name == small && !m.romfs.empty(); });
                log.push_back(fmt::format("{}: its code patch is already in {} (the same {} bytes){}", small, small == a ? b : a, n,
                                          files ? "" : ": it changes nothing more and can be turned off"));
            } else {
                log.push_back(fmt::format("{} and {} both make {} byte(s) of the same change: no conflict", a, b, n));
            }
            LOG_INFO("Mods", "{}", log.back());
        }
    }
    // code patches need the patch module of exactly this set of patches
    bool any_code = !extra.empty();
    u64 key = 0xcbf29ce484222325ull;
    const u32 v = recomp::kModuleApiVersion;
    key = Fnv(key, &v, sizeof(v));
    // The key is the patched code itself, not the list of files: new characters made with the same tool bring the same
    // patches, and one more of them (or the same mods in another order) needs no new build.
    std::vector<u8> merged; // the same as one IPS32 patch, for the module's build
    {
        std::map<u64, u8> code;
        for (const Item& it : items) {
            any_code |= it.code > 0;
            for (const ips::Record& r : it.patch.records)
                if (!ips::TouchesPortPatches(r.offset, r.bytes.size()))
                    for (size_t k = 0; k < r.bytes.size(); k++)
                        code[r.offset + k] = r.bytes[k];
        }
        std::vector<u8> flat;
        flat.reserve(code.size() * 5);
        for (const auto& [a, b] : code) {
            for (int s = 0; s < 32; s += 8)
                flat.push_back(u8(a >> s));
            flat.push_back(b);
        }
        key = Fnv(key, flat.data(), flat.size());
        if (main_text != text_size) // (modules from before the added code was translated are built again)
            key = Fnv(key, &main_text, sizeof(main_text));
        for (const Extra& x : extra) {
            key = Fnv(key, &x.m.base, sizeof(x.m.base));
            key = Fnv(key, x.image.data(), x.image.size());
        }
        merged = {'I', 'P', 'S', '3', '2'};
        for (auto a = code.begin(); a != code.end();) {
            std::vector<u8> run;
            const u32 file_off = u32(a->first + 0x100);
            for (u64 at = a->first; a != code.end() && a->first == at && run.size() < 0x8000; ++a, ++at)
                run.push_back(a->second);
            for (int s = 24; s >= 0; s -= 8)
                merged.push_back(u8(file_off >> s));
            merged.push_back(u8(run.size() >> 8));
            merged.push_back(u8(run.size()));
            merged.insert(merged.end(), run.begin(), run.end());
        }
        for (const char c : {'E', 'E', 'O', 'F'})
            merged.push_back(u8(c));
    }
    static std::vector<LoadedModule> loaded; // (kept for the whole run)
    bool code_ok = !any_code;
    std::string why;
    NoCode problem = NoCode::Failed;
    if (any_code) {
        const Sdk sdk = FindSdk(); // a new recomp.exe makes a new module
        std::error_code ec;
        if (sdk.Valid()) {
            const auto sz = fs::file_size(sdk.dir / "tools" / "recomp.exe", ec);
            key = Fnv(key, &sz, sizeof(sz));
        }
        const fs::path dir = ModsDir() / ".exefs" / fmt::format("{:016x}", key);
        LoadedModule l;
        // built when missing; one that this version can't load is built again, once
        for (int attempt = 0; attempt < 2 && !code_ok; attempt++) {
            bool built = false;
            if (!fs::exists(dir / "module.dll", ec)) {
                BuildLock lock;
                if (!fs::exists(dir / "module.dll", ec)) { // (another start may have built it meanwhile)
                    BuildNotice notice(false);
                    const fs::path patch = ModsDir() / ".exefs" / "patches.ips";
                    fs::create_directories(patch.parent_path(), ec);
                    common::WriteFile(patch, merged);
                    built = BuildModule({patch}, extra, main_text, game_dir, dir, why, problem);
                    if (!built) {
                        log.push_back("the code patches could not be built: " + why);
                        LOG_ERROR("Mods", "{}", log.back());
                        break;
                    }
                }
            }
            bool usable = LoadModule(dir / "module.dll", l, why);
            // (a recomp.exe from before code modules leaves them out of the module without a word)
            for (const Extra& x : extra)
                if (usable && std::none_of(l.table->funcs, l.table->funcs + l.table->num_funcs, [&](const auto& f) {
                        return f.fn && f.entry >= x.m.base && f.entry < x.m.base + x.text_size;
                    })) {
                    usable = false;
                    problem = NoCode::SdkMissing;
                    why = "the setup's sdk folder is of an older version that can't build code modules: update the port "
                          "with the setup";
                }
            if (usable) {
                loaded.push_back(l);
                code_ok = true;
                log.push_back(fmt::format("patch module {}: {} recompiled functions", U8(dir.filename()), l.table->num_funcs));
                break;
            }
            log.push_back("the patch module could not be loaded: " + why + (built ? "" : " (it is built again)"));
            LOG_ERROR("Mods", "{}", log.back());
            if (l.dll)
                FreeLibrary(std::exchange(l.dll, nullptr));
            fs::remove(dir / "module.dll", ec);
            if (built)
                break;
        }
    }
    // write the records; a set whose code could not be built leaves out the mods that change code
    std::map<std::string, int> patched;
    auto needs_code = [&](const Item& it) {
        return it.code || std::any_of(extra.begin(), extra.end(), [&](const Extra& x) { return x.m.mod == it.mod; });
    };
    for (const Item& it : items)
        if (needs_code(it) && !code_ok && std::none_of(left_out.begin(), left_out.end(), [&](auto& l) { return l.first == it.mod; })) {
            left_out.emplace_back(it.mod, "its code could not be built: " + why);
            LOG_ERROR("Mods", "{}: not loaded: {}", it.mod, left_out.back().second);
        }
    {
        std::vector<std::string> names; // those the code is missing for, and those that need them
        if (!code_ok) {
            const size_t before = left_out.size();
            leave_out_dependents();
            for (size_t i = before; i < left_out.size(); i++) {
                log.push_back(left_out[i].first + ": not loaded: " + left_out[i].second);
                LOG_ERROR("Mods", "{}", log.back());
            }
            for (const Mod& m : mods)
                if (is_left_out(m.name) && std::none_of(no_slots.begin(), no_slots.end(), [&](const LeftOut& g) {
                        return std::count(g.mods.begin(), g.mods.end(), m.name) != 0;
                    }))
                    names.push_back(m.name);
        }
        tell({std::move(names), problem});
    }
    for (Item& it : items) {
        if (std::any_of(left_out.begin(), left_out.end(), [&](auto& l) { return l.first == it.mod; })) {
            log.push_back(fmt::format("{}: exefs\\{} not applied: the mod is left out",
                                      it.mod, U8(it.file.filename())));
            continue;
        }
        size_t n = 0;
        for (const ips::Record& r : it.patch.records) {
            if (ips::TouchesPortPatches(r.offset, r.bytes.size()))
                continue;
            mem.WriteBlock(base + r.offset, r.bytes.data(), r.bytes.size());
            n++;
        }
        patched[it.mod] += int(n);
        // which recompiled functions the code records fall in (from the module's ranges)
        std::set<u64> funcs;
        if (code_ok && !loaded.empty())
            for (const ips::Record& r : it.patch.records) {
                const u64 a = base + r.offset;
                const recomp::Table& t = *loaded.back().table;
                for (u32 i = 0; i < t.num_funcs; i++)
                    for (u32 k = t.funcs[i].range_first; k < t.funcs[i].range_first + t.funcs[i].range_count; k++)
                        if (a < t.ranges[k].end && t.ranges[k].start < a + r.bytes.size())
                            funcs.insert(t.funcs[i].entry);
            }
        std::string fl;
        for (u64 f : funcs)
            fl += fmt::format("{}{:#x}", fl.empty() ? "" : " ", f);
        log.push_back(fmt::format("{}: exefs\\{}: {} records written ({} code, {} data{}){}{}", it.mod,
                                  U8(it.file.filename()), n, it.code, it.data,
                                  it.refused ? fmt::format(", {} refused: they touch the port's own patches", it.refused) : "",
                                  funcs.empty() ? "" : "; functions: ", fl));
        LOG_INFO("Mods", "{}", log.back());
    }
    if (code_ok && !extra.empty())
        LOG_INFO("Mods", "{} of the game's system calls go to the mods' code modules", BindModuleCalls(mem, base, image_size, extra));
    if (code_ok)
        for (Extra& x : extra) {
            log.push_back(fmt::format("{}: code module {} loaded at {:#x}", x.m.mod, x.file_name, x.m.base));
            LOG_INFO("Mods", "{}", log.back());
            g_code_modules.push_back(std::move(x.m));
        }
    if (code_ok && !loaded.empty())
        cpu.AddPatchModule(loaded.back().table, "patch module");
    for (Mod& m : mods)
        if (auto p = patched.find(m.name); p != patched.end())
            m.patched = p->second;
    SetExefsResult(std::move(mods), std::move(log), std::move(left_out));
}

} // namespace hle::mods
