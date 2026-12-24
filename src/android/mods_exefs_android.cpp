// Exefs mods on Android: IPS patches of main (mods/<mod>/exefs/<build id>.ips), docs/mods.md "Code patches".
//
// The game's code runs here as it is (core/cpu/direct), so a code patch needs nothing built: its records are written
// into main when it is loaded, before the scan that prepares the code for running (system calls, thread pointer) and
// before any of it runs. The checks are the ones the Windows side makes (core/hle/mods_exefs.cpp): the patch must be
// for this build of main, records over the port's own frame-rate patches are refused, and records that rename the
// game's system functions (to send its calls to a mod's code module, exefs/subsdk8) are left out, since that module
// is not loaded here.
#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "common/common.h"
#include "core/cpu/cpu.h"
#include "core/hle/mods.h"
#include "core/hle/mods_exefs.h"
#include "core/ips.h"
#include "core/memory.h"

namespace hle::mods {

namespace {

std::string U8(const fs::path& p) {
    const auto s = p.u8string();
    return std::string(s.begin(), s.end());
}

std::string Upper(std::string s) {
    for (char& c : s)
        if (c >= 'a' && c <= 'z')
            c = char(c - 32);
    return s;
}

struct Item {
    std::string mod;
    fs::path file;
    ips::Patch patch;
    size_t code = 0, data = 0, refused = 0;
};

// The names and symbols main's imports are linked by (.dynsym and .dynstr), as offsets in main; empty when not found.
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

void ApplyExefs(core::Memory& mem, cpu::CoreFactory&, u64 base, u64 text_size, u64 image_size, std::span<const u8> build_id,
                const fs::path&) {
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
    std::vector<Item> items; // every enabled mod's patches of this build of main, in load order
    for (Mod& m : mods) {
        if (!m.enabled || m.ips.empty())
            continue;
        for (const fs::path& f : m.ips) {
            const std::string stem = Upper(U8(f.stem()));
            if (stem.size() < 16 || bid.rfind(stem.substr(0, std::min(stem.size(), bid.size())), 0) != 0) {
                log.push_back(fmt::format("{}: exefs/{} is for another game version (build id {}; this game's is {}): skipped",
                                          m.name, U8(f.filename()), stem, bid.substr(0, 32)));
                LOG_WARN("Mods", "{}", log.back());
                continue;
            }
            Item it;
            it.mod = m.name;
            it.file = f;
            it.patch = ips::Parse(common::ReadFile(f));
            if (!it.patch.error.empty()) {
                log.push_back(fmt::format("{}: exefs/{}: {}: skipped", m.name, U8(f.filename()), it.patch.error));
                LOG_WARN("Mods", "{}", log.back());
                continue;
            }
            if (std::erase_if(it.patch.records, [&](const ips::Record& r) {
                    return r.offset < imports.second && r.offset + r.bytes.size() > imports.first;
                })) {
                log.push_back(fmt::format("{}: exefs/{} replaces some of the game's system functions with a code module "
                                          "that can't run here: that part is left out", m.name, U8(f.filename())));
                LOG_WARN("Mods", "{}", log.back());
                if (it.patch.records.empty())
                    continue;
            }
            // (a record past the end of main would be written into whatever is mapped behind it)
            if (std::erase_if(it.patch.records, [&](const ips::Record& r) { return r.offset + r.bytes.size() > image_size; })) {
                log.push_back(fmt::format("{}: exefs/{} has records past the end of the game's code: those are left out", m.name,
                                          U8(f.filename())));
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
    // Two mods that write different values to the same byte: the later one wins, as with game files.
    {
        std::map<u64, std::pair<std::string, u8>> owner;
        std::set<std::string> said;
        for (const Item& it : items)
            for (const ips::Record& r : it.patch.records)
                for (u64 a = r.offset; a < r.offset + r.bytes.size(); a++) {
                    const u8 b = r.bytes[size_t(a - r.offset)];
                    auto [o, fresh] = owner.try_emplace(a, it.mod, b);
                    if (!fresh && o->second.first != it.mod && o->second.second != b &&
                        said.insert(o->second.first + "|" + it.mod).second) {
                        log.push_back(fmt::format("conflict: {} and {} patch the same code (main+{:#x}): {} wins", o->second.first,
                                                  it.mod, a, it.mod));
                        LOG_WARN("Mods", "{}", log.back());
                    }
                    o->second = {it.mod, b};
                }
    }
    std::map<std::string, int> patched;
    for (const Item& it : items) {
        size_t n = 0;
        for (const ips::Record& r : it.patch.records) {
            if (ips::TouchesPortPatches(r.offset, r.bytes.size()))
                continue;
            mem.WriteBlock(base + r.offset, r.bytes.data(), r.bytes.size());
            n++;
        }
        patched[it.mod] += int(n);
        log.push_back(fmt::format("{}: exefs/{}: {} records written ({} code, {} data{})", it.mod, U8(it.file.filename()), n, it.code,
                                  it.data,
                                  it.refused ? fmt::format(", {} refused: they touch the port's own patches", it.refused) : ""));
        LOG_INFO("Mods", "{}", log.back());
    }
    for (Mod& m : mods)
        if (auto p = patched.find(m.name); p != patched.end())
            m.patched = p->second;
    SetExefsResult(std::move(mods), std::move(log));
}

} // namespace hle::mods
