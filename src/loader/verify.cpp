#include "loader/verify.h"
#include <fstream>
#include <windows.h>
#include <bcrypt.h>
#include "loader/formats.h"
#include "loader/storage.h"

namespace loader {
namespace {

struct RomfsCheck {
    const char* path; // in romfs/
    u64 size;
    const char* sha256;
    char part;   // 'b' base game, 'u' update, 'm' both
    bool launch; // also checked at every start
};
#include "loader/verify_table.inc"

std::string Hex(const u8* p, size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; i++)
        s += d[p[i] >> 4], s += d[p[i] & 15];
    return s;
}

} // namespace

const char* const kRedumpAdvice =
    "Re-dump the base game and the 4.0.1 update, and make sure prod.keys matches your console.";

bool Sha256File(const fs::path& path, u8 out[32], u64* size) {
    std::ifstream f(path, std::ios::binary);
    if (!f)
        return false;
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0)
        return false;
    bool ok = BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0;
    std::vector<char> buf(1 << 20);
    u64 total = 0;
    while (ok && f) {
        f.read(buf.data(), std::streamsize(buf.size()));
        const auto n = f.gcount();
        if (n > 0) {
            ok = BCryptHashData(h, reinterpret_cast<PUCHAR>(buf.data()), ULONG(n), 0) == 0;
            total += u64(n);
        }
    }
    ok = ok && f.eof() && BCryptFinishHash(h, out, 32, 0) == 0;
    if (h)
        BCryptDestroyHash(h);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (size)
        *size = total;
    return ok;
}

std::string DataCheck::Message() const {
    std::string m = fmt::format("Your game files look damaged ({} of {} checks failed). {}", failed, checks, kRedumpAdvice);
    std::vector<std::string> parts;
    if (base)
        parts.push_back("the base game");
    if (update)
        parts.push_back("the 4.0.1 update");
    if (dlc)
        parts.push_back("the DLC");
    if (!parts.empty()) {
        m += parts.size() == 1 ? " The damaged part: " : " The damaged parts: ";
        for (size_t i = 0; i < parts.size(); i++)
            m += (i == 0 ? "" : i + 1 == parts.size() ? " and " : ", ") + parts[i];
        m += ".";
    }
    return m;
}

DataCheck CheckGameData(const fs::path& game_dir, bool launch) {
    DataCheck r;
    auto fail = [&](std::string line) {
        r.failed++;
        r.lines.push_back(std::move(line));
    };
    // 1. the game's code: exefs/main comes from the update (the recompiled game is version 4.0.1's)
    {
        r.checks++;
        std::ifstream f(game_dir / "exefs" / "main", std::ios::binary);
        u8 hdr[0x60]{};
        f.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
        if (!f || std::memcmp(hdr, "NSO0", 4) != 0) {
            fail("exefs/main: missing or not an NSO");
            r.update = true;
        } else if (const std::string id = Hex(hdr + 0x40, 0x20); id != kMainBuildId) {
            fail(fmt::format("exefs/main: build id {}, version 4.0.1's is {}", id.substr(0, 16), std::string(kMainBuildId).substr(0, 16)));
            r.update = true;
        }
    }
    // 2. RomFS files against the known hashes
    int bad_base = 0, bad_update = 0, bad_mixed = 0;
    for (const RomfsCheck& c : kRomfsChecks) {
        if (launch && !c.launch)
            continue;
        r.checks++;
        fs::path p = game_dir / "romfs";
        for (std::string_view rest = c.path; !rest.empty();) {
            const size_t s = rest.find('/');
            p /= std::string(rest.substr(0, s));
            rest = s == std::string_view::npos ? std::string_view() : rest.substr(s + 1);
        }
        u8 h[32];
        u64 size = 0;
        std::string why;
        if (!Sha256File(p, h, &size))
            why = "missing or unreadable";
        else if (size != c.size)
            why = fmt::format("{} bytes, expected {}", size, c.size);
        else if (Hex(h, 32) != c.sha256)
            why = "contents differ from the game's";
        if (why.empty())
            continue;
        fail(fmt::format("romfs/{} ({}): {}", c.path, c.part == 'b' ? "base game" : c.part == 'u' ? "update" : "base game + update", why));
        (c.part == 'b' ? bad_base : c.part == 'u' ? bad_update : bad_mixed)++;
    }
    r.base |= bad_base > 0;
    r.update |= bad_update > 0;
    if (bad_mixed && !bad_base && !bad_update) // (files made of both: either part)
        r.base = r.update = true;
    // 3. DLC: each image's RomFS header (a wrong key gives garbage there)
    std::error_code ec;
    for (auto& e : fs::directory_iterator(game_dir / "aoc", ec)) {
        if (e.path().extension() != ".romfs")
            continue;
        r.checks++;
        auto st = FileStorage::Open(e.path());
        if (!st || !ParseRomfs(*st)) {
            fail("aoc/" + e.path().filename().string() + ": RomFS header is invalid");
            r.dlc = true;
        }
    }
    return r;
}

} // namespace loader
