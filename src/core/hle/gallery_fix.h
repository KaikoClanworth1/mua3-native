// The gallery (title screen > SYSTEM > GALLERY) counts 301 pictures, and the game as shipped can show 300: the
// picture "WASP (CLASSIC)" (record 242 of DATA/DataGallery.bin) is tied to a costume that was never given out.
// When the game reads that record, its unlock rule is replaced by the one the first story pictures use, so it
// opens with them. Nothing is written to the save or to the game's files; a mod's own DataGallery.bin is left alone
// unless the record is still the game's original.
#pragma once
#include <filesystem>

#include "common/common.h"

namespace hle::gallery_fix {

// After a RomFS read.
void PatchRomfsRead(const std::filesystem::path& host, u64 off, u8* dst, size_t n);

} // namespace hle::gallery_fix
