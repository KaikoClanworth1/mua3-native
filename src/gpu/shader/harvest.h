#pragma once
#include "common/common.h"

namespace gpu {

// FNV-1a style hash over 8-byte words; keys the shader cache, its dump manifest and the bytecode cache.
u64 Hash64(const void* data, size_t size);

namespace shader {

// Finds every vertex/pixel program shipped in the game data under `root` (KTGL keeps them raw, header included,
// inside SHADER/*.spkg|*.kps) and writes each one to `out` as <hash>.<vs|ps>.bin, the shader cache's manifest
// format, so they can all be compiled before they are first drawn. Returns the number of new programs.
size_t HarvestPrograms(const fs::path& root, const fs::path& out);

// The same for the level files, STAGE/<level>/<level>.pktf.ZL_ under `romfs`: zlib-packed, with ~100 programs that
// SHADER/ lacks (a level's own materials). `files` counts the files read; `damaged` those that do not unpack.
size_t HarvestStagePrograms(const fs::path& romfs, const fs::path& out, size_t* files = nullptr, size_t* damaged = nullptr);

// Unpacks a .ZL_ file: u32 unpacked size, then u32 length + zlib stream for each 32 KB. Empty when it is damaged.
std::vector<u8> UnpackZl(std::span<const u8> file);

} // namespace shader
} // namespace gpu
