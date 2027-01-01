#include "core/hle/gallery_fix.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace hle::gallery_fix {

namespace {

// Record 242, 36 bytes a record: +4 the unlock kind, +8 its argument.
constexpr u64 kAt = 242 * 36 + 4;
constexpr u8 kOriginal[8] = {0x0e, 0, 0, 0, 0x2d, 0, 0, 0}; // kind 14 (a costume), costume 45
constexpr u8 kPatched[8] = {0x03, 0, 0, 0, 0x01, 0, 0, 0};  // kind 3, argument 1 (as 15 other pictures)

} // namespace

void PatchRomfsRead(const std::filesystem::path& host, u64 off, u8* dst, size_t n) {
    if (off >= kAt + sizeof(kOriginal) || kAt >= off + n)
        return;
    if (host.filename() != "DataGallery.bin")
        return;
    static const bool off_switch = std::getenv("MUA3_NO_GALLERY_FIX") != nullptr;
    if (off_switch)
        return;
    const u64 a = std::max(off, kAt), b = std::min<u64>(off + n, kAt + sizeof(kOriginal));
    if (std::memcmp(dst + (a - off), kOriginal + (a - kAt), size_t(b - a)) != 0)
        return;
    std::memcpy(dst + (a - off), kPatched + (a - kAt), size_t(b - a));
}

} // namespace hle::gallery_fix
