// The launcher's MODS page, native side: the game's own mod finder and order.txt code (core/hle/mods.cpp), so the
// list shows exactly what the game will load. Called from io.github.kaikoclanworth1.mua3.Native. `files` is the
// app's own folder (the game's working directory); mods are in files/mods.
#include <jni.h>

#include <algorithm>
#include <string>
#include <vector>

#include "common/common.h"
#include "core/hle/mods.h"

namespace {

std::string Str(JNIEnv* env, jstring s) {
    if (!s)
        return {};
    const char* c = env->GetStringUTFChars(s, nullptr);
    std::string out = c ? c : "";
    if (c)
        env->ReleaseStringUTFChars(s, c);
    return out;
}

// (file names from a zip can hold bytes that are not the UTF-8 Java wants: those become '?')
jstring Out(JNIEnv* env, std::string s) {
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        const size_t n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : 0; // (4-byte forms are not Java's UTF-8)
        bool ok = n != 0 && i + n <= s.size();
        for (size_t k = 1; ok && k < n; k++)
            ok = (static_cast<unsigned char>(s[i + k]) >> 6) == 2;
        if (!ok) {
            s[i] = '?';
            i++;
        } else {
            i += n;
        }
    }
    return env->NewStringUTF(s.c_str());
}

std::string Lower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z')
            c = char(c + 32);
    return s;
}

std::string U8(const fs::path& p) {
    const auto s = p.u8string();
    return std::string(s.begin(), s.end());
}

fs::path ModsDir(const std::string& files) { return fs::path(files) / "mods"; }

std::string Clean(std::string s) {
    for (char& c : s)
        if (c == '\t' || c == '\n' || c == '\r')
            c = ' ';
    return s;
}

// What a mod holds and what of it cannot work, as one line for the list.
std::string Describe(const std::vector<hle::mods::Mod>& all, const hle::mods::Mod& m) {
    std::string s;
    auto add = [&](const std::string& t) { s += (s.empty() ? "" : "  ·  ") + t; };
    if (!m.romfs.empty())
        add("game files");
    if (!m.ips.empty())
        add("code patch");
    if (!m.HasFiles())
        add("nothing this port can load");
    for (const std::string& u : m.unsupported)
        add("not loaded: " + u);
    for (const std::string& n : hle::mods::Needs(all, m))
        add(n);
    return Clean(s);
}

} // namespace

extern "C" {

// Whether a custom graphics driver can be loaded: the loader library is not part of this build yet.
JNIEXPORT jboolean JNICALL Java_io_github_kaikoclanworth1_mua3_Native_driverLoader(JNIEnv*, jclass) {
#ifdef MUA3_DRIVER_LOADER
    return JNI_TRUE;
#else
    return JNI_FALSE;
#endif
}

// One line per mod in load order: "name<TAB>1 or 0 (on)<TAB>1 or 0 (has something to load)<TAB>what it is".
JNIEXPORT jstring JNICALL Java_io_github_kaikoclanworth1_mua3_Native_modList(JNIEnv* env, jclass, jstring files) {
    std::string out;
    try {
        const fs::path dir = ModsDir(Str(env, files));
        hle::mods::EnsureFolder(dir);
        const std::vector<hle::mods::Mod> mods = hle::mods::Scan(true, dir);
        for (const hle::mods::Mod& m : mods)
            out += fmt::format("{}\t{}\t{}\t{}\n", Clean(m.name), m.enabled ? 1 : 0, m.HasFiles() ? 1 : 0, Describe(mods, m));
    } catch (const std::exception& e) {
        LOG_WARN("Mods", "list: {}", e.what());
    }
    return Out(env, out);
}

// Turns one mod on or off, or moves it in the load order (move: -1 up, 1 down, 0 stay). False: not found or not saved.
JNIEXPORT jboolean JNICALL Java_io_github_kaikoclanworth1_mua3_Native_modSet(JNIEnv* env, jclass, jstring files, jstring name, jboolean on,
                                                                            jint move) {
    try {
        const fs::path dir = ModsDir(Str(env, files));
        const std::string want = Str(env, name);
        std::vector<hle::mods::Mod> mods = hle::mods::Scan(true, dir);
        auto it = std::find_if(mods.begin(), mods.end(), [&](const hle::mods::Mod& m) { return m.name == want; });
        if (it == mods.end())
            return JNI_FALSE;
        it->enabled = on == JNI_TRUE;
        const auto i = it - mods.begin();
        if (move < 0 && i > 0)
            std::swap(mods[size_t(i)], mods[size_t(i - 1)]);
        else if (move > 0 && size_t(i) + 1 < mods.size())
            std::swap(mods[size_t(i)], mods[size_t(i + 1)]);
        return hle::mods::SaveOrder(mods, dir) ? JNI_TRUE : JNI_FALSE;
    } catch (const std::exception& e) {
        LOG_WARN("Mods", "set: {}", e.what());
        return JNI_FALSE;
    }
}

// Deletes one mod's folder. Only a folder the mod finder lists, and only inside files/mods.
JNIEXPORT jboolean JNICALL Java_io_github_kaikoclanworth1_mua3_Native_modRemove(JNIEnv* env, jclass, jstring files, jstring name) {
    try {
        const fs::path dir = ModsDir(Str(env, files));
        const std::string want = Str(env, name);
        const std::vector<hle::mods::Mod> mods = hle::mods::Scan(false, dir);
        auto it = std::find_if(mods.begin(), mods.end(), [&](const hle::mods::Mod& m) { return m.name == want; });
        if (it == mods.end())
            return JNI_FALSE;
        std::error_code ec;
        const fs::path folder = fs::weakly_canonical(it->folder, ec), root = fs::weakly_canonical(dir, ec);
        const fs::path rel = folder.lexically_relative(root);
        if (rel.empty() || rel.native()[0] == '.') // (not below mods/, or mods/ itself)
            return JNI_FALSE;
        fs::remove_all(folder, ec);
        const bool gone = !fs::exists(folder, ec);
        hle::mods::Scan(true, dir); // (its line leaves order.txt)
        return gone ? JNI_TRUE : JNI_FALSE;
    } catch (const std::exception& e) {
        LOG_WARN("Mods", "remove: {}", e.what());
        return JNI_FALSE;
    }
}

// The launcher has unpacked a picked zip (or copied a picked folder) into files/.mod_install/<stem>. This finds the
// mods in it and moves them into files/mods, the way the PC launcher does (setup/launcher.cpp InstallMod), and
// removes .mod_install. Returns "ok<TAB>message" or "error<TAB>message" for the player.
JNIEXPORT jstring JNICALL Java_io_github_kaikoclanworth1_mua3_Native_modAdopt(JNIEnv* env, jclass, jstring files_j, jstring stem_j) {
    std::string result;
    std::error_code ec;
    const fs::path files = Str(env, files_j);
    const fs::path tmp = files / ".mod_install";
    try {
        const std::string stem = Str(env, stem_j);
        fs::path into = tmp / stem;
        if (stem.empty() || !fs::is_directory(into, ec))
            throw std::runtime_error("Nothing was unpacked.");
        // An archive that holds one folder (Mod Name/..., maybe with a README beside it): that folder is the mod and its
        // name is the mod's name, so a newer version of the same mod replaces it. Layout folders (romfs, the title id,
        // the game's own DATA, UI, ...) are kept.
        for (int depth = 0; depth < 2; depth++) {
            std::vector<fs::path> dirs, loose;
            for (auto& e : fs::directory_iterator(into, ec))
                (e.is_directory() ? dirs : loose).push_back(e.path());
            if (dirs.size() != 1)
                break;
            const bool docs_only = std::all_of(loose.begin(), loose.end(), [](const fs::path& f) {
                static const char* const kDocs[] = {".txt", ".md", ".pdf", ".png", ".jpg", ".jpeg", ".webp", ".gif", ".url", ".htm", ".html", ".rtf", ".nfo"};
                const std::string e = Lower(U8(f.extension()));
                return std::any_of(std::begin(kDocs), std::end(kDocs), [&](const char* d) { return e == d; });
            });
            if (!docs_only)
                break;
            const std::string n = U8(dirs[0].filename()), l = Lower(n);
            if (l == "romfs" || l == "exefs" || l == "exefs_patches" || l == "atmosphere" || l == "contents" ||
                l == Lower(hle::mods::kTitleId) || hle::mods::IsGameFolder(n))
                break;
            for (const fs::path& f : loose)
                if (!fs::exists(dirs[0] / f.filename(), ec))
                    fs::rename(f, dirs[0] / f.filename(), ec);
            const fs::path up = tmp / ("~" + n);
            fs::rename(dirs[0], up, ec);
            if (ec)
                break;
            fs::remove_all(into, ec);
            into = tmp / n;
            fs::rename(up, into, ec);
            if (ec)
                break;
        }
        std::vector<hle::mods::Mod> found = hle::mods::Scan(false, tmp);
        auto useful = [](const std::vector<hle::mods::Mod>& v) {
            return std::any_of(v.begin(), v.end(), [](const hle::mods::Mod& m) { return m.HasFiles() || !m.unsupported.empty(); });
        };
        if (!useful(found)) // an emulator's whole mods folder (010060700AC50000/<mod>/romfs): its folders are the mods
            found = hle::mods::Scan(false, into);
        if (!useful(found))
            throw std::runtime_error("No game files in it: this does not look like an MUA3 mod for the Switch version.");
        const fs::path dir = ModsDir(U8(files));
        hle::mods::EnsureFolder(dir);
        std::string list;
        bool replaced = false, nothing = false;
        for (const hle::mods::Mod& m : found) {
            if (!m.HasFiles() && m.unsupported.empty())
                continue;
            nothing |= !m.HasFiles();
            const fs::path dest = dir / m.name;
            if (fs::exists(dest, ec)) { // a newer copy of a mod already installed
                fs::remove_all(dest, ec);
                replaced = true;
            }
            ec.clear();
            fs::rename(m.folder, dest, ec);
            if (ec) {
                ec.clear();
                fs::copy(m.folder, dest, fs::copy_options::recursive, ec);
            }
            if (ec)
                throw std::runtime_error("Could not move the mod into the mods folder: " + ec.message());
            list += (list.empty() ? "" : ", ") + m.name;
        }
        hle::mods::Scan(true, dir); // new mods go to the bottom of order.txt, on
        result = std::string("ok\t") + (replaced ? "Updated " : "Installed ") + list + "." +
                 (nothing ? " It has nothing this port can load (only cheats or other parts it does not support)." : "") +
                 " It is in the game the next time it starts.";
    } catch (const std::exception& e) {
        result = std::string("error\t") + e.what();
    }
    fs::remove_all(tmp, ec);
    return Out(env, result.substr(0, result.find('\t') + 1) + Clean(result.substr(result.find('\t') + 1)));
}

} // extern "C"
