// Mods: finding mod folders, mods\order.txt and mods\mods.log. The merge itself is in services/fs.cpp.
#include "core/hle/mods.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <set>
#include <unordered_map>


namespace hle::mods {
namespace {

constexpr const char* kOrderFile = "order.txt";
constexpr const char* kLogFile = "mods.log";
// MUA3's RomFS top-level folders: a mod folder holding any of them is a bare RomFS
constexpr const char* kTopDirs[] = {"ACTION", "AI",     "DATA",  "EVENT",        "Effect", "FONT", "MOVIE",
                                    "SCENARIO", "SHADER", "SOUND", "STAGE", "STAGE_GADGET", "UI",
                                    "SLOTS"}; // (SLOTS: Slot Expansion's, new characters)

std::string Lower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z')
            c = char(c - 'A' + 'a');
    return s;
}
bool IEq(const std::string& a, const std::string& b) { return Lower(a) == Lower(b); }

std::string U8(const fs::path& p) {
    const auto s = p.u8string();
    return std::string(s.begin(), s.end());
}

std::vector<fs::path> SubDirs(const fs::path& dir) {
    std::vector<fs::path> out;
    std::error_code ec;
    for (auto& e : fs::directory_iterator(dir, ec))
        if (e.is_directory(ec))
            out.push_back(e.path());
    std::sort(out.begin(), out.end());
    return out;
}

// the child folder of `dir` named `name`, any case; empty when there is none
fs::path Child(const fs::path& dir, const std::string& name) {
    if (dir.empty())
        return {};
    for (const fs::path& d : SubDirs(dir))
        if (IEq(U8(d.filename()), name))
            return d;
    return {};
}

void NoteUnsupported(const fs::path& base, Mod& m) {
    std::error_code ec;
    // exefs: IPS patches of main (<build id>.ips) and the mod's own code modules (subsdk0..9) are supported
    // (core/hle/mods_exefs.cpp); anything else there is not
    if (const fs::path ex = Child(base, "exefs"); !ex.empty())
        for (auto& e : fs::directory_iterator(ex, ec)) {
            if (!e.is_regular_file(ec))
                continue;
            const std::string ext = Lower(U8(e.path().extension()));
            if (ext == ".ips")
                m.ips.push_back(e.path());
            else if (ext == ".pchtxt")
                m.unsupported.push_back("exefs\\" + U8(e.path().filename()) + " (text patch: not supported, IPS is)");
            else if (Lower(U8(e.path().filename())).starts_with("subsdk"))
                m.modules.push_back(e.path());
            else
                m.unsupported.push_back("exefs\\" + U8(e.path().filename()) + " (replacing the game's code files is not "
                                        "possible: it is recompiled ahead of time)");
        }
    std::sort(m.ips.begin(), m.ips.end());
    std::sort(m.modules.begin(), m.modules.end());
    if (!Child(base, "cheats").empty())
        m.unsupported.push_back("cheats (not supported)");
    for (auto& e : fs::directory_iterator(base, ec)) {
        const std::string ext = Lower(U8(e.path().extension()));
        if (ext == ".pchtxt")
            m.unsupported.push_back(U8(e.path().filename()) + " (text patch: not supported, IPS is)");
    }
}

// A modded Switch keeps code patches apart from the game files: atmosphere\exefs_patches\<any name>\<build id>.ips,
// one folder per patch (a Character Creator mod saved "for Switch" has one for each character in it).
void AddExefsPatches(const fs::path& dir, Mod& m) {
    std::error_code ec;
    for (const fs::path& base : {Child(dir, "atmosphere"), dir})
        for (const fs::path& p : SubDirs(Child(base, "exefs_patches")))
            for (auto& e : fs::directory_iterator(p, ec))
                if (e.is_regular_file(ec) && Lower(U8(e.path().extension())) == ".ips")
                    m.ips.push_back(e.path());
}

// Finds the RomFS folder of mod folder `dir` (see mods.h for the layouts). `depth`: a mod zip often extracts into
// one more folder level, which is looked through once.
bool FindRomfs(const fs::path& dir, Mod& m, const std::string& prefix = {}, int depth = 0) {
    struct Try {
        fs::path base;
        const char* layout;
    };
    const fs::path tid = Child(dir, kTitleId);
    const Try tries[] = {
        {dir, "romfs"},
        {tid, "010060700AC50000\\romfs"},
        {Child(Child(Child(dir, "atmosphere"), "contents"), kTitleId), "atmosphere\\contents\\010060700AC50000\\romfs"},
        {Child(Child(dir, "contents"), kTitleId), "contents\\010060700AC50000\\romfs"},
    };
    for (const Try& t : tries) {
        if (t.base.empty())
            continue;
        if (fs::path r = Child(t.base, "romfs"); !r.empty()) {
            m.romfs = r, m.layout = prefix + t.layout;
            NoteUnsupported(t.base, m);
            AddExefsPatches(dir, m);
            return true;
        }
        if (!Child(t.base, "exefs").empty()) { // code patches only
            NoteUnsupported(t.base, m);
            if (!m.ips.empty()) {
                std::string l = t.layout;
                m.layout = prefix + l.replace(l.size() - 5, 5, "exefs");
                return true;
            }
        }
    }
    if (AddExefsPatches(dir, m); !m.ips.empty()) {
        m.layout = prefix + "exefs_patches";
        return true;
    }
    for (const char* top : kTopDirs)
        if (!Child(dir, top).empty()) {
            m.romfs = dir, m.layout = prefix + "RomFS folders";
            NoteUnsupported(dir, m);
            return true;
        }
    for (const Try& t : tries) // no RomFS part, but maybe cheats to tell the player about (exefs: noted above)
        if (!t.base.empty() && Child(t.base, "exefs").empty())
            NoteUnsupported(t.base, m);
    if (depth == 0) {
        const auto subs = SubDirs(dir);
        if (subs.size() == 1 && m.unsupported.empty())
            return FindRomfs(subs[0], m, prefix + U8(subs[0].filename()) + "\\", 1);
    }
    return false;
}

struct OrderLine {
    std::string name;
    bool enabled = true;
};

std::vector<OrderLine> ReadOrder(const fs::path& dir, bool* exists) {
    std::vector<OrderLine> out;
    std::ifstream f(dir / kOrderFile);
    *exists = bool(f);
    std::string line;
    bool first = true;
    while (std::getline(f, line)) {
        if (first && line.size() >= 3 && line.compare(0, 3, "\xEF\xBB\xBF") == 0) // UTF-8 BOM (Notepad)
            line.erase(0, 3);
        first = false;
        auto trim = [](std::string& s) {
            while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
                s.pop_back();
            size_t i = 0;
            while (i < s.size() && (s[i] == ' ' || s[i] == '\t'))
                i++;
            s.erase(0, i);
        };
        trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';')
            continue;
        OrderLine o;
        if (line[0] == '-' || line[0] == '+') {
            o.enabled = line[0] == '+';
            line.erase(0, 1);
            trim(line);
        }
        o.name = line;
        if (!o.name.empty())
            out.push_back(o);
    }
    return out;
}

std::mutex g_mutex;
std::vector<Mod> g_loaded;
std::vector<Mod> g_exefs_loaded;    // mods whose IPS patches this launch applied
std::vector<std::string> g_exefs_lines; // the exefs layer's part of mods.log
std::vector<std::pair<std::string, std::string>> g_left_out; // mods whose code could not be built -> why
bool g_launch_enabled = false, g_launch_set = false;

} // namespace

fs::path ModsDir() {
    // MUA3_MODS_DIR: another mods folder (tests point a shared test install at their own, leaving its mods\ empty)
    if (const char* d = std::getenv("MUA3_MODS_DIR"); d && *d)
        return fs::u8path(d);
    return "mods";
}

void EnsureFolder(const fs::path& dir) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path readme = dir / "README.txt";
    if (fs::exists(readme, ec))
        return;
    std::ofstream f(readme, std::ios::binary);
    f << "MUA3 mods\r\n"
         "=========\r\n"
         "\r\n"
         "Put each mod in its own folder here; the folder name is the mod's name. Mods made for the Switch version\r\n"
         "(retextures, data and UI files: \"romfs\" / LayeredFS mods) work as they come, in any of these layouts:\r\n"
         "\r\n"
         "  mods\\<Mod name>\\romfs\\...                                    (Yuzu / Ryujinx mod folders)\r\n"
         "  mods\\<Mod name>\\010060700AC50000\\romfs\\...                   (most mod downloads)\r\n"
         "  mods\\<Mod name>\\atmosphere\\contents\\010060700AC50000\\romfs\\... (a modded Switch's SD card)\r\n"
         "  mods\\<Mod name>\\DATA\\, UI\\, ACTION\\, ...                      (the game's own folders)\r\n"
         "  mods\\010060700AC50000\\<Mod name>\\romfs\\...                   (a whole emulator mods folder)\r\n"
         "\r\n"
         "Then start the game. Mods are read when the game starts: restart it after changing them.\r\n"
         "\r\n"
         "order.txt   the load order: one mod per line, mods lower in the list win when two change the same file.\r\n"
         "            A '-' in front of a name turns that mod off. New mod folders are added at the bottom.\r\n"
         "mods.log    what each mod replaced and added at the last start, conflicts, and parts that cannot work.\r\n"
         "\r\n"
         "Code patches: exefs\\<build id>.ips files (next to romfs\\) work. The first start with a new set of them\r\n"
         "builds their code (about a minute; needs the C++ tools the setup used), and so do the code modules some\r\n"
         "mods bring (exefs\\subsdk0 to subsdk9). .pchtxt patches, other exefs files and cheats cannot work here.\r\n"
         "All mods off at once: [mods] enabled=0 in mua3.ini.\r\n"
         "More: https://github.com/KaikoClanworth1/mua3-native/blob/master/docs/mods.md\r\n";
}

bool IsGameFolder(const std::string& name) {
    return std::any_of(std::begin(kTopDirs), std::end(kTopDirs), [&](const char* t) { return IEq(name, t); });
}

// Enabled(): mods_enabled.cpp (it reads the running game's settings; MUA3Setup compiles this file without them)

std::vector<Mod> Scan(bool update_order, const fs::path& dir) {
    std::error_code ec;
    if (update_order)
        fs::create_directories(dir, ec);
    // every mod folder
    std::vector<Mod> found;
    for (const fs::path& d : SubDirs(dir)) {
        const std::string name = U8(d.filename());
        if (name.empty() || name[0] == '.')
            continue;
        if (IEq(name, kTitleId)) { // an emulator's load\<title id> folder: one mod per subfolder
            for (const fs::path& s : SubDirs(d)) {
                Mod m;
                m.name = U8(s.filename());
                m.folder = s;
                FindRomfs(s, m, U8(d.filename()) + "\\" + m.name + "\\");
                found.push_back(std::move(m));
            }
            continue;
        }
        Mod m;
        m.name = name;
        m.folder = d;
        FindRomfs(d, m);
        found.push_back(std::move(m));
    }
    for (Mod& m : found)
        if (m.ips.empty() && !m.modules.empty()) { // nothing in the game would call them
            for (const fs::path& p : m.modules)
                m.unsupported.push_back("exefs\\" + U8(p.filename()) + " (a code module without its code patch: the "
                                        "download's exefs folder must also hold E853C44FDF18B88F435925BA22EAD115.ips)");
            m.modules.clear();
        }
    // in order.txt's order
    bool exists = false;
    const auto order = ReadOrder(dir, &exists);
    std::vector<Mod> out;
    std::set<std::string> taken;
    bool changed = !exists;
    for (const OrderLine& o : order) {
        auto it = std::find_if(found.begin(), found.end(), [&](const Mod& m) { return IEq(m.name, o.name); });
        if (it == found.end() || taken.count(Lower(o.name))) {
            changed = true; // gone (or listed twice)
            continue;
        }
        taken.insert(Lower(o.name));
        it->enabled = o.enabled;
        out.push_back(*it);
    }
    std::vector<Mod> added;
    for (const Mod& m : found)
        if (!taken.count(Lower(m.name)) && taken.insert(Lower(m.name)).second)
            added.push_back(m);
    std::sort(added.begin(), added.end(), [](const Mod& a, const Mod& b) { return Lower(a.name) < Lower(b.name); });
    changed |= !added.empty();
    out.insert(out.end(), added.begin(), added.end());
    if (update_order && changed)
        SaveOrder(out, dir);
    {
        std::lock_guard lk(g_mutex);
        for (const auto& [name, why] : g_left_out)
            for (Mod& m : out)
                if (IEq(m.name, name))
                    m.left_out = why, m.romfs.clear();
    }
    return out;
}

bool SaveOrder(const std::vector<Mod>& mods, const fs::path& dir) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path path = dir / kOrderFile, tmp = dir / "order.txt.tmp";
    {
        std::ofstream f(tmp, std::ios::binary);
        f << "# MUA3 mods, in load order: mods lower in the list win when two change the same file.\r\n"
             "# A '-' in front of a name turns that mod off. New mod folders are added at the bottom.\r\n"
             "# Changes apply the next time the game starts. See docs/mods.md.\r\n";
        for (const Mod& m : mods)
            f << (m.enabled ? "" : "-") << m.name << "\r\n";
        if (!f)
            return false;
    }
    fs::rename(tmp, path, ec);
    return !ec;
}

fs::path ResolveLoose(const fs::path& game_dir, std::string_view rel, bool mods_enabled) {
    const fs::path r = fs::u8path(std::string(rel));
    if (mods_enabled) {
        const auto mods = Scan(false);
        std::error_code ec;
        for (auto it = mods.rbegin(); it != mods.rend(); ++it) // later mods win
            if (it->enabled && !it->romfs.empty() && fs::is_regular_file(it->romfs / r, ec))
                return it->romfs / r;
    }
    return game_dir / "romfs" / r;
}

std::vector<Mod> Loaded() {
    std::lock_guard lk(g_mutex);
    std::vector<Mod> out = g_loaded;
    for (const Mod& e : g_exefs_loaded) { // the IPS part: merged into the mod's entry (or its own for exefs-only)
        auto it = std::find_if(out.begin(), out.end(), [&](const Mod& m) { return IEq(m.name, e.name); });
        if (it == out.end()) {
            out.push_back(e);
            out.back().loaded = true;
        } else
            it->patched = e.patched;
    }
    return out;
}

void SetExefsResult(std::vector<Mod> mods, std::vector<std::string> lines,
                    std::vector<std::pair<std::string, std::string>> left_out) {
    std::lock_guard lk(g_mutex);
    g_left_out = std::move(left_out);
    g_exefs_loaded.clear();
    for (Mod& m : mods)
        if (m.patched > 0)
            g_exefs_loaded.push_back(std::move(m));
    g_exefs_lines = std::move(lines);
}

bool ChangedSinceLaunch() {
    std::vector<std::string> now, then;
    bool launch_enabled;
    {
        std::lock_guard lk(g_mutex);
        if (!g_launch_set)
            return false;
        launch_enabled = g_launch_enabled;
        for (const Mod& m : g_loaded)
            then.push_back(Lower(m.name));
        for (const Mod& m : g_exefs_loaded)
            then.push_back(Lower(m.name) + "|exefs");
    }
    if (Enabled() != launch_enabled)
        return true;
    if (!launch_enabled)
        return false;
    for (const Mod& m : Scan(false)) {
        if (m.enabled && !m.romfs.empty())
            now.push_back(Lower(m.name));
        if (m.enabled && !m.ips.empty())
            now.push_back(Lower(m.name) + "|exefs");
    }
    std::sort(now.begin(), now.end());
    std::sort(then.begin(), then.end());
    return now != then;
}

void SetLoaded(std::vector<Mod> mods) {
    std::lock_guard lk(g_mutex);
    g_loaded.clear();
    for (Mod& m : mods)
        if (m.loaded)
            g_loaded.push_back(std::move(m));
    g_launch_enabled = Enabled();
    g_launch_set = true;
}

bool HasSlotScreens(const Mod& m) {
    if (m.romfs.empty())
        return false;
    const auto has = [](const fs::path& p, std::string_view text) {
        std::ifstream f(p, std::ios::binary);
        const std::string d((std::istreambuf_iterator<char>(f)), {});
        return d.find(text) != std::string::npos;
    };
    const fs::path ui = m.romfs / "UI" / "screenlayout", base = ui / "05_chara_select_A_base";
    for (const char* f : {"_pane_name.bin", "_texture_name.bin", ".kscl", ".kslt"})
        if (has(base / (std::string("05_chara_select_A_base") + f), "zpage_Z"))
            return true;
    if (has(ui / "81_chara_still" / "81_chara_still_ext_texture_name.bin", "still_slot_"))
        return true;
    std::ifstream f(m.romfs / "DATA" / "DataCharacterSelectStillFormation.bin", std::ios::binary);
    unsigned char h[8] = {}; // u32 0, u32 number of heroes
    return f.read(reinterpret_cast<char*>(h), sizeof(h)) && (h[4] | h[5] << 8 | h[6] << 16 | h[7] << 24) > 52;
}

std::vector<std::string> Needs(const std::vector<Mod>& mods, const Mod& m) {
    std::vector<std::string> out;
    // New characters (Nova, Character Creator heroes) are a SLOTS\<n> folder, a folder the game does not have: only
    // TheChrisYouKnow's Slot Expansion mod (its code patch) reads it. Without it they are never seen.
    if (!m.romfs.empty() && !Child(m.romfs, "SLOTS").empty()) {
        const bool self = Lower(m.name).find("slot expansion") != std::string::npos;
        auto it = std::find_if(mods.begin(), mods.end(), [](const Mod& o) {
            return Lower(o.name).find("slot expansion") != std::string::npos && !o.ips.empty();
        });
        // (the Character Creator saves changed abilities of the game's own heroes there too: abilities.bin)
        bool character = false;
        std::error_code ec;
        for (const fs::path& s : SubDirs(Child(m.romfs, "SLOTS")))
            for (auto& e : fs::directory_iterator(s, ec))
                character |= Lower(U8(e.path().filename())) == "character.bin";
        const std::string what = character ? "adds a new character" : "changes heroes' abilities";
        if (!self && it == mods.end())
            out.push_back("the Slot Expansion mod: this mod " + what + " through it (a SLOTS folder), which only works "
                          "with Slot Expansion installed and on. Add it too");
        else if (!self && !it->enabled)
            out.push_back("the Slot Expansion mod, which is off: this mod " + what + " through it (a SLOTS folder), "
                          "which only works with Slot Expansion on. Turn it on");
    }
    if (out.empty() && m.ips.empty() && HasSlotScreens(m)) {
        auto it = std::find_if(mods.begin(), mods.end(), [](const Mod& o) {
            return !o.ips.empty() && (Lower(o.name).find("slot expansion") != std::string::npos || HasSlotScreens(o));
        });
        if (it == mods.end())
            out.push_back("the Slot Expansion mod: this mod brings its hero select screen, which only works with Slot Expansion "
                          "installed and on. Add it too, or turn this mod off");
        else if (!it->enabled)
            out.push_back("the Slot Expansion mod, which is off: this mod brings its hero select screen, which only works with "
                          "Slot Expansion on. Turn it on, or turn this mod off");
    }
    return out;
}

void WriteLog(const std::vector<Mod>& mods, const std::vector<std::string>& lines) {
    std::ofstream f(ModsDir() / kLogFile, std::ios::binary);
    if (!f)
        return;
    f << "MUA3 mods loaded at the last launch (mods\\order.txt order; later mods win)\r\n\r\n";
    for (const Mod& m : mods) {
        f << (m.enabled ? "[on]  " : "[off] ") << m.name;
        if (!m.HasFiles())
            f << ": no game files found (expected romfs\\, exefs\\, 010060700AC50000\\romfs\\ or game folders like "
                 "DATA\\)";
        else if (m.enabled && !m.left_out.empty())
            f << ": NOT LOADED: " << m.left_out;
        else if (m.enabled && !m.romfs.empty())
            f << ": " << m.overrides << " replaced, " << m.addons << " added (" << m.layout << ")";
        else if (m.enabled)
            f << " (" << m.layout << ")";
        f << "\r\n";
        for (const std::string& u : m.unsupported)
            f << "      not supported: " << u << "\r\n";
        if (m.enabled)
            for (const std::string& n : Needs(mods, m))
                f << "      needs: " << n << "\r\n";
    }
    f << "\r\n";
    std::vector<std::string> exefs;
    {
        std::lock_guard lk(g_mutex);
        exefs = g_exefs_lines;
    }
    if (!exefs.empty()) {
        f << "Code patches (exefs):\r\n";
        for (const std::string& l : exefs)
            f << "  " << l << "\r\n";
        f << "\r\n";
    }
    for (const std::string& l : lines)
        f << l << "\r\n";
}

} // namespace hle::mods
