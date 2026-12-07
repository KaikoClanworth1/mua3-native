#pragma once
#include "common/common.h"

namespace loader {

// Dump checks (#29, #32, #35): a copy of the game data decrypted with a wrong key has the right files and sizes but
// garbage inside, and the game crashed at boot. These checks find it and say what to re-dump.
struct DataCheck {
    int checks = 0, failed = 0;
    bool base = false, update = false, dlc = false; // the parts that failed
    std::vector<std::string> lines;                 // one per failed check (for the log)
    // Set when Windows' hashing (BCrypt SHA-256) itself failed, e.g. under a Wine without it: the hash checks are
    // skipped then (never "damaged" because of it); sizes and the build id are still checked. Log it.
    std::string skipped;
    bool Ok() const { return failed == 0; }
    // "Your game files look damaged (N of M checks failed). Re-dump ... The damaged part: the base game."
    std::string Message() const;
};

// Checks the installed game data: exefs/main's build id (version 4.0.1), RomFS files against known SHA-256 hashes
// (loader/verify_table.inc) and the DLC images' headers. `launch`: only the few small files the game reads first
// (about 150 KB, every start); otherwise all of them (the setup, after installing: about 16 MB).
DataCheck CheckGameData(const fs::path& game_dir, bool launch);

// The advice of the message alone (for a check that cannot name the part).
extern const char* const kRedumpAdvice;
// For the log after a failed check: how someone sure of their copy starts anyway.
extern const char* const kSkipHint;

// SHA-256 of a whole file. Unreadable: the file is missing or cannot be read. ApiError: Windows' hashing failed
// (`why` says how); not the file's fault. MUA3_TEST_HASH_FAIL=1 forces ApiError (tests).
enum class HashResult { Ok, Unreadable, ApiError };
HashResult Sha256File(const fs::path& path, u8 out[32], std::string* why = nullptr);

} // namespace loader
