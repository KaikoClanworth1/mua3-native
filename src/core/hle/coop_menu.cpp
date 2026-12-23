// The CO-OP mode screen for PCs (coop_menu.h).
//
// The screen (main, 4.0.1): class vtable main+0x2113d60; three items, 32 bytes each from the parts array at
// this+0xc0: 0 OFFLINE, 1 ONLINE, 2 LOCAL (labels mes_system 0x2d8571 / 0x80a5f / 0x3e6295, set by vfunc +0x458
// main+0x739070; lines 0x619b1 / 0x1f4d9f / 0x1598d5 from the table main+0x1a3d510). A (vfunc +0x228, main+0x738d10):
// with the screen ready (this+0xbc == 1) the cursor (this+0xb0, vfunc +0x70) picks the item; ONLINE and LOCAL first
// ask the system (main+0x3ee500 / 0x3ee540) and, when it says no, play sound 0x8de37b5e (main+0x563690 on
// *[main+0x2188cc0] + 0x168) and stay. The icons are 240 x 240 BC3 textures of 30_online_parts.ext.kslt
// (offline_mark_off/on, Internet_mark_off/on, local_mark_off/on).
#include "core/hle/coop_menu.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "core/cpu/cpu.h"
#include "core/hle/menu_guest.h"
#include "core/hle/menu_label.h"
#include "core/hle/online.h"
#include "core/kernel/kernel.h"
#include "core/memory.h"

namespace hle::coop_menu {
namespace {

using recomp::State;

constexpr u64 kSelectA = 0x738d10;       // vfunc +0x228 (this)
constexpr u64 kSelectVtable = 0x2113d60;
constexpr u64 kPlaySound = 0x563690;     // (sound player, id)
constexpr u64 kSoundVar = 0x2188cc0;     // GOT entry: the sound player is at *this + 0x168
constexpr u32 kSoundNo = 0x8de37b5e;     // the game's "not available" sound
constexpr u64 kOnlineFlag = 0x3ee500;    // (0) -> the save flag ONLINE needs, same form
constexpr u64 kLocalFlag = 0x3ee540;     // (0) -> the save flag LOCAL needs (bits 0-1 set: open)
constexpr u32 kItemOnline = 1, kItemLocal = 2;

core::Memory* g_mem = nullptr;
u64 g_main = 0;
cpu::FunctionOverride g_hook;

u64 R64(u64 a) { return g_mem->Read<u64>(a); }
u32 R32(u64 a) { return g_mem->Read<u32>(a); }

void SelectA(State& s) {
    const u64 screen = s.x[0];
    if (R32(screen + 0xbc) == 1) {
        const u64 cursor = R64(screen + 0xb0);
        const u32 item = u32(menu::GuestCall(s, R64(R64(cursor) + 0x70), {cursor}));
        if (item == kItemOnline && online::Enabled()) {
            // as LAN below: no story unlock needed, the flag is set only while the game decides
            const u64 flag = menu::GuestCall(s, g_main + kOnlineFlag, {0});
            const u8 old = g_mem->Read<u8>(flag);
            if (!(old & 3))
                g_mem->Write<u8>(flag, u8(old | 1));
            menu::RunOriginal(s, g_hook);
            if (!(old & 3))
                g_mem->Write<u8>(flag, old);
            LOG_INFO("Coop", "ONLINE chosen (story flag {:#x})", old);
            return;
        }
        if (item == kItemOnline) {
            LOG_INFO("Coop", "ONLINE is not available: A refused");
            menu::GuestCall(s, g_main + kPlaySound, {R64(g_main + kSoundVar) + 0x168, kSoundNo});
            menu::GuestReturn(s, 0);
            return;
        }
        if (item == kItemLocal) {
            // LOCAL (LAN) is open only with a story flag set; LAN play needs no unlock: the flag is set while the
            // game decides, then put back, so the save is not changed
            const u64 flag = menu::GuestCall(s, g_main + kLocalFlag, {0});
            const u8 old = g_mem->Read<u8>(flag);
            if (!(old & 3))
                g_mem->Write<u8>(flag, u8(old | 1));
            menu::RunOriginal(s, g_hook);
            if (!(old & 3))
                g_mem->Write<u8>(flag, old);
            LOG_INFO("Coop", "LAN chosen (story flag {:#x})", old);
            return;
        }
    }
    menu::RunOriginal(s, g_hook);
}

// ---------------------------------------------------------------- icons
constexpr int kN = 240;
using Rgba = std::vector<u8>;

void DecodeBC3(const u8* b, int w, int h, Rgba& out) {
    out.assign(size_t(w) * h * 4, 0);
    for (int by = 0; by < h / 4; by++)
        for (int bx = 0; bx < w / 4; bx++, b += 16) {
            u8 al[8] = {b[0], b[1]};
            for (int i = 1; i < 7; i++)
                al[i + 1] = al[0] > al[1] ? u8(((7 - i) * al[0] + i * al[1]) / 7)
                            : i < 5      ? u8(((5 - i) * al[0] + i * al[1]) / 5)
                                         : u8(i == 5 ? 0 : 255);
            u64 abits = 0;
            for (int i = 0; i < 6; i++)
                abits |= u64(b[2 + i]) << (8 * i);
            const u16 c[2] = {u16(b[8] | b[9] << 8), u16(b[10] | b[11] << 8)};
            int pal[4][3];
            for (int k = 0; k < 2; k++)
                pal[k][0] = ((c[k] >> 11) & 31) * 255 / 31, pal[k][1] = ((c[k] >> 5) & 63) * 255 / 63,
                pal[k][2] = (c[k] & 31) * 255 / 31;
            for (int k = 0; k < 3; k++)
                pal[2][k] = (2 * pal[0][k] + pal[1][k]) / 3, pal[3][k] = (pal[0][k] + 2 * pal[1][k]) / 3;
            const u32 cbits = u32(b[12]) | u32(b[13]) << 8 | u32(b[14]) << 16 | u32(b[15]) << 24;
            for (int i = 0; i < 16; i++) {
                u8* o = &out[(size_t(by * 4 + i / 4) * w + bx * 4 + i % 4) * 4];
                const int* p = pal[(cbits >> (2 * i)) & 3];
                o[0] = u8(p[0]), o[1] = u8(p[1]), o[2] = u8(p[2]), o[3] = al[(abits >> (3 * i)) & 7];
            }
        }
}

// Signed distances (negative inside) on the 240 x 240 grid, at pixel centres.
using Field = std::vector<float>;
Field Make(const std::function<float(float, float)>& f) {
    Field d(size_t(kN) * kN);
    for (int y = 0; y < kN; y++)
        for (int x = 0; x < kN; x++)
            d[size_t(y) * kN + x] = f(x + 0.5f, y + 0.5f);
    return d;
}
float Box(float x, float y, float cx, float cy, float hw, float hh, float r) {
    const float qx = std::abs(x - cx) - (hw - r), qy = std::abs(y - cy) - (hh - r);
    return std::hypot(std::max(qx, 0.0f), std::max(qy, 0.0f)) + std::min(std::max(qx, qy), 0.0f) - r;
}
float Circle(float x, float y, float cx, float cy, float r) { return std::hypot(x - cx, y - cy) - r; }
float Seg(float x, float y, float ax, float ay, float bx, float by, float r) {
    const float px = x - ax, py = y - ay, dx = bx - ax, dy = by - ay;
    const float h = std::clamp((px * dx + py * dy) / (dx * dx + dy * dy), 0.0f, 1.0f);
    return std::hypot(px - dx * h, py - dy * h) - r;
}
float Sub(float a, float b) { return std::max(a, -b); }

// A monitor: frame (w x h, its top at `top`), a neck and a foot.
float Monitor(float x, float y, float cx, float top, float w, float h, float t, float neck, float foot) {
    const float frame = Sub(Box(x, y, cx, top + h / 2, w / 2, h / 2, 10), Box(x, y, cx, top + h / 2, w / 2 - t, h / 2 - t, 4));
    const float stem = Box(x, y, cx, top + h + neck / 2, w * 0.07f, neck / 2 + 1, 0);
    const float base = Box(x, y, cx, top + h + neck + foot / 2, w * 0.26f, foot / 2, foot / 2);
    return std::min({frame, stem, base});
}
// A gamepad: body and grips, with a d-pad and four buttons cut out.
float Gamepad(float x, float y, float cx, float cy, float s) {
    const float body = std::min({Box(x, y, cx, cy - 4 * s, 40 * s, 17 * s, 14 * s), Circle(x, y, cx - 26 * s, cy + 8 * s, 13 * s),
                                 Circle(x, y, cx + 26 * s, cy + 8 * s, 13 * s)});
    const float dpad = std::min(Box(x, y, cx - 21 * s, cy - 4 * s, 9 * s, 3.2f * s, 1), Box(x, y, cx - 21 * s, cy - 4 * s, 3.2f * s, 9 * s, 1));
    const float btn = std::min({Circle(x, y, cx + 21 * s, cy - 10 * s, 4 * s), Circle(x, y, cx + 21 * s, cy + 2 * s, 4 * s),
                                Circle(x, y, cx + 15 * s, cy - 4 * s, 4 * s), Circle(x, y, cx + 27 * s, cy - 4 * s, 4 * s)});
    return Sub(Sub(body, dpad), btn);
}
float OfflineShape(float x, float y) { // one monitor, two pads
    return std::min({Monitor(x, y, 120, 22, 196, 122, 14, 16, 12), Gamepad(x, y, 58, 204, 1.05f), Gamepad(x, y, 182, 204, 1.05f)});
}
float LanShape(float x, float y) { // two PCs cabled to a switch
    const float pcs = std::min(Monitor(x, y, 62, 34, 104, 74, 11, 14, 10), Monitor(x, y, 178, 34, 104, 74, 11, 14, 10));
    const float ports = std::min({Box(x, y, 106, 199, 5, 5, 1), Box(x, y, 120, 199, 5, 5, 1), Box(x, y, 134, 199, 5, 5, 1)});
    const float hub = Sub(Box(x, y, 120, 196, 28, 16, 5), ports);
    const float cable = std::min({Seg(x, y, 62, 132, 62, 196, 4.5f), Seg(x, y, 62, 196, 92, 196, 4.5f),
                                  Seg(x, y, 178, 132, 178, 196, 4.5f), Seg(x, y, 178, 196, 148, 196, 4.5f)});
    return std::min({pcs, hub, cable});
}

// The new icon in the game icon's style: its fill (a straight-line fit of its rows' colours, top to bottom) and its
// glow colour; the "on" (gold) icons have a wider, fainter glow.
Rgba Draw(const Field& d, const Rgba& game) {
    double sy = 0, syy = 0, sw = 0, sc[3] = {}, syc[3] = {}, glow[3] = {}, gn = 0;
    for (int y = 0; y < kN; y++) {
        double row[3] = {}, n = 0;
        for (int x = 0; x < kN; x++) {
            const u8* p = &game[(size_t(y) * kN + x) * 4];
            if (p[3] > 250)
                row[0] += p[0], row[1] += p[1], row[2] += p[2], n++;
            else if (p[3] > 8 && p[3] < 120)
                glow[0] += p[0], glow[1] += p[1], glow[2] += p[2], gn++;
        }
        if (n < 4)
            continue;
        for (int k = 0; k < 3; k++)
            sc[k] += row[k] / n, syc[k] += y * row[k] / n;
        sy += y, syy += double(y) * y, sw++;
    }
    if (sw < 2 || gn < 1)
        return {};
    double a[3], b[3];
    for (int k = 0; k < 3; k++) {
        b[k] = (sw * syc[k] - sy * sc[k]) / std::max(1e-9, sw * syy - sy * sy);
        a[k] = (sc[k] - b[k] * sy) / sw;
        glow[k] /= gn;
    }
    const bool on = a[2] + b[2] * 120 < 128; // gold, not white
    const float reach = on ? 11.0f : 8.0f, peak = on ? 105.0f : 150.0f;
    Rgba out(size_t(kN) * kN * 4);
    for (int y = 0; y < kN; y++)
        for (int x = 0; x < kN; x++) {
            const float dist = d[size_t(y) * kN + x];
            const float cov = std::clamp(0.5f - dist, 0.0f, 1.0f);
            const float g = dist > -0.5f ? std::pow(std::clamp(1 - std::max(dist, 0.0f) / reach, 0.0f, 1.0f), 1.5f) * peak / 255 : 0;
            const float al = cov + g * (1 - cov);
            u8* o = &out[(size_t(y) * kN + x) * 4];
            for (int k = 0; k < 3; k++) {
                const double fill = std::clamp(a[k] + b[k] * y, 0.0, 255.0);
                o[k] = u8(std::clamp((fill * cov + glow[k] * g * (1 - cov)) / std::max(al, 1e-6f), 0.0, 255.0));
            }
            o[3] = u8(std::clamp(al * 255, 0.0f, 255.0f));
        }
    return out;
}

// ONLINE greyed out: the game's icon dark grey and fainter.
Rgba Grey(const Rgba& game) {
    Rgba out = game;
    for (size_t i = 0; i + 3 < out.size(); i += 4) {
        const u8 l = u8((out[i] + out[i + 1] + out[i + 2]) / 3 * 0.45f);
        out[i] = out[i + 1] = out[i + 2] = l;
        out[i + 3] = u8(out[i + 3] * 0.6f);
    }
    return out;
}

struct Patch {
    u64 off;
    std::vector<u8> bytes;
};
std::mutex g_mutex;
std::map<std::string, std::vector<Patch>> g_patches; // served file -> its changed bytes

std::vector<u8> ReadAll(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    return f ? std::vector<u8>(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()) : std::vector<u8>{};
}

std::vector<Patch> IconPatches(const std::filesystem::path& host) {
    std::vector<Patch> out;
    const std::vector<u8> d = ReadAll(host);
    auto u32at = [&](size_t o) { u32 v = 0; if (o + 4 <= d.size()) std::memcpy(&v, &d[o], 4); return v; };
    if (d.size() < 0x40 || std::memcmp(d.data(), "TLSK3100", 8) != 0)
        return out;
    const u32 n = u32at(8);
    const size_t table = 0x40 + size_t(u32at(0x10));
    size_t p = table + 0x14 * size_t(n);
    const Field offline = Make(OfflineShape), lan = Make(LanShape);
    for (u32 i = 0; i < n && p < d.size(); i++) {
        const size_t e = std::find(d.begin() + p, d.end(), u8(0)) - d.begin();
        const std::string name(d.begin() + p, d.begin() + e);
        p = e + 1;
        const size_t at = u32at(table + 0x14 * i);
        if (at + 0x48 > d.size())
            continue;
        u16 w, h;
        std::memcpy(&w, &d[at + 4], 2);
        std::memcpy(&h, &d[at + 6], 2);
        const u32 size = u32at(at + 0x1c);
        // (a mod's icon of another size or format is left alone)
        if (u32at(at) != 3 || w != kN || h != kN || size != kN * kN || at + 0x48 + size > d.size())
            continue;
        const bool is_offline = name.rfind("offline_mark_", 0) == 0, is_local = name.rfind("local_mark_", 0) == 0,
                   is_online = name.rfind("Internet_mark_", 0) == 0;
        if (!is_offline && !is_local && !is_online)
            continue;
        Rgba game;
        DecodeBC3(&d[at + 0x48], kN, kN, game);
        const Rgba px = is_online ? Grey(game) : Draw(is_offline ? offline : lan, game);
        if (px.empty())
            continue;
        const std::vector<u8> blocks = menu::EncodeBC3Rgba(std::vector<float>(px.begin(), px.end()), kN, kN);
        if (blocks.size() == size)
            out.push_back({at + 0x48, blocks});
    }
    LOG_INFO("Coop", "co-op mode icons: {} of {} redrawn", out.size(), host.filename().string());
    return out;
}

// ---------------------------------------------------------------- the room screens' "LOCAL" title
// Gtext_local (800 x 136, italic white capitals with a glow) is redrawn as "LAN" from the game's own letters: L and
// A of its LOCAL, N of Gtext_Internet's ONLINE (same file and font). The letters lean: they are cut apart along the
// slant (the one that leaves the most gaps between LOCAL's letters), set side by side and centred where LOCAL was.
struct Tex {
    std::string name;
    size_t at;
    u32 fmt, w, h, size;
};
std::vector<Tex> ParseKslt(const std::vector<u8>& d) {
    std::vector<Tex> out;
    auto u32at = [&](size_t o) { u32 v = 0; if (o + 4 <= d.size()) std::memcpy(&v, &d[o], 4); return v; };
    if (d.size() < 0x40 || std::memcmp(d.data(), "TLSK3100", 8) != 0)
        return out;
    const u32 n = u32at(8);
    const size_t table = 0x40 + size_t(u32at(0x10));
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

struct Glyphs {
    int w, h, yc;
    float slant;
    std::vector<std::pair<int, int>> spans; // letters, left to right, in slanted columns
};
// The letters' column spans with the columns slanted by `s` (x + s * (y - yc)).
std::vector<std::pair<int, int>> Spans(const Rgba& a, int w, int h, int yc, float s) {
    std::vector<u8> occ(size_t(w) + 400, 0);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const u8* p = &a[(size_t(y) * w + x) * 4];
            if (p[3] > 200 && std::min({p[0], p[1], p[2]}) > 200)
                occ[size_t(std::lround(x + s * (y - yc)) + 200)] = 1;
        }
    std::vector<std::pair<int, int>> out;
    int start = -1;
    for (int x = 0; x < int(occ.size()); x++) {
        if (occ[size_t(x)] && start < 0)
            start = x;
        if (!occ[size_t(x)] && start >= 0)
            out.push_back({start - 200, x - 200}), start = -1;
    }
    return out;
}

Rgba ComposeLan(const Rgba& local, const Rgba& online, int w, int h) {
    const int yc = h * 75 / 136;
    float slant = 0;
    std::vector<std::pair<int, int>> lspans;
    for (int k = 0; k < 50; k++) {
        auto sp = Spans(local, w, h, yc, k * 0.01f);
        if (sp.size() > lspans.size())
            lspans = std::move(sp), slant = k * 0.01f;
    }
    const auto ospans = Spans(online, w, h, yc, slant);
    if (lspans.size() != 5 || ospans.size() != 6) // LOCAL and ONLINE as expected, or leave the title alone
        return {};
    struct Piece {
        const Rgba* img;
        int x0, x1; // slanted columns, gap middle to gap middle
    };
    auto piece = [&](const Rgba& img, const std::vector<std::pair<int, int>>& sp, size_t i) {
        const int left = i ? (sp[i - 1].second + sp[i].first) / 2 : sp[i].first - 12;
        const int right = i + 1 < sp.size() ? (sp[i].second + sp[i + 1].first + 1) / 2 : sp[i].second + 12;
        return Piece{&img, left, right};
    };
    const Piece pieces[3] = {piece(local, lspans, 0), piece(local, lspans, 3), piece(online, ospans, 1)};
    int total = 0;
    for (const Piece& p : pieces)
        total += p.x1 - p.x0;
    Rgba out(size_t(w) * h * 4, 0);
    int x = (lspans.front().first + lspans.back().second) / 2 - total / 2;
    for (const Piece& p : pieces) {
        for (int y = 0; y < h; y++) {
            const int off = int(std::lround(slant * (y - yc)));
            for (int i = 0; i < p.x1 - p.x0; i++) {
                const int sx = p.x0 + i - off, dx = x + i - off;
                if (sx < 0 || sx >= w || dx < 0 || dx >= w)
                    continue;
                const u8* src = &(*p.img)[(size_t(y) * w + sx) * 4];
                u8* dst = &out[(size_t(y) * w + dx) * 4];
                if (src[3] > dst[3])
                    std::memcpy(dst, src, 4);
            }
        }
        x += p.x1 - p.x0;
    }
    return out;
}

std::vector<Patch> TitlePatches(const std::filesystem::path& host) {
    std::vector<Patch> out;
    const std::vector<u8> d = ReadAll(host);
    const std::vector<Tex> texs = ParseKslt(d);
    const Tex *local = nullptr, *online = nullptr;
    for (const Tex& t : texs) {
        if (t.name == "Gtext_local") local = &t;
        if (t.name == "Gtext_Internet") online = &t;
    }
    if (!local || !online || local->fmt != 3 || online->fmt != 3 || local->w != online->w || local->h != online->h ||
        local->w % 4 || local->h % 4 || local->size != local->w * local->h || online->size != local->size)
        return out;
    Rgba l, o;
    DecodeBC3(&d[local->at + 0x48], int(local->w), int(local->h), l);
    DecodeBC3(&d[online->at + 0x48], int(online->w), int(online->h), o);
    const Rgba lan = ComposeLan(l, o, int(local->w), int(local->h));
    if (lan.empty()) {
        LOG_WARN("Coop", "the LOCAL title's letters were not found: it stays");
        return out;
    }
    std::vector<u8> blocks = menu::EncodeBC3Rgba(std::vector<float>(lan.begin(), lan.end()), int(local->w), int(local->h));
    if (blocks.size() == local->size)
        out.push_back({local->at + 0x48, std::move(blocks)});
    LOG_INFO("Coop", "LOCAL title redrawn as LAN in {}", host.filename().string());
    return out;
}

// ---------------------------------------------------------------- text
// The game's text (`from`, then a null) and ours (`to`, padded with nulls to the same length; never longer). The
// strings may hold nulls (a run of strings), hence views.
struct Line {
    std::u16string_view from, to;
};
using namespace std::string_view_literals;
const Line kSystemLines[] = {
    {u"Add controllers to play together on one system."sv, u"Connect controllers to play together on one PC."sv},
    {u"Connect to the Internet and play co-op with other players."sv, u"Online play is not available in this version."sv},
    {u"Play co-op with nearby players on multiple systems."sv, u"Play co-op with other PCs on your local network."sv},
    {u"OFFLINE\0ONLINE\0\0LOCAL"sv, u"OFFLINE\0ONLINE\0\0LAN"sv},
};
const Line kTipsLines[] = {
    {u"Play with others using a single console. Work together to overcome the enemy!"sv,
     u"Play with others using a single PC. Work together to overcome the enemy!"sv},
    {u"Local Co-op"sv, u"LAN Co-op"sv},
    {u"Play together with other nearby players."sv, u"Play together with PCs on your network."sv},
};

std::vector<Patch> TextPatches(const std::filesystem::path& host, const Line* lines, size_t count) {
    std::vector<Patch> out;
    const std::vector<u8> d = ReadAll(host);
    for (size_t i = 0; i < count; i++) {
        const Line& l = lines[i];
        if (l.to.size() > l.from.size())
            continue;
        std::vector<u8> from((l.from.size() + 1) * 2, 0), to(from.size(), 0);
        std::memcpy(from.data(), l.from.data(), l.from.size() * 2);
        std::memcpy(to.data(), l.to.data(), l.to.size() * 2);
        for (auto at = std::search(d.begin(), d.end(), from.begin(), from.end()); at != d.end();
             at = std::search(at + 2, d.end(), from.begin(), from.end()))
            if ((at - d.begin()) % 2 == 0) {
                out.push_back({u64(at - d.begin()), to});
                break;
            }
    }
    LOG_INFO("Coop", "co-op text: {} of {} lines of {} put in place", out.size(), count, host.filename().string());
    return out;
}

} // namespace

void Install(core::Memory& mem, kernel::Kernel& kernel, u64 main_base) {
    // (the vtable is not relocated yet here: rtld does that when the game starts)
    if (!mem.IsValid(main_base + kSelectVtable + 0x228, 8) || !mem.IsValid(main_base + kSelectA, 4) ||
        mem.Read<u32>(main_base + kSelectA) != 0xa9be4ff4) {
        LOG_WARN("Coop", "unknown game build: the CO-OP mode screen keeps ONLINE selectable");
        return;
    }
    g_mem = &mem;
    g_main = main_base;
    g_hook.pc = main_base + kSelectA;
    g_hook.host = SelectA;
    kernel.Cpus().Override(g_hook);
}

void PatchRomfsRead(const std::filesystem::path& host, u64 off, u8* dst, size_t n) {
    const std::string file = host.filename().string();
    const bool icons = file == "30_online_parts.ext.kslt", system = file == "mes_system_eng.bin",
               tips = file == "mes_Tips_eng.bin", title = file == "30_online_select_eng.kslt";
    if (!icons && !system && !tips && !title)
        return;
    std::lock_guard lk(g_mutex);
    const std::string key = host.string();
    auto it = g_patches.find(key);
    if (it == g_patches.end())
        it = g_patches.emplace(key, icons ? IconPatches(host) : title ? TitlePatches(host) : system ? TextPatches(host, kSystemLines, std::size(kSystemLines))
                                                                       : TextPatches(host, kTipsLines, std::size(kTipsLines)))
                 .first;
    for (const Patch& p : it->second) {
        if (off >= p.off + p.bytes.size() || p.off >= off + n)
            continue;
        const u64 a = std::max(off, p.off), b = std::min(off + n, p.off + p.bytes.size());
        std::memcpy(dst + (a - off), p.bytes.data() + (a - p.off), size_t(b - a));
    }
}

} // namespace hle::coop_menu
