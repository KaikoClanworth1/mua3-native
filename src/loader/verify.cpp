#include "loader/verify.h"
#include <fstream>
#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#else
#include "crypto/sha256.h"
#endif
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
const char* const kSkipHint =
    "If you are sure your copy is fine, set the environment variable MUA3_SKIP_DATA_CHECK=1 to start without this check.";

HashResult Sha256File(const fs::path& path, u8 out[32], std::string* why) {
    std::ifstream f(path, std::ios::binary);
    if (!f)
        return HashResult::Unreadable;
#ifndef _WIN32
    if (std::getenv("MUA3_TEST_HASH_FAIL")) {
        if (why)
            *why = "SHA-256 failed (test)";
        return HashResult::ApiError;
    }
    crypto::Sha256 sha;
    std::vector<char> block(1 << 20);
    while (f) {
        f.read(block.data(), std::streamsize(block.size()));
        if (const auto n = f.gcount(); n > 0)
            sha.Update(block.data(), size_t(n));
    }
    if (!f.eof())
        return HashResult::Unreadable;
    sha.Final(out);
    return HashResult::Ok;
#else
    auto api = [&](const char* step, long status) {
        if (why)
            *why = fmt::format("{} failed (NTSTATUS {:#010x})", step, u32(status));
        return HashResult::ApiError;
    };
    // (tests: a name BCrypt does not know, so the real error path runs)
    const wchar_t* alg_name = std::getenv("MUA3_TEST_HASH_FAIL") ? L"MUA3_NO_SUCH_HASH" : BCRYPT_SHA256_ALGORITHM;
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    if (const NTSTATUS st = BCryptOpenAlgorithmProvider(&alg, alg_name, nullptr, 0); st != 0)
        return api("BCryptOpenAlgorithmProvider(SHA256)", st);
    HashResult r = HashResult::Ok;
    if (const NTSTATUS st = BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0); st != 0)
        r = api("BCryptCreateHash", st);
    std::vector<char> buf(1 << 20);
    while (r == HashResult::Ok && f) {
        f.read(buf.data(), std::streamsize(buf.size()));
        if (const auto n = f.gcount(); n > 0)
            if (const NTSTATUS st = BCryptHashData(h, reinterpret_cast<PUCHAR>(buf.data()), ULONG(n), 0); st != 0)
                r = api("BCryptHashData", st);
    }
    if (r == HashResult::Ok && !f.eof())
        r = HashResult::Unreadable;
    if (r == HashResult::Ok)
        if (const NTSTATUS st = BCryptFinishHash(h, out, 32, 0); st != 0)
            r = api("BCryptFinishHash", st);
    if (h)
        BCryptDestroyHash(h);
    BCryptCloseAlgorithmProvider(alg, 0);
    return r;
#endif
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
        // the size first (no hashing needed), then the contents unless Windows' hashing failed earlier
        std::error_code fec;
        const u64 size = fs::file_size(p, fec);
        std::string why;
        if (fec)
            why = "missing or unreadable";
        else if (size != c.size)
            why = fmt::format("{} bytes, expected {}", size, c.size);
        else if (r.skipped.empty()) {
            u8 h[32];
            std::string api_error;
            switch (Sha256File(p, h, &api_error)) {
            case HashResult::Ok:
                if (Hex(h, 32) != c.sha256)
                    why = "contents differ from the game's";
                break;
            case HashResult::Unreadable: why = "missing or unreadable"; break;
            case HashResult::ApiError: r.skipped = "Windows' SHA-256 hashing is not available: " + api_error; break;
            }
        }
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
