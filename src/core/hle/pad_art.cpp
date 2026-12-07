// Pad art (pad_art.h): the deltas of pad_art_data.cpp applied onto the player's own textures.
#include "core/hle/pad_art.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <string>

#include "core/hle/menu_label.h"
#include "core/hle/pad_art_data.h"
#include "core/hle/prompts.h"

namespace hle::pad_art {
namespace {

constexpr int kIcon = 64;
constexpr size_t kIconBytes = size_t(kIcon) * kIcon * 4, kIconBlocks = size_t(kIcon / 4) * (kIcon / 4) * 16;
constexpr std::string_view kPackFile = "80_button_icon.ext.kslt";

// LZ4 block format (a token, literals, a 16-bit distance, a match)
bool Unpack(const u8* src, size_t n, std::vector<u8>& out, size_t size) {
    out.clear();
    out.reserve(size);
    size_t i = 0;
    auto more = [&](size_t& len) {
        for (u8 b = 255; b == 255;) {
            if (i >= n)
                return false;
            b = src[i++];
            len += b;
        }
        return true;
    };
    while (i < n) {
        const u8 tok = src[i++];
        size_t lit = tok >> 4;
        if (lit == 15 && !more(lit))
            return false;
        if (i + lit > n || out.size() + lit > size)
            return false;
        out.insert(out.end(), src + i, src + i + lit);
        i += lit;
        if (i >= n)
            break;
        if (i + 2 > n)
            return false;
        const size_t off = size_t(src[i]) | size_t(src[i + 1]) << 8;
        i += 2;
        size_t len = tok & 15;
        if (len == 15 && !more(len))
            return false;
        len += 4;
        if (off == 0 || off > out.size() || out.size() + len > size)
            return false;
        const size_t at = out.size();
        out.resize(at + len);
        for (size_t k = 0; k < len; k++)
            out[at + k] = out[at + k - off];
    }
    return out.size() == size;
}

const std::vector<u8>& Raw() {
    static std::vector<u8> raw;
    static std::once_flag once;
    std::call_once(once, [] {
        if (!Unpack(data::kPacked, data::kPackedSize, raw, data::kRawSize)) {
            LOG_WARN("Prompts", "pad art did not unpack: the pads keep the drawn icons");
            raw.clear();
        }
    });
    return raw;
}

const data::Entry* Find(int set, std::string_view file, std::string_view texture) {
    for (u32 i = 0; i < data::kEntryCount; i++) {
        const data::Entry& e = data::kEntries[i];
        if (e.set == set && e.layout == 2 && file == e.file && texture == e.texture)
            return &e;
    }
    return nullptr;
}

// One BC3 block to 16 RGBA pixels (by row)
void DecodeBlock(const u8* b, u8* out) {
    u8 al[8];
    al[0] = b[0], al[1] = b[1];
    for (int i = 1; i < 7; i++)
        al[i + 1] = al[0] > al[1] ? u8(((7 - i) * al[0] + i * al[1]) / 7) : i < 5 ? u8(((5 - i) * al[0] + i * al[1]) / 5) : u8(i == 5 ? 0 : 255);
    u64 abits = 0;
    for (int i = 0; i < 6; i++)
        abits |= u64(b[2 + i]) << (8 * i);
    const u16 c0 = u16(b[8] | b[9] << 8), c1 = u16(b[10] | b[11] << 8);
    u8 pal[4][3];
    auto expand = [](u16 c, u8* o) {
        o[0] = u8(((c >> 11) & 31) * 255 / 31), o[1] = u8(((c >> 5) & 63) * 255 / 63), o[2] = u8((c & 31) * 255 / 31);
    };
    expand(c0, pal[0]);
    expand(c1, pal[1]);
    for (int k = 0; k < 3; k++) { // (BC3 colour blocks always have four colours)
        pal[2][k] = u8((2 * pal[0][k] + pal[1][k]) / 3);
        pal[3][k] = u8((pal[0][k] + 2 * pal[1][k]) / 3);
    }
    const u32 cbits = u32(b[12]) | u32(b[13]) << 8 | u32(b[14]) << 16 | u32(b[15]) << 24;
    for (int i = 0; i < 16; i++) {
        const u8* c = pal[(cbits >> (2 * i)) & 3];
        out[i * 4] = c[0], out[i * 4 + 1] = c[1], out[i * 4 + 2] = c[2];
        out[i * 4 + 3] = al[(abits >> (3 * i)) & 7];
    }
}

std::vector<u8> EncodeBlock(const u8* px) {
    std::vector<float> f(64);
    for (int i = 0; i < 64; i++)
        f[i] = float(px[i]);
    return menu::EncodeBC3Rgba(f, 4, 4);
}

// A 64 x 64 pack icon's blocks to RGBA
Rgba DecodeIcon(const u8* blocks) {
    Rgba out(kIconBytes);
    u8 px[64];
    for (int by = 0; by < kIcon / 4; by++)
        for (int bx = 0; bx < kIcon / 4; bx++) {
            DecodeBlock(blocks + (size_t(by) * (kIcon / 4) + bx) * 16, px);
            for (int y = 0; y < 4; y++)
                std::memcpy(&out[(size_t(by * 4 + y) * kIcon + bx * 4) * 4], px + y * 16, 16);
        }
    return out;
}

// The entry's changed blocks, one after another: f(block index, its 64 bytes)
template <typename F>
bool EachChanged(const data::Entry& e, F&& f) {
    const std::vector<u8>& raw = Raw();
    const size_t nb = size_t((e.w + 3) / 4) * ((e.h + 3) / 4), bits = (nb + 7) / 8;
    if (raw.empty() || size_t(e.offset) + bits + size_t(e.blocks) * 64 > raw.size())
        return false;
    const u8* mask = raw.data() + e.offset;
    const u8* px = mask + bits;
    for (size_t b = 0; b < nb; b++)
        if (mask[b / 8] >> (b % 8) & 1) {
            f(b, px);
            px += 64;
        }
    return true;
}

// The pack icon the entry makes: its base decoded, the changed blocks put in
Rgba Apply(const data::Entry& e, const std::function<const u8*(std::string_view)>& game_blocks) {
    if (e.w != kIcon || e.h != kIcon)
        return {};
    Rgba out(kIconBytes, 0);
    if (e.base[0]) {
        const u8* base = game_blocks(e.base);
        if (!base)
            return {};
        out = DecodeIcon(base);
    }
    const bool ok = EachChanged(e, [&](size_t b, const u8* px) {
        const size_t bx = b % (kIcon / 4), by = b / (kIcon / 4);
        for (int y = 0; y < 4; y++)
            std::memcpy(&out[((by * 4 + y) * kIcon + bx * 4) * 4], px + y * 16, 16);
    });
    return ok ? out : Rgba{};
}

// The symbol's yellow to the orange the game marks a held button with
void ToHold(Rgba& px) {
    for (size_t i = 0; i + 3 < px.size(); i += 4) {
        const int r = px[i], g = px[i + 1], b = px[i + 2];
        if (r > 140 && g > 120 && b < 120 && r - b > 90) {
            const float k = std::min(1.0f, std::max(r, g) / 240.0f);
            px[i] = u8(255 * k), px[i + 1] = u8(96 * k), px[i + 2] = u8(16 * k);
        }
    }
}

bool EndsWith(std::string_view s, std::string_view tail) { return s.size() >= tail.size() && s.substr(s.size() - tail.size()) == tail; }

} // namespace

Rgba Icon(Pad pad, std::string_view game_icon, int layout, const std::function<const u8*(std::string_view)>& game_blocks) {
    if (Raw().empty() || !game_blocks)
        return {};
    const int set = pad == Pad::PlayStation ? 1 : 0;
    const bool hold = EndsWith(game_icon, "_hold");
    const std::string base(hold ? game_icon.substr(0, game_icon.size() - 5) : game_icon);
    const bool face = base == "btn_A_icon" || base == "btn_B_icon" || base == "btn_X_icon" || base == "btn_Y_icon";
    auto own = [&](std::string_view name) { // the game's own icon
        const u8* b = game_blocks(name);
        return b ? DecodeIcon(b) : Rgba{};
    };
    // The set is drawn for Switch positions (the game's A, the right button, shows Xbox B / PlayStation circle).
    if (face && layout == 0) {
        if (pad == Pad::Xbox)
            return own(game_icon); // by letter an Xbox pad's letters are the game's own
        // PlayStation by letter: the game's A is the bottom button, the set's "B" (cross); X and Y likewise
        const char* other = base == "btn_A_icon" ? "btn_B_icon" : base == "btn_B_icon" ? "btn_A_icon" : base == "btn_X_icon" ? "btn_Y_icon" : "btn_X_icon";
        const data::Entry* e = Find(set, kPackFile, other);
        if (!e)
            return {};
        Rgba px = Apply(*e, game_blocks);
        if (hold)
            ToHold(px);
        return px;
    }
    if (const data::Entry* e = Find(set, kPackFile, game_icon))
        return Apply(*e, game_blocks);
    if (hold) { // no held version in the set: its plain one in orange
        if (const data::Entry* e = Find(set, kPackFile, base)) {
            Rgba px = Apply(*e, game_blocks);
            ToHold(px);
            return px;
        }
    }
    // Not in the set. The bumpers of an Xbox pad (the game's say L / R) and the lone + / - come from prompt_art;
    // the rest of the pad's buttons (sticks, d-pad, the one-lit diamonds) are right as the game has them.
    if (base == "btn_L_icon" || base == "btn_R_icon" || base == "btn_Plus_JOY_icon" || base == "btn_Minus_JOY_icon" ||
        base == "btn_HOME_icon" || base == "btn_Capture_icon" || base == "btn_SL_icon" || base == "btn_SR_icon" || base == "skull_icon")
        return {};
    return own(game_icon);
}

namespace {

struct Patch {
    u64 off;
    std::vector<u8> bytes;
};
std::mutex g_mutex;
std::map<std::pair<std::string, int>, std::vector<Patch>> g_patches; // (file, set and layout) -> its textures' new pixels

struct Tex {
    std::string name;
    u64 at; // the texture's header
    u32 fmt, w, h, size;
};

std::vector<Tex> ParseKslt(const std::vector<u8>& d) {
    std::vector<Tex> out;
    auto u32at = [&](size_t o) { u32 v = 0; if (o + 4 <= d.size()) std::memcpy(&v, &d[o], 4); return v; };
    if (d.size() < 0x40 || std::memcmp(d.data(), "TLSK3100", 8) != 0)
        return out;
    const u32 n = u32at(8), params = u32at(0x10);
    const size_t table = 0x40 + size_t(params);
    size_t p = table + 0x14 * size_t(n);
    for (u32 i = 0; i < n && p < d.size(); i++) {
        const size_t e = std::find(d.begin() + p, d.end(), u8(0)) - d.begin();
        Tex t;
        t.name.assign(d.begin() + p, d.begin() + e);
        p = e + 1;
        t.at = u32at(table + 0x14 * i);
        if (t.at + 0x48 > d.size())
            continue;
        u16 w, h;
        std::memcpy(&w, &d[t.at + 4], 2);
        std::memcpy(&h, &d[t.at + 6], 2);
        t.fmt = u32at(t.at), t.w = w, t.h = h, t.size = u32at(t.at + 0x1c);
        if (t.at + 0x48 + t.size <= d.size())
            out.push_back(std::move(t));
    }
    return out;
}

std::vector<Patch> BuildPatches(const std::filesystem::path& host, const std::string& file, int set, int layout) {
    std::vector<Patch> out;
    std::map<std::string, size_t> made; // texture -> its patch (an entry for one layout goes onto the entry for both)
    std::vector<u8> d;
    {
        std::ifstream f(host, std::ios::binary);
        if (!f)
            return out;
        d.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    const std::vector<Tex> texs = ParseKslt(d);
    auto find = [&](std::string_view name) -> const Tex* {
        for (const Tex& t : texs)
            if (t.name == name)
                return &t;
        return nullptr;
    };
    for (u32 i = 0; i < data::kEntryCount; i++) {
        const data::Entry& e = data::kEntries[i];
        if (e.set != set || (e.layout != 2 && e.layout != layout) || file != e.file)
            continue;
        const Tex* t = find(e.texture);
        const Tex* base = e.base[0] ? find(e.base) : t;
        const u32 bw = (u32(e.w) + 3) / 4, bh = (u32(e.h) + 3) / 4;
        const u32 want = e.kind == 0 ? bw * bh * 16 : u32(e.w) * e.h * 4;
        // (a mod's texture of another size or format is left alone)
        auto fits = [&](const Tex* x) { return x && x->w == e.w && x->h == e.h && x->size == want && x->fmt == (e.kind == 0 ? 3u : 0u); };
        if (!fits(t) || !fits(base))
            continue;
        const auto prev = made.find(e.texture);
        if (prev == made.end()) {
            Patch fresh;
            fresh.off = t->at + 0x48;
            fresh.bytes.assign(d.begin() + base->at + 0x48, d.begin() + base->at + 0x48 + want);
            made[e.texture] = out.size();
            out.push_back(std::move(fresh));
        }
        Patch& p = out[made[e.texture]];
        const bool ok = EachChanged(e, [&](size_t b, const u8* px) {
            if (e.kind == 0) {
                const std::vector<u8> blk = EncodeBlock(px);
                if (blk.size() == 16)
                    std::memcpy(&p.bytes[b * 16], blk.data(), 16);
                return;
            }
            const u32 bx = u32(b % bw), by = u32(b / bw);
            for (u32 y = 0; y < 4 && by * 4 + y < e.h; y++)
                for (u32 x = 0; x < 4 && bx * 4 + x < e.w; x++) {
                    const u8* s = px + (y * 4 + x) * 4;
                    u8* o = &p.bytes[(size_t(by * 4 + y) * e.w + bx * 4 + x) * 4];
                    o[0] = s[2], o[1] = s[1], o[2] = s[0], o[3] = s[3]; // the game's order: B G R A
                }
        });
        if (!ok)
            LOG_WARN("Prompts", "pad art: {} of {} is damaged", e.texture, file);
    }
    LOG_INFO("Prompts", "pad art: {} texture(s) of {} for the {} pad", out.size(), file, set ? "PlayStation" : "Xbox");
    return out;
}

bool HasEntries(std::string_view file) {
    if (file == kPackFile)
        return false;
    for (u32 i = 0; i < data::kEntryCount; i++)
        if (file == data::kEntries[i].file)
            return true;
    return false;
}

} // namespace

void PatchRomfsRead(const std::filesystem::path& host, u64 off, u8* dst, size_t n) {
    const std::string file = host.filename().string();
    if (!HasEntries(file))
        return;
    prompts::Device dev = prompts::CurrentDevice();
    if (dev == prompts::Device::Switch || dev == prompts::Device::Keyboard)
        dev = prompts::ConnectedPad(); // (the title screen before any touch, or the keyboard in use: the pad plugged in)
    if (dev != prompts::Device::PlayStation && dev != prompts::Device::Xbox)
        return;
    const int set = dev == prompts::Device::PlayStation ? 1 : 0;
    if (Raw().empty())
        return;
    std::lock_guard lk(g_mutex);
    const std::string key = host.string(); // (the file as served: the game's, or a mod's)
    const int layout = prompts::CurrentLayout() == 1 ? 1 : 0; // (the diagram's face buttons follow BUTTONS)
    auto it = g_patches.find({key, set * 2 + layout});
    if (it == g_patches.end())
        it = g_patches.emplace(std::make_pair(key, set * 2 + layout), BuildPatches(host, file, set, layout)).first;
    for (const Patch& p : it->second) {
        if (off >= p.off + p.bytes.size() || p.off >= off + n)
            continue;
        const u64 a = std::max(off, p.off), b = std::min(off + n, p.off + p.bytes.size());
        std::memcpy(dst + (a - off), p.bytes.data() + (a - p.off), size_t(b - a));
    }
}

} // namespace hle::pad_art
