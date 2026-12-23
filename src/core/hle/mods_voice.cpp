#include "core/hle/mods_voice.h"

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <unordered_map>

#include <fmt/format.h>

namespace hle::mods {

namespace {

constexpr u32 kCue = 0x368C88BD, kSound = 0x70CBCCC5; // chunk types

u32 Get(const std::vector<u8>& d, size_t o) {
    u32 v;
    std::memcpy(&v, &d[o], 4);
    return v;
}

} // namespace

u64 PlaceVoices(std::vector<u8>& d, u64 package_size, std::vector<VoiceLine>& lines, std::vector<std::string>& log) {
    // The list: a 0x40 byte header, then chunks {type, size, id, ...}. A sound's chunk holds its rate (+0x38), length in
    // samples (+0x3C), and offset (+0x54) and size (+0x58) in the package.
    std::unordered_map<u32, size_t> sounds, cues;
    for (size_t o = 0x40; o + 12 <= d.size();) {
        const u32 type = Get(d, o), size = Get(d, o + 4);
        if (size < 12 || size > d.size() - o)
            break;
        if (type == kSound && size >= 0x60 && (Get(d, o + 12) & 0xFFFF0000) == 0x10000)
            sounds[Get(d, o + 8)] = o;
        else if (type == kCue)
            cues[Get(d, o + 8)] = o;
        o += size;
    }
    u64 end = package_size;
    for (VoiceLine& l : lines) {
        auto skip = [&](const char* why) { log.push_back(fmt::format("voice line {} is not used: {}", l.name, why)); };
        const std::string stem = l.name.substr(0, l.name.find('.'));
        char* stop = nullptr;
        const u32 id = u32(std::strtoul(stem.c_str(), &stop, 16));
        if (stem.empty() || stem.size() > 8 || *stop) {
            skip("its name is not a line's number (8 hex digits)");
            continue;
        }
        auto it = sounds.find(id);
        if (it == sounds.end()) // (the id of what plays the sound: its first sound)
            if (auto c = cues.find(id); c != cues.end())
                for (size_t o = c->second + 12, e = c->second + Get(d, c->second + 4); o + 4 <= e && it == sounds.end(); o += 4)
                    it = sounds.find(Get(d, o));
        if (it == sounds.end()) {
            skip("the game has no such line");
            continue;
        }
        u8 h[0x60]{};
        std::ifstream f(l.host, std::ios::binary);
        f.read(reinterpret_cast<char*>(h), sizeof(h));
        if (!f || std::memcmp(h, "KTSS", 4) != 0 || h[0x20] != 2 || h[0x29] != 1 || l.size > 0x10000000) {
            skip("not a one-channel KTSS sound");
            continue;
        }
        end = (end + 0x3F) & ~u64(0x3F);
        if (end + l.size > 0xFFFFFFFFull) {
            skip("the voice package is full");
            continue;
        }
        l.off = end;
        const u32 off = u32(end), size = u32(l.size);
        std::memcpy(&d[it->second + 0x38], &h[0x2C], 8); // rate, samples
        std::memcpy(&d[it->second + 0x54], &off, 4);
        std::memcpy(&d[it->second + 0x58], &size, 4);
        end += l.size;
    }
    return end;
}

} // namespace hle::mods
