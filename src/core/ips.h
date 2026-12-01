#pragma once
// IPS / IPS32 patches for the main NSO (exefs mods: <mod>\exefs\<build id>.ips), shared by the runtime
// (core/hle/mods_exefs.cpp, which writes them into guest memory) and the static recompiler (tools/recomp.cpp, which
// builds the patched functions from the same words), so both see exactly the same code.
//
// IPS offsets count from the start of the NSO file as Atmosphère and the emulators patch it: offset - 0x100 (the NSO
// header) is the offset in the loaded module. Records that touch the port's own frame-rate patches
// (core/main_code_patches.h) are refused, so the recompiler and the runtime agree on every word.
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "core/main_code_patches.h"

namespace ips {

struct Record {
    std::uint64_t offset = 0;        // module-relative (file offset - 0x100)
    std::vector<std::uint8_t> bytes; // what to write there
};

struct Patch {
    std::vector<Record> records;
    std::string error; // not empty: the file is not a valid IPS / IPS32 patch
};

inline Patch Parse(const std::vector<std::uint8_t>& d) {
    Patch p;
    const bool ips32 = d.size() >= 5 && std::memcmp(d.data(), "IPS32", 5) == 0;
    if (!ips32 && !(d.size() >= 5 && std::memcmp(d.data(), "PATCH", 5) == 0)) {
        p.error = "not an IPS file (no PATCH / IPS32 header)";
        return p;
    }
    const size_t w = ips32 ? 4 : 3;
    size_t i = 5;
    auto be = [&](size_t at, size_t n) {
        std::uint64_t v = 0;
        for (size_t k = 0; k < n; k++)
            v = (v << 8) | d[at + k];
        return v;
    };
    for (;;) {
        if (i + w > d.size()) {
            p.error = "truncated (no EOF marker)";
            return p;
        }
        if ((!ips32 && std::memcmp(&d[i], "EOF", 3) == 0) || (ips32 && std::memcmp(&d[i], "EEOF", 4) == 0))
            break;
        const std::uint64_t off = be(i, w);
        i += w;
        if (i + 2 > d.size()) {
            p.error = "truncated record";
            return p;
        }
        const size_t n = size_t(be(i, 2));
        i += 2;
        Record r;
        if (n == 0) { // run-length record
            if (i + 3 > d.size()) {
                p.error = "truncated record";
                return p;
            }
            r.bytes.assign(size_t(be(i, 2)), d[i + 2]);
            i += 3;
        } else {
            if (i + n > d.size()) {
                p.error = "truncated record";
                return p;
            }
            r.bytes.assign(d.begin() + i, d.begin() + i + n);
            i += n;
        }
        if (off < 0x100) {
            p.error = "a record patches the NSO header";
            return p;
        }
        r.offset = off - 0x100;
        if (!r.bytes.empty())
            p.records.push_back(std::move(r));
    }
    return p;
}

// True when [off, off + n) (module-relative) overlaps a word of the port's frame-rate patches or their literal slots.
inline bool TouchesPortPatches(std::uint64_t off, std::uint64_t n) {
    for (const auto& c : mua3patches::kCodePatches) {
        if (off < c.site + 4 && c.site < off + n)
            return true;
        const std::uint64_t slot_n = c.wide ? 8 : 4;
        if (off < c.slot + slot_n && c.slot < off + n)
            return true;
    }
    return false;
}

// Applies `p` to a module image (module-relative offsets; records outside `size` or over the port's own patches are
// skipped). Returns the number of records written.
inline size_t Apply(const Patch& p, std::uint8_t* image, std::uint64_t size) {
    size_t n = 0;
    for (const Record& r : p.records) {
        if (r.offset + r.bytes.size() > size || TouchesPortPatches(r.offset, r.bytes.size()))
            continue;
        std::memcpy(image + r.offset, r.bytes.data(), r.bytes.size());
        n++;
    }
    return n;
}

} // namespace ips
