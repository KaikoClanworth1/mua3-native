// fsp-srv: RomFS (served from the extracted folder through a virtual RomFS image) and host-backed save data.
#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <list>
#include <unordered_map>

#include <windows.h>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "core/hle/menu_mods.h"
#include "core/hle/coop_menu.h"
#include "core/hle/pad_art.h"
#include "core/hle/prompts.h"
#include "core/hle/mods.h"
#include "core/hle/gallery_fix.h"
#include "core/hle/mods_voice.h"
#include "core/hle/service.h"
#include "core/hle/video_output.h"
#include "gpu/shader/anticipate.h"
#include "core/system.h"
#include "core/kernel/kernel.h"

namespace hle {

namespace {

constexpr Result kPathNotFound = 0x202;
constexpr Result kPathAlreadyExists = 0x402;
constexpr Result kOutOfRange = 0xD402; // fs 0xD402-ish: invalid offset

// ---------------------------------------------------------------- host file cache
#ifndef _WIN32
// (file descriptors; -1: could not open)
class HostFileCache {
public:
    int Get(const fs::path& p) {
        std::lock_guard lk(mutex_);
        const auto& key = p.native();
        auto it = map_.find(key);
        if (it != map_.end()) {
            lru_.splice(lru_.begin(), lru_, it->second);
            return it->second->second;
        }
        const int fd = ::open(p.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            return -1;
        lru_.emplace_front(key, fd);
        map_[key] = lru_.begin();
        if (lru_.size() > 256) {
            ::close(lru_.back().second);
            map_.erase(lru_.back().first);
            lru_.pop_back();
        }
        return fd;
    }

private:
    std::mutex mutex_;
    std::list<std::pair<std::string, int>> lru_;
    std::unordered_map<std::string, std::list<std::pair<std::string, int>>::iterator> map_;
};

HostFileCache& FileCache() {
    static HostFileCache c;
    return c;
}

bool HostRead(const fs::path& p, u64 off, void* dst, size_t size) {
    const int fd = FileCache().Get(p);
    if (fd < 0)
        return false;
    size_t got = 0;
    while (got < size) {
        ssize_t n = ::pread64(fd, static_cast<u8*>(dst) + got, size - got, off64_t(off + got));
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && errno == EFAULT) {
            // The kernel refuses to write into write-tracked (read-only) guest pages; a host memcpy faults and is
            // handled by the tracking handler instead.
            std::vector<u8> tmp(std::min<size_t>(size - got, 1u << 20));
            n = ::pread64(fd, tmp.data(), tmp.size(), off64_t(off + got));
            if (n > 0)
                std::memcpy(static_cast<u8*>(dst) + got, tmp.data(), size_t(n));
        }
        if (n <= 0)
            break;
        got += size_t(n);
    }
    if (got < size)
        std::memset(static_cast<u8*>(dst) + got, 0, size - got);
    return true;
}
#else
class HostFileCache {
public:
    HANDLE Get(const fs::path& p) {
        std::lock_guard lk(mutex_);
        auto key = p.native();
        auto it = map_.find(key);
        if (it != map_.end()) {
            lru_.splice(lru_.begin(), lru_, it->second);
            return it->second->second;
        }
        HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE)
            return h;
        lru_.emplace_front(key, h);
        map_[key] = lru_.begin();
        if (lru_.size() > 256) {
            CloseHandle(lru_.back().second);
            map_.erase(lru_.back().first);
            lru_.pop_back();
        }
        return h;
    }

private:
    std::mutex mutex_;
    std::list<std::pair<std::wstring, HANDLE>> lru_;
    std::unordered_map<std::wstring, std::list<std::pair<std::wstring, HANDLE>>::iterator> map_;
};

HostFileCache& FileCache() {
    static HostFileCache c;
    return c;
}

bool HostRead(const fs::path& p, u64 off, void* dst, size_t size) {
    HANDLE h = FileCache().Get(p);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    OVERLAPPED ov{};
    ov.Offset = DWORD(off);
    ov.OffsetHigh = DWORD(off >> 32);
    DWORD got = 0;
    if (!ReadFile(h, dst, DWORD(size), &got, &ov) && GetLastError() == ERROR_NOACCESS) {
        // The kernel refuses to write into write-tracked (read-only) guest pages; a host memcpy faults and is
        // handled by the tracking handler instead.
        std::vector<u8> tmp(size);
        got = 0;
        ReadFile(h, tmp.data(), DWORD(size), &got, &ov);
        std::memcpy(dst, tmp.data(), got);
    }
    if (got < size)
        std::memset(static_cast<u8*>(dst) + got, 0, size - got);
    return true;
}
#endif // _WIN32

// ---------------------------------------------------------------- virtual RomFS
u32 RomfsHash(u32 parent, const std::string& name) {
    u32 h = parent ^ 123456789u;
    for (unsigned char c : name) {
        h = (h >> 5) | (h << 27);
        h ^= c;
    }
    return h;
}

u32 BucketCount(u32 n) {
    if (n < 3)
        return 3;
    if (n < 19)
        return n | 1;
    while (n % 2 == 0 || n % 3 == 0 || n % 5 == 0 || n % 7 == 0 || n % 11 == 0 || n % 13 == 0 || n % 17 == 0)
        n++;
    return n;
}

class VirtualRomfs {
public:
    // The image is saved next to the executable (romfs_index.bin) and reused while the RomFS folder's modification
    // time is unchanged: scanning its 410 folders and 18,700 files took ~13 s of every launch on a hard disk. Each
    // file's real size is checked at its first read; a mismatch deletes the saved index (rebuilt next launch).
    static constexpr const char* kIndexFile = "romfs_index.bin";
    bool Open(const fs::path& root) {
        root_ = root;
        if (!Load(root)) {
            if (!Build(root))
                return false;
            Save(root); // the saved index is the game's files only: mods are laid over it at every launch
        }
        ApplyMods();
        return true;
    }

    // The RomFS tree an image is made from: dirs[0] is the root; children in listing order.
    struct Dir {
        std::string name;
        u32 parent = 0;
        std::vector<u32> dirs, files;
        u32 offset = 0;
    };
    struct File {
        std::string name;
        u32 parent = 0;
        u64 size = 0;
        fs::path host;
        u32 offset = 0;
        u64 data_off = 0;
        std::shared_ptr<std::vector<u8>> mem; // set: the content served instead of the host file's (same size)
        u64 host_size = 0;                    // set: the host file is this long, and more files follow in it:
        std::vector<hle::mods::VoiceLine> parts;
    };
    struct Tree {
        std::vector<Dir> dirs = std::vector<Dir>(1);
        std::vector<File> files;
    };

    bool Build(const fs::path& root) {
        root_ = root;
        Tree t;
        CollectDisk(root, t);
        if (t.files.empty())
            return false;
        Emit(t);
        return true;
    }

    static void CollectDisk(const fs::path& root, Tree& t) {
        auto& dirs = t.dirs;
        auto& files = t.files;
        std::vector<std::pair<u32, fs::path>> stack{{0, root}};
        std::error_code ec;
        while (!stack.empty()) {
            auto [di, path] = stack.back();
            stack.pop_back();
            std::vector<fs::directory_entry> entries;
            for (auto& e : fs::directory_iterator(path, ec))
                entries.push_back(e);
            std::sort(entries.begin(), entries.end(),
                      [](auto& a, auto& b) { return a.path().filename() < b.path().filename(); });
            for (auto& e : entries) {
                const std::string name = e.path().filename().string();
                if (e.is_directory()) {
                    const u32 ni = u32(dirs.size());
                    dirs.push_back({name, di});
                    dirs[di].dirs.push_back(ni);
                    stack.emplace_back(ni, e.path());
                } else {
                    const u32 fi = u32(files.size());
                    files.push_back({name, di, e.file_size(), e.path()});
                    dirs[di].files.push_back(fi);
                }
            }
        }
    }

    // Builds the image (meta_, extents_, size_) from a tree.
    void Emit(Tree& t) {
        auto& dirs = t.dirs;
        auto& files = t.files;
        auto entry_size = [](const std::string& n, size_t base) { return u32(common::AlignUp(base + n.size(), 4)); };
        u32 off = 0;
        for (auto& d : dirs) {
            d.offset = off;
            off += entry_size(d.name, 0x18);
        }
        const u32 dir_meta_size = off;
        off = 0;
        u64 data = 0;
        for (auto& f : files) {
            f.offset = off;
            off += entry_size(f.name, 0x20);
            data = common::AlignUp(data, 0x10);
            f.data_off = data;
            data += f.size;
        }
        const u32 file_meta_size = off;
        const u32 ndb = BucketCount(u32(dirs.size())), nfb = BucketCount(u32(files.size()));
        std::vector<u32> dir_hash(ndb, 0xFFFFFFFF), file_hash(nfb, 0xFFFFFFFF);
        std::vector<u8> dir_meta(dir_meta_size), file_meta(file_meta_size);
        auto put32 = [](std::vector<u8>& v, size_t o, u32 x) { std::memcpy(&v[o], &x, 4); };
        auto put64 = [](std::vector<u8>& v, size_t o, u64 x) { std::memcpy(&v[o], &x, 8); };
        constexpr u32 kNone = 0xFFFFFFFF;
        for (size_t i = 0; i < dirs.size(); i++) {
            auto& d = dirs[i];
            const size_t o = d.offset;
            const u32 parent_off = dirs[d.parent].offset;
            put32(dir_meta, o, parent_off);
            // sibling: next dir in parent's list
            u32 sib = kNone;
            if (i != 0) {
                auto& sibs = dirs[d.parent].dirs;
                auto it = std::find(sibs.begin(), sibs.end(), u32(i));
                if (it + 1 != sibs.end())
                    sib = dirs[*(it + 1)].offset;
            }
            put32(dir_meta, o + 4, sib);
            put32(dir_meta, o + 8, d.dirs.empty() ? kNone : dirs[d.dirs[0]].offset);
            put32(dir_meta, o + 12, d.files.empty() ? kNone : files[d.files[0]].offset);
            const u32 b = RomfsHash(i == 0 ? 0 : parent_off, d.name) % ndb;
            put32(dir_meta, o + 16, dir_hash[b]);
            dir_hash[b] = d.offset;
            put32(dir_meta, o + 20, u32(d.name.size()));
            std::memcpy(&dir_meta[o + 24], d.name.data(), d.name.size());
        }
        for (size_t i = 0; i < files.size(); i++) {
            auto& f = files[i];
            const size_t o = f.offset;
            const u32 parent_off = dirs[f.parent].offset;
            put32(file_meta, o, parent_off);
            auto& sibs = dirs[f.parent].files;
            auto it = std::find(sibs.begin(), sibs.end(), u32(i));
            put32(file_meta, o + 4, it + 1 != sibs.end() ? files[*(it + 1)].offset : kNone);
            put64(file_meta, o + 8, f.data_off);
            put64(file_meta, o + 16, f.size);
            const u32 b = RomfsHash(parent_off, f.name) % nfb;
            put32(file_meta, o + 24, file_hash[b]);
            file_hash[b] = f.offset;
            put32(file_meta, o + 28, u32(f.name.size()));
            std::memcpy(&file_meta[o + 32], f.name.data(), f.name.size());
        }
        // Layout: header | dir hash | dir meta | file hash | file meta | (align 0x200) data
        u64 pos = 0x200;
        const u64 dh_off = pos;
        pos += ndb * 4;
        const u64 dm_off = pos;
        pos += dir_meta_size;
        const u64 fh_off = pos;
        pos += nfb * 4;
        const u64 fm_off = pos;
        pos += file_meta_size;
        data_off_ = common::AlignUp(pos, 0x200);
        meta_.assign(size_t(data_off_), 0);
        u64 hdr[10] = {0x50, dh_off, ndb * 4ull, dm_off, dir_meta_size, fh_off, nfb * 4ull, fm_off, file_meta_size,
                       data_off_};
        std::memcpy(meta_.data(), hdr, sizeof(hdr));
        std::memcpy(&meta_[dh_off], dir_hash.data(), ndb * 4);
        std::memcpy(&meta_[dm_off], dir_meta.data(), dir_meta_size);
        std::memcpy(&meta_[fh_off], file_hash.data(), nfb * 4);
        std::memcpy(&meta_[fm_off], file_meta.data(), file_meta_size);
        extents_.clear();
        extents_.reserve(files.size());
        for (auto& f : files) {
            extents_.emplace_back(f.data_off, f.host_size ? f.host_size : f.size, std::move(f.host));
            extents_.back().mem = std::move(f.mem);
            for (auto& p : f.parts)
                extents_.emplace_back(f.data_off + p.off, p.size, std::move(p.host));
        }
        size_ = data_off_ + data;
        LOG_INFO("fs", "Virtual RomFS: {} dirs, {} files, {:.2f} GB", dirs.size(), files.size(),
                 double(size_) / (1 << 30));
    }

    // The tree back from the image (meta_), so a saved index can take mods without scanning the game folder.
    // Host paths are root / folders / name, as CollectDisk made them.
    bool ParseMeta(Tree& t) const {
        u64 hdr[10]{};
        if (meta_.size() < sizeof(hdr))
            return false;
        std::memcpy(hdr, meta_.data(), sizeof(hdr));
        const u64 dm_off = hdr[3], dm_size = hdr[4], fm_off = hdr[7], fm_size = hdr[8];
        if (dm_off + dm_size > meta_.size() || fm_off + fm_size > meta_.size())
            return false;
        auto get32 = [&](u64 base, u64 size, u64 o) -> u32 {
            if (o + 4 > size)
                return 0xFFFFFFFF;
            u32 v;
            std::memcpy(&v, &meta_[size_t(base + o)], 4);
            return v;
        };
        auto name_at = [&](u64 base, u64 size, u64 o, u64 hdr_size) {
            const u32 len = get32(base, size, o + hdr_size - 4);
            if (len > 0x300 || o + hdr_size + len > size)
                return std::string();
            return std::string(reinterpret_cast<const char*>(&meta_[size_t(base + o + hdr_size)]), len);
        };
        constexpr u32 kNone = 0xFFFFFFFF;
        t = Tree();
        std::vector<std::pair<u32, u32>> stack{{0u, 0u}}; // (tree dir index, meta offset)
        std::vector<fs::path> paths{root_};
        size_t guard = 0;
        while (!stack.empty()) {
            const auto [di, mo] = stack.back();
            stack.pop_back();
            if (++guard > 1000000)
                return false;
            for (u32 c = get32(dm_off, dm_size, mo + 8); c != kNone; c = get32(dm_off, dm_size, c + 4)) {
                const u32 ni = u32(t.dirs.size());
                Dir d;
                d.name = name_at(dm_off, dm_size, c, 0x18);
                d.parent = di;
                if (d.name.empty())
                    return false;
                paths.push_back(paths[di] / fs::u8path(d.name));
                t.dirs.push_back(std::move(d));
                t.dirs[di].dirs.push_back(ni);
                stack.emplace_back(ni, c);
                if (t.dirs.size() > 1000000)
                    return false;
            }
            for (u32 c = get32(dm_off, dm_size, mo + 12); c != kNone; c = get32(fm_off, fm_size, c + 4)) {
                File f;
                f.name = name_at(fm_off, fm_size, c, 0x20);
                f.parent = di;
                if (c + 24 > fm_size || f.name.empty())
                    return false;
                std::memcpy(&f.size, &meta_[size_t(fm_off + c + 16)], 8);
                f.host = paths[di] / fs::u8path(f.name);
                t.dirs[di].files.push_back(u32(t.files.size()));
                t.files.push_back(std::move(f));
                if (t.files.size() > 10000000)
                    return false;
            }
        }
        return !t.files.empty();
    }

    static std::string Lower(std::string s) {
        for (char& c : s)
            if (c >= 'A' && c <= 'Z')
                c = char(c - 'A' + 'a');
        return s;
    }

    // Lays the enabled mods over the image, in load order: a file at a path the game has (any case) replaces it,
    // a new path is added (with its folders). Logs and reports what each mod did.
    void ApplyMods() {
        hle::mods::EnsureFolder();
        if (!hle::mods::Enabled()) {
            LOG_INFO("mods", "Mods are off ([mods] enabled=0 in mua3.ini, or MUA3_MODS=0)");
            hle::mods::SetLoaded({});
            return;
        }
        auto mods = hle::mods::Scan(true);
        std::vector<std::string> log;
        bool any = false;
        for (const auto& m : mods)
            any |= m.enabled && !m.romfs.empty();
        if (!any) {
            for (const auto& m : mods)
                for (const auto& u : m.unsupported)
                    LOG_WARN("mods", "{}: not supported: {}", m.name, u);
            if (!mods.empty())
                LOG_INFO("mods", "{} mod folder(s), none enabled with RomFS files", mods.size());
            hle::mods::WriteLog(mods, log);
            hle::mods::SetLoaded(std::move(mods));
            return;
        }
        Tree t;
        if (!ParseMeta(t)) {
            LOG_ERROR("mods", "Could not read the RomFS image back: mods not loaded");
            hle::mods::SetLoaded({});
            return;
        }
        // lookup: lower-case folder path -> dir index, and per dir lower-case name -> file / subdir index
        std::unordered_map<std::string, u32> dir_of;
        std::vector<std::string> dir_path(t.dirs.size());
        for (u32 i = 1; i < t.dirs.size(); i++) // parents come before children
            dir_path[i] = (t.dirs[i].parent ? dir_path[t.dirs[i].parent] + "/" : "") + Lower(t.dirs[i].name);
        for (u32 i = 0; i < t.dirs.size(); i++)
            dir_of[dir_path[i]] = i;
        std::unordered_map<std::string, u32> file_of; // "dir/name" lower-case -> file index
        for (u32 i = 0; i < t.files.size(); i++) {
            const auto& f = t.files[i];
            file_of[(f.parent ? dir_path[f.parent] + "/" : "") + Lower(f.name)] = i;
        }
        const size_t base_files = t.files.size();
        std::unordered_map<std::string, std::string> owner; // lower rel -> the mod that last changed it
        auto display = [&](u32 di, const std::string& name) {
            std::string s;
            for (u32 d = di; d; d = t.dirs[d].parent)
                s = t.dirs[d].name + "/" + s;
            return s + name;
        };
        for (auto& m : mods) {
            if (!m.enabled || m.romfs.empty())
                continue;
            m.loaded = true;
            for (const auto& u : m.unsupported)
                LOG_WARN("mods", "{}: not supported: {}", m.name, u);
            std::vector<fs::path> mod_files;
            std::error_code ec;
            for (auto it = fs::recursive_directory_iterator(m.romfs, ec); !ec && it != fs::recursive_directory_iterator();
                 it.increment(ec))
                if (it->is_regular_file(ec))
                    mod_files.push_back(it->path());
            std::sort(mod_files.begin(), mod_files.end());
            for (const fs::path& host : mod_files) {
                const fs::path rel = host.lexically_relative(m.romfs);
                std::vector<std::string> parts;
                for (const auto& p : rel)
                    parts.push_back(U8(p));
                if (parts.empty())
                    continue;
                const std::string fname = parts.back();
                parts.pop_back();
                // the folders, made where missing
                u32 di = 0;
                std::string dkey;
                for (const std::string& p : parts) {
                    dkey = dkey.empty() ? Lower(p) : dkey + "/" + Lower(p);
                    if (auto it = dir_of.find(dkey); it != dir_of.end()) {
                        di = it->second;
                        continue;
                    }
                    const u32 ni = u32(t.dirs.size());
                    Dir d;
                    d.name = p;
                    d.parent = di;
                    t.dirs.push_back(std::move(d));
                    t.dirs[di].dirs.push_back(ni);
                    dir_of[dkey] = ni;
                    di = ni;
                }
                const std::string key = (dkey.empty() ? "" : dkey + "/") + Lower(fname);
                const u64 size = fs::file_size(host, ec);
                if (ec)
                    continue;
                if (auto it = file_of.find(key); it != file_of.end()) {
                    File& f = t.files[it->second];
                    const std::string shown = display(f.parent, f.name);
                    if (it->second < base_files)
                        m.overrides++;
                    else
                        m.addons++;
                    if (auto o = owner.find(key); o != owner.end()) {
                        log.push_back(fmt::format("conflict: {} from '{}' is replaced by '{}'", shown, o->second, m.name));
                        LOG_WARN("mods", "{}", log.back());
                    } else {
                        log.push_back(fmt::format("{}: replaces {} ({} -> {} bytes)", m.name, shown, f.size, size));
                        LOG_INFO("mods", "{}", log.back());
                    }
                    f.host = host;
                    f.size = size;
                } else {
                    // a file the game does not have: fine (new files are allowed), but a missing or extra .ZL_
                    // (the game's zlib wrapper) is the usual mistake, and the game would never read it
                    std::string hint;
                    const std::string lf = Lower(fname);
                    const std::string dpre = dkey.empty() ? "" : dkey + "/";
                    if (file_of.count(dpre + lf + ".zl_"))
                        hint = fmt::format(" (the game reads {}.ZL_: compressed)", fname);
                    else if (lf.size() > 4 && lf.ends_with(".zl_") && file_of.count(dpre + lf.substr(0, lf.size() - 4)))
                        hint = " (the game reads this file without .ZL_)";
                    const u32 fi = u32(t.files.size());
                    File f;
                    f.name = fname;
                    f.parent = di;
                    f.size = size;
                    f.host = host;
                    t.files.push_back(std::move(f));
                    t.dirs[di].files.push_back(fi);
                    file_of[key] = fi;
                    m.addons++;
                    log.push_back(fmt::format("{}: adds {}{}", m.name, display(di, fname), hint));
                    if (hint.empty())
                        LOG_INFO("mods", "{}", log.back());
                    else
                        LOG_WARN("mods", "{}", log.back());
                }
                owner[key] = m.name;
                mod_files_[key] = host;
            }
            LOG_INFO("mods", "Mod '{}' ({}): {} replaced, {} added", m.name, m.layout, m.overrides, m.addons);
        }
        AddVoiceLines(t, dir_of, file_of, log);
        // new entries listed in name order among their siblings, as the game's own folders are
        for (auto& d : t.dirs) {
            std::stable_sort(d.dirs.begin(), d.dirs.end(), [&](u32 a, u32 b) { return t.dirs[a].name < t.dirs[b].name; });
            std::stable_sort(d.files.begin(), d.files.end(), [&](u32 a, u32 b) { return t.files[a].name < t.files[b].name; });
        }
        // files laid out in folder order (Emit gives data offsets in vector order)
        Tree out;
        out.dirs = t.dirs;
        for (auto& d : out.dirs)
            d.files.clear();
        for (u32 di = 0; di < t.dirs.size(); di++)
            for (u32 fi : t.dirs[di].files) {
                out.dirs[di].files.push_back(u32(out.files.size()));
                out.files.push_back(std::move(t.files[fi]));
            }
        Emit(out);
        hle::mods::WriteLog(mods, log);
        hle::mods::SetLoaded(std::move(mods));
    }

    // Mods' own talking lines: SOUND/Stream_Voice/<id>.ktss laid behind the game's voice package (mods_voice.h).
    static void AddVoiceLines(Tree& t, const std::unordered_map<std::string, u32>& dir_of,
                              const std::unordered_map<std::string, u32>& file_of, std::vector<std::string>& log) {
        const auto dir = dir_of.find("sound/stream_voice");
        const auto list = file_of.find("sound/stream_voice.ktsl2asbin"), pack = file_of.find("sound/stream_voice.ktsl2stbin");
        if (dir == dir_of.end() || list == file_of.end() || pack == file_of.end())
            return;
        std::vector<hle::mods::VoiceLine> lines;
        for (const u32 fi : t.dirs[dir->second].files)
            if (Lower(t.files[fi].name).ends_with(".ktss"))
                lines.push_back({t.files[fi].name, t.files[fi].host, t.files[fi].size});
        if (lines.empty())
            return;
        File& l = t.files[list->second];
        File& p = t.files[pack->second];
        auto data = std::make_shared<std::vector<u8>>(size_t(l.size));
        if (!HostRead(l.host, 0, data->data(), data->size())) {
            LOG_WARN("mods", "Could not read {}: mods' voice lines are not used", l.name);
            return;
        }
        const size_t before = log.size();
        const u64 size = hle::mods::PlaceVoices(*data, p.size, lines, log);
        for (size_t i = before; i < log.size(); i++)
            LOG_WARN("mods", "{}", log[i]);
        std::erase_if(lines, [](const auto& v) { return !v.off; });
        if (lines.empty())
            return;
        log.push_back(fmt::format("{} voice line(s) of the game's heroes replaced", lines.size()));
        LOG_INFO("mods", "{}", log.back());
        l.mem = std::move(data);
        p.host_size = p.size;
        p.size = size;
        p.parts = std::move(lines);
    }

    // RomFS path -> the host file served for it (a mod's, or the game's own)
    fs::path Resolve(std::string_view rel) const {
        std::string key = Lower(std::string(rel));
        std::replace(key.begin(), key.end(), '\\', '/');
        while (!key.empty() && key[0] == '/')
            key.erase(0, 1);
        if (auto it = mod_files_.find(key); it != mod_files_.end())
            return it->second;
        return root_ / fs::u8path(std::string(rel));
    }

    u64 Size() const { return size_; }

    static std::string U8(const fs::path& p) {
        const auto s = p.u8string();
        return std::string(s.begin(), s.end());
    }
    static u64 RootStamp(const fs::path& root) {
#ifndef _WIN32
        struct stat st {};
        if (::stat(root.c_str(), &st) != 0)
            return 0;
        return u64(st.st_mtim.tv_sec) * 1'000'000'000ull + u64(st.st_mtim.tv_nsec);
#else
        WIN32_FILE_ATTRIBUTE_DATA a{};
        if (!GetFileAttributesExW(root.c_str(), GetFileExInfoStandard, &a))
            return 0;
        return (u64(a.ftLastWriteTime.dwHighDateTime) << 32) | a.ftLastWriteTime.dwLowDateTime;
#endif
    }
    static constexpr u32 kIndexMagic = 0x58444652, kIndexVersion = 1; // 'RFDX'
    void Save(const fs::path& root) const {
        std::string out;
        auto put = [&](const void* p, size_t n) { out.append(static_cast<const char*>(p), n); };
        auto put64 = [&](u64 v) { put(&v, 8); };
        const std::string rootu8 = U8(root);
        const u32 hdr[2] = {kIndexMagic, kIndexVersion};
        put(hdr, 8);
        put64(RootStamp(root));
        put64(rootu8.size());
        put(rootu8.data(), rootu8.size());
        put64(data_off_);
        put64(size_);
        put64(meta_.size());
        put(meta_.data(), meta_.size());
        put64(extents_.size());
        for (const Extent& e : extents_) {
            put64(e.off);
            put64(e.size);
            const std::string rel = U8(e.host.lexically_relative(root));
            put64(rel.size());
            put(rel.data(), rel.size());
        }
        const fs::path tmp = fs::path(kIndexFile).concat(".tmp");
        {
            std::ofstream f(tmp, std::ios::binary);
            f.write(out.data(), std::streamsize(out.size()));
            if (!f)
                return;
        }
        std::error_code ec;
        fs::rename(tmp, kIndexFile, ec);
    }
    bool Load(const fs::path& root) {
        const auto data = common::ReadFile(kIndexFile);
        size_t pos = 0;
        auto get = [&](void* p, size_t n) {
            if (pos + n > data.size())
                return false;
            std::memcpy(p, data.data() + pos, n);
            pos += n;
            return true;
        };
        u64 v = 0;
        auto get64 = [&]() { return get(&v, 8) ? v : ~0ull; };
        u32 hdr[2]{};
        if (data.empty() || !get(hdr, 8) || hdr[0] != kIndexMagic || hdr[1] != kIndexVersion)
            return false;
        const u64 stamp = get64();
        if (!stamp || stamp != RootStamp(root))
            return false;
        const u64 rl = get64();
        if (rl > 4096 || pos + rl > data.size() || std::string(reinterpret_cast<const char*>(&data[pos]), rl) != U8(root))
            return false;
        pos += rl;
        data_off_ = get64();
        size_ = get64();
        const u64 ms = get64();
        if (ms > data.size() - pos)
            return false;
        meta_.assign(data.begin() + pos, data.begin() + pos + ms);
        pos += ms;
        const u64 n = get64();
        if (n > data.size())
            return false;
        extents_.clear();
        extents_.reserve(size_t(n));
        for (u64 i = 0; i < n; i++) {
            const u64 off = get64(), size = get64(), len = get64();
            if (len > data.size() - pos)
                return false;
            const std::string rel(reinterpret_cast<const char*>(&data[pos]), len);
            pos += len;
            extents_.emplace_back(off, size, root / fs::u8path(rel));
        }
        LOG_INFO("fs", "Virtual RomFS: {} files from {} ({:.2f} GB)", extents_.size(), kIndexFile, double(size_) / (1 << 30));
        return !extents_.empty();
    }

    void Read(u64 off, u8* dst, size_t size) const {
        while (size) {
            if (off < data_off_) {
                const size_t n = size_t(std::min<u64>(size, data_off_ - off));
                std::memcpy(dst, &meta_[size_t(off)], n);
                dst += n, off += n, size -= n;
                continue;
            }
            const u64 rel = off - data_off_;
            auto it = std::upper_bound(extents_.begin(), extents_.end(), rel,
                                       [](u64 v, const Extent& e) { return v < e.off; });
            if (it == extents_.begin()) {
                std::memset(dst, 0, size);
                return;
            }
            const Extent& e = *std::prev(it);
            if (rel == e.off && e.host.extension() == ".mp4")
                video::OnMovieRead(e.host, 0), gpu::shader::NoteGameLoading();
            if (rel == e.off && e.host.extension() == ".pld" && e.host.parent_path().parent_path().filename() == "STAGE")
                gpu::shader::NoteStage(e.host.parent_path().filename().string()); // (STAGE/ST010/ST010_04.pld: ST010)
            if (!e.logged.exchange(true)) {
                const fs::path rel_path = e.host.lexically_relative(root_); // (empty: a mod's file on another path)
                // (forward slashes on every system: the test scripts wait for lines like "open MOVIE/EV_0101_01.mp4")
                LOG_INFO("romfs", "open {} ({} bytes)", U8((rel_path.empty() ? e.host : rel_path).generic_u8string()), e.size);
                // debug aid: MUA3_TRACE_OPEN=<text> logs the guest call stack of the first read of each RomFS file
                // whose path contains <text>
                static const char* trace_open = std::getenv("MUA3_TRACE_OPEN");
                if (trace_open && e.host.generic_string().find(trace_open) != std::string::npos)
                    if (kernel::Thread* t = kernel::CurrentThread())
                        core::Sys().Kern().DumpThreadState(t, true);
#ifndef _WIN32
                struct stat st {};
                const bool found = ::stat(e.host.c_str(), &st) == 0;
                const u64 real = u64(st.st_size);
#else
                WIN32_FILE_ATTRIBUTE_DATA a{};
                const bool found = GetFileAttributesExW(e.host.c_str(), GetFileExInfoStandard, &a) != 0;
                const u64 real = (u64(a.nFileSizeHigh) << 32) | a.nFileSizeLow;
#endif
                if (!found || real != e.size) { // the files changed under a saved index: rebuild it next launch
                    LOG_ERROR("fs", "RomFS file {} is {} bytes, the index says {}: {} removed, restart the game",
                              e.host.string(), found ? real : 0, e.size, kIndexFile);
                    std::error_code ec;
                    fs::remove(kIndexFile, ec);
                }
            }
            if (rel >= e.off + e.size) { // padding between files
                const u64 next = it == extents_.end() ? rel + size : it->off;
                const size_t n = size_t(std::min<u64>(size, next - rel));
                std::memset(dst, 0, n);
                dst += n, off += n, size -= n;
                continue;
            }
            const size_t n = size_t(std::min<u64>(size, e.off + e.size - rel));
            if (e.mem)
                std::memcpy(dst, e.mem->data() + (rel - e.off), n);
            else
                HostRead(e.host, rel - e.off, dst, n);
            hle::menu::PatchRomfsRead(e.host, rel - e.off, dst, n);
            hle::pad_art::PatchRomfsRead(e.host, rel - e.off, dst, n);
            hle::coop_menu::PatchRomfsRead(e.host, rel - e.off, dst, n);
            hle::prompts::PatchTextRead(e.host, rel - e.off, dst, n);
            hle::gallery_fix::PatchRomfsRead(e.host, rel - e.off, dst, n);
            dst += n, off += n, size -= n;
        }
    }

private:
    struct Extent {
        u64 off, size;
        fs::path host;
        std::shared_ptr<std::vector<u8>> mem; // (File::mem)
        mutable std::atomic<bool> logged{false};
        Extent(u64 o, u64 s, fs::path h) : off(o), size(s), host(std::move(h)) {}
        Extent(Extent&& x) noexcept : off(x.off), size(x.size), host(std::move(x.host)), mem(std::move(x.mem)) {}
    };
    fs::path root_;
    std::unordered_map<std::string, fs::path> mod_files_; // lower-case RomFS path -> a mod's file served for it
    std::vector<u8> meta_;
    std::vector<Extent> extents_;
    u64 data_off_ = 0, size_ = 0;
};

std::shared_ptr<VirtualRomfs> GetRomfs() {
    static std::shared_ptr<VirtualRomfs> romfs = [] {
        auto r = std::make_shared<VirtualRomfs>();
        if (!r->Open(core::Sys().Cfg().game_dir / "romfs"))
            LOG_ERROR("fs", "RomFS folder is empty: {}", (core::Sys().Cfg().game_dir / "romfs").string());
        return r;
    }();
    return romfs;
}

class RomfsStorage final : public Service {
public:
    explicit RomfsStorage(std::shared_ptr<VirtualRomfs> r) : Service("fs:IStorage(romfs)"), romfs_(std::move(r)) {
        quiet_ = true;
        Reg(0, "Read", [this](Request& r) {
            const u64 off = r.ArgAt<u64>(0), size = r.ArgAt<u64>(8);
            const IpcBuffer out = r.OutBuffer();
            const u64 n = std::min(size, out.size);
            if (n)
                romfs_->Read(off, r.mem.Ptr(out.addr), size_t(n));
        });
        Reg(4, "GetSize", [this](Request& r) { r.Push<u64>(romfs_->Size()); });
    }

private:
    std::shared_ptr<VirtualRomfs> romfs_;
};

class MemoryStorageService final : public Service {
public:
    explicit MemoryStorageService(std::vector<u8> d) : Service("fs:IStorage(memory)"), data_(std::move(d)) {
        Reg(0, "Read", [this](Request& r) {
            const u64 off = r.ArgAt<u64>(0), size = r.ArgAt<u64>(8);
            if (off >= data_.size())
                return;
            r.WriteOut(data_.data() + off, size_t(std::min<u64>(size, data_.size() - off)));
        });
        Reg(4, "GetSize", [this](Request& r) { r.Push<u64>(data_.size()); });
    }

private:
    std::vector<u8> data_;
};

// ---------------------------------------------------------------- host-backed filesystem (save data)
fs::path Sanitize(const fs::path& root, const std::string& guest) {
    std::string p = guest;
    while (!p.empty() && (p.front() == '/' || p.front() == '\\'))
        p.erase(p.begin());
    fs::path out = root;
    size_t start = 0;
    while (start <= p.size()) {
        size_t e = p.find('/', start);
        if (e == std::string::npos)
            e = p.size();
        const std::string part = p.substr(start, e - start);
        if (!part.empty() && part != "." && part != "..")
            out /= fs::u8path(part);
        start = e + 1;
    }
    return out;
}

class HostFile final : public Service {
public:
    HostFile(fs::path p, u32 mode) : Service("fs:IFile"), path_(std::move(p)), mode_(mode) {
        quiet_ = true;
        Reg(0, "Read", [this](Request& r) {
            const u64 off = r.ArgAt<u64>(8), size = r.ArgAt<u64>(16);
            std::ifstream f(path_, std::ios::binary);
            f.seekg(0, std::ios::end);
            const u64 fsize = u64(f.tellg());
            u64 n = off < fsize ? std::min(size, fsize - off) : 0;
            n = std::min<u64>(n, r.OutSize());
            std::vector<u8> buf(static_cast<size_t>(n));
            f.seekg(off);
            f.read(reinterpret_cast<char*>(buf.data()), n);
            if (g_host_read_hook && n) // test aids only (app/debug_hero.cpp): the bytes the game gets, never the file
                g_host_read_hook(path_, off, buf.data(), buf.size());
            r.WriteOut(buf);
            r.Push<u64>(n);
        });
        Reg(1, "Write", [this](Request& r) {
            const u64 off = r.ArgAt<u64>(8), size = r.ArgAt<u64>(16);
            auto in = r.ReadIn(0);
            in.resize(size_t(std::min<u64>(size, in.size())));
            std::fstream f(path_, std::ios::binary | std::ios::in | std::ios::out);
            f.seekp(off);
            f.write(reinterpret_cast<const char*>(in.data()), in.size());
        });
        Ok(2, "Flush");
        Reg(3, "SetSize", [this](Request& r) {
            std::error_code ec;
            fs::resize_file(path_, r.ArgAt<u64>(0), ec);
        });
        Reg(4, "GetSize", [this](Request& r) {
            std::error_code ec;
            r.Push<u64>(fs::file_size(path_, ec));
        });
    }

private:
    fs::path path_;
    u32 mode_;
};

class HostDirectory final : public Service {
public:
    explicit HostDirectory(fs::path p, u32 mode) : Service("fs:IDirectory") {
        std::error_code ec;
        for (auto& e : fs::directory_iterator(p, ec)) {
            const bool dir = e.is_directory();
            if ((dir && !(mode & 1)) || (!dir && !(mode & 2)))
                continue;
            u8 ent[0x310]{};
            const std::string name = e.path().filename().string();
            std::memcpy(ent, name.data(), std::min<size_t>(name.size(), 0x300));
            ent[0x304] = dir ? 0 : 1;
            const s64 size = dir ? 0 : s64(e.file_size());
            std::memcpy(ent + 0x308, &size, 8);
            entries_.insert(entries_.end(), ent, ent + sizeof(ent));
        }
        Reg(0, "Read", [this](Request& r) {
            const size_t total = entries_.size() / 0x310;
            const size_t want = size_t(r.OutSize() / 0x310);
            const size_t n = std::min(want, total - pos_);
            r.WriteOut(entries_.data() + pos_ * 0x310, n * 0x310);
            pos_ += n;
            r.Push<u64>(n);
        });
        Reg(1, "GetEntryCount", [this](Request& r) { r.Push<u64>(entries_.size() / 0x310); });
    }

private:
    std::vector<u8> entries_;
    size_t pos_ = 0;
};

class HostFileSystem final : public Service {
public:
    explicit HostFileSystem(fs::path root) : Service("fs:IFileSystem"), root_(std::move(root)) {
        std::error_code ec;
        fs::create_directories(root_, ec);
        Reg(0, "CreateFile", [this](Request& r) {
            const auto p = Path(r);
            if (fs::exists(p)) {
                r.SetError(kPathAlreadyExists);
                return;
            }
            fs::create_directories(p.parent_path());
            std::ofstream f(p, std::ios::binary);
            std::error_code e;
            fs::resize_file(p, r.ArgAt<u64>(8), e);
        });
        Reg(1, "DeleteFile", [this](Request& r) {
            std::error_code e;
            if (!fs::remove(Path(r), e))
                r.SetError(kPathNotFound);
        });
        Reg(2, "CreateDirectory", [this](Request& r) {
            const auto p = Path(r);
            if (fs::exists(p)) {
                r.SetError(kPathAlreadyExists);
                return;
            }
            fs::create_directories(p);
        });
        Reg(3, "DeleteDirectory", [this](Request& r) {
            std::error_code e;
            fs::remove(Path(r), e);
        });
        Reg(4, "DeleteDirectoryRecursively", [this](Request& r) {
            std::error_code e;
            fs::remove_all(Path(r), e);
        });
        Reg(5, "RenameFile", [this](Request& r) {
            std::error_code e;
            fs::rename(Sanitize(root_, r.ReadInString(0)), Sanitize(root_, r.ReadInString(1)), e);
        });
        Reg(6, "RenameDirectory", [this](Request& r) {
            std::error_code e;
            fs::rename(Sanitize(root_, r.ReadInString(0)), Sanitize(root_, r.ReadInString(1)), e);
        });
        Reg(7, "GetEntryType", [this](Request& r) {
            const auto p = Path(r);
            if (!fs::exists(p)) {
                r.SetError(kPathNotFound);
                return;
            }
            r.Push<u32>(fs::is_directory(p) ? 0 : 1);
        });
        Reg(8, "OpenFile", [this](Request& r) {
            const auto p = Path(r);
            if (!fs::is_regular_file(p)) {
                r.SetError(kPathNotFound);
                return;
            }
            // debug start mode (the stage sweep's chained runs): when the game opens its save files
            static const bool debug_stage = [] { const char* e = std::getenv("MUA3_DEBUG_STAGE"); return e && e[0] == '1'; }();
            if (debug_stage)
                LOG_INFO("fs", "host file open {} (mode {})", p.string(), r.ArgAt<u32>(0));
            r.PushInterface(Make<HostFile>(p, r.ArgAt<u32>(0)));
        });
        Reg(9, "OpenDirectory", [this](Request& r) {
            const auto p = Path(r);
            if (!fs::is_directory(p)) {
                r.SetError(kPathNotFound);
                return;
            }
            r.PushInterface(Make<HostDirectory>(p, r.ArgAt<u32>(0)));
        });
        Ok(10, "Commit");
        Reg(11, "GetFreeSpaceSize", [](Request& r) { r.Push<u64>(0x100000000ull); });
        Reg(12, "GetTotalSpaceSize", [](Request& r) { r.Push<u64>(0x100000000ull); });
        Reg(13, "CleanDirectoryRecursively", [this](Request& r) {
            std::error_code e;
            for (auto& x : fs::directory_iterator(Path(r), e))
                fs::remove_all(x.path(), e);
        });
        Reg(14, "GetFileTimeStampRaw", [](Request& r) {
            u8 ts[0x20]{};
            r.PushRaw(ts, sizeof(ts));
        });
    }

private:
    fs::path Path(Request& r) {
        const std::string g = r.ReadInString(0);
        auto p = Sanitize(root_, g);
        LOG_DEBUG("fs", "  path '{}'", g);
        return p;
    }
    fs::path root_;
};

class IDeviceOperator final : public Service {
public:
    IDeviceOperator() : Service("fs:IDeviceOperator") {
        Reg(0, "IsSdCardInserted", [](Request& r) { r.Push<u8>(0); });
        Reg(200, "IsGameCardInserted", [](Request& r) { r.Push<u8>(0); });
        Reg(202, "GetGameCardHandle", [](Request& r) { r.Push<u32>(1); });
    }
};

class FspSrv final : public Service {
public:
    FspSrv() : Service("fsp-srv") {
        Ok(1, "SetCurrentProcess");
        Reg(18, "OpenSdCardFileSystem", [](Request& r) {
            r.PushInterface(Make<HostFileSystem>(core::Sys().Cfg().save_dir / "sdmc"));
        });
        Ok(22, "CreateSaveDataFileSystem");
        Reg(51, "OpenSaveDataFileSystem", [](Request& r) {
            const u8 space = r.ArgAt<u8>(0);
            const u64 tid = r.ArgAt<u64>(8);
            const u8 type = r.ArgAt<u8>(0x28);
            LOG_INFO("fs", "OpenSaveDataFileSystem space={} type={} tid={:#x}", space, type, tid);
            const char* sub = type == 1 ? "account" : type == 3 ? "device" : type == 5 ? "cache" : "save";
            r.PushInterface(Make<HostFileSystem>(core::Sys().Cfg().save_dir / sub));
        });
        Reg(53, "OpenReadOnlySaveDataFileSystem", [](Request& r) {
            r.PushInterface(Make<HostFileSystem>(core::Sys().Cfg().save_dir / "save"));
        });
        Reg(60, "OpenSaveDataInfoReader", [](Request& r) { r.PushInterface(MakeStub("fs:ISaveDataInfoReader")); });
        Reg(61, "OpenSaveDataInfoReaderBySaveDataSpaceId",
            [](Request& r) { r.PushInterface(MakeStub("fs:ISaveDataInfoReader")); });
        Reg(200, "OpenDataStorageByCurrentProcess", [](Request& r) {
            LOG_INFO("fs", "OpenDataStorageByCurrentProcess");
            r.PushInterface(Make<RomfsStorage>(GetRomfs()));
        });
        Reg(202, "OpenDataStorageByDataId", [](Request& r) {
            const u64 id = r.ArgAt<u64>(8);
            const fs::path img = core::Sys().Cfg().game_dir / "aoc" / fmt::format("{:016x}.romfs", id);
            auto data = common::ReadFile(img);
            if (data.empty()) {
                LOG_WARN("fs", "OpenDataStorageByDataId {:#x} not available", id);
                r.SetError(0x7D402);
                return;
            }
            LOG_INFO("fs", "OpenDataStorageByDataId {:#x} ({} bytes)", id, data.size());
            r.PushInterface(Make<MemoryStorageService>(std::move(data)));
        });
        Reg(203, "OpenPatchDataStorageByCurrentProcess", [](Request& r) {
            r.PushInterface(Make<RomfsStorage>(GetRomfs()));
        });
        Reg(400, "OpenDeviceOperator", [](Request& r) { r.PushInterface(Make<IDeviceOperator>()); });
        Reg(500, "OpenSdCardDetectionEventNotifier",
            [](Request& r) { r.PushInterface(MakeStub("fs:IEventNotifier")); });
        Ok(1003, "DisableAutoSaveDataCreation");
        Ok(1004, "SetGlobalAccessLogMode");
        Reg(1005, "GetGlobalAccessLogMode", [](Request& r) { r.Push<u32>(0); });
        Reg(1006, "OutputAccessLogToSdCard", [](Request& r) {
            LOG_DEBUG("fs", "AccessLog: {}", r.ReadInString(0));
        });
        Ok(1011, "GetProgramIndexForAccessLog");
    }
};

} // namespace

fs::path ResolveRomfs(std::string_view rel) { return GetRomfs()->Resolve(rel); }
HostReadHook g_host_read_hook = nullptr;

void RegisterFs(ServiceManager& sm) {
    sm.RegisterService("fsp-srv", [] { return Make<FspSrv>(); });
}

} // namespace hle
