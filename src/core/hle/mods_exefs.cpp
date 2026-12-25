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
#include "core/hle/mods_exefs.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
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

// Builds the patch module for `ips` (in order) into `dir`\module.dll. `why` gets the reason on failure.
bool BuildModule(const std::vector<fs::path>& ips, const fs::path& game_dir, const fs::path& dir, std::string& why) {
    const Sdk sdk = FindSdk();
    if (!sdk.Valid()) {
        why = "the setup's sdk folder was not found (set MUA3_SDK, or rebuild the game with the setup)";
        return false;
    }
    const Tools tools = FindTools();
    if (tools.vcvars.empty()) {
        why = "the C++ tools (Visual Studio Build Tools, as the setup uses) were not found";
        return false;
    }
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
                fs::u8path(m.size).wstring();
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
    LOG_INFO("Mods", "building the patch module for {} IPS file(s): recompiling the patched functions", ips.size());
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
    // every enabled mod's patches of this build of main, in load order
    std::vector<Item> items;
    for (Mod& m : mods) {
        if (!m.enabled || m.ips.empty())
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
            // Renamed imports send the game's calls to a code module of the mod (exefs\subsdk8, ...), which can't run
            // here. Without the new names the game's own functions are used, and the rest of the patch works.
            if (std::erase_if(it.patch.records, [&](const ips::Record& r) {
                    return r.offset < imports.second && r.offset + r.bytes.size() > imports.first;
                })) {
                log.push_back(fmt::format("{}: exefs\\{} replaces some of the game's system functions with a code module "
                                          "that can't run here: that part is left out", m.name, U8(f.filename())));
                LOG_WARN("Mods", "{}", log.back());
                if (it.patch.records.empty())
                    continue;
            }
            for (const ips::Record& r : it.patch.records) {
                if (ips::TouchesPortPatches(r.offset, r.bytes.size()))
                    it.refused++;
                else if (r.offset < text_size)
                    it.code++;
                else
                    it.data++;
            }
            items.push_back(std::move(it));
        }
    }
    if (items.empty()) {
        SetExefsResult({}, std::move(log));
        return;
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
    bool any_code = false;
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
                    built = BuildModule({patch}, game_dir, dir, why);
                    if (!built) {
                        log.push_back("the code patches could not be built: " + why);
                        LOG_ERROR("Mods", "{}", log.back());
                        break;
                    }
                }
            }
            if (LoadModule(dir / "module.dll", l, why)) {
                loaded.push_back(l);
                code_ok = true;
                log.push_back(fmt::format("patch module {}: {} recompiled functions", U8(dir.filename()), l.table->num_funcs));
                break;
            }
            log.push_back("the patch module could not be loaded: " + why + (built ? "" : " (it is built again)"));
            LOG_ERROR("Mods", "{}", log.back());
            fs::remove(dir / "module.dll", ec);
            if (built)
                break;
        }
    }
    // write the records; a set whose code could not be built leaves out the mods that change code
    std::map<std::string, int> patched;
    std::vector<std::pair<std::string, std::string>> left_out;
    for (const Item& it : items)
        if (it.code && !code_ok && std::none_of(left_out.begin(), left_out.end(), [&](auto& l) { return l.first == it.mod; })) {
            left_out.emplace_back(it.mod, why);
            LOG_ERROR("Mods", "{}: not loaded, its code patch could not be built: {}", it.mod, why);
        }
    for (Item& it : items) {
        if (std::any_of(left_out.begin(), left_out.end(), [&](auto& l) { return l.first == it.mod; })) {
            log.push_back(fmt::format("{}: exefs\\{} not applied (its code patches could not be built): the mod is left out",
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
    if (code_ok && !loaded.empty())
        cpu.AddPatchModule(loaded.back().table, "patch module");
    for (Mod& m : mods)
        if (auto p = patched.find(m.name); p != patched.end())
            m.patched = p->second;
    SetExefsResult(std::move(mods), std::move(log), std::move(left_out));
}

} // namespace hle::mods
