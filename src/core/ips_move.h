#pragma once
// Two exefs mods with code of their own in the same free place of the game: moves the code of one of them to free space
// nobody uses, so both work (core/hle/mods_exefs.cpp).
//
// Mods keep their code in the padding between the game's functions, in pieces of up to three instructions that jump from
// one to the next. Such a piece can be moved when everything that leads to it is known: the jumps to it are all in the
// mod's own words (the game never jumps into padding), and they and the piece's own relative instructions are encoded
// again. MoveAside checks that for the pieces at hand and changes nothing when it does not hold: an address of the piece
// taken any other way (adr, adrp, a literal, a pointer in data), code that runs into or out of the piece without a jump,
// a jump that would no longer reach, or a game instruction both mods change to the same jump.
#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "core/ips.h"

namespace ips {

using Words = std::map<std::uint64_t, std::uint32_t>; // module offset of a word -> its value

struct CodeImage {
    std::function<std::uint32_t(std::uint64_t)> read; // the unpatched module
    std::uint64_t text_size = 0;                      // the game's code
    std::uint64_t code_end = 0;                       // the end of its last page, which patches use too
    std::uint64_t base = 0;                           // load address

    bool Free(std::uint64_t w) const { return w < code_end && (w >= text_size || read(w) == 0); }
};

// The code words a mod writes, with the value they get.
inline Words CodeWords(const std::vector<Patch*>& patches, const CodeImage& img) {
    Words out;
    for (const Patch* p : patches)
        for (const Record& r : p->records) {
            if (TouchesPortPatches(r.offset, r.bytes.size()))
                continue;
            for (size_t k = 0; k < r.bytes.size(); k++) {
                const std::uint64_t a = r.offset + k, w = a & ~3ull;
                if (w >= img.code_end)
                    break;
                auto it = out.find(w);
                if (it == out.end())
                    it = out.emplace(w, w < img.text_size ? img.read(w) : 0).first;
                const int shift = int(a & 3) * 8;
                it->second = (it->second & ~(0xFFu << shift)) | std::uint32_t(r.bytes[k]) << shift;
            }
        }
    return out;
}

// Instructions that hold an address relative to their own.
enum class Rel { None, Jump26, Jump19, Jump14, Literal, Adr, Adrp };

inline Rel RelKind(std::uint32_t w) {
    if ((w & 0x7C000000) == 0x14000000) // b, bl
        return Rel::Jump26;
    if ((w & 0xFF000000) == 0x54000000 || (w & 0x7E000000) == 0x34000000) // b.cond, cbz, cbnz
        return Rel::Jump19;
    if ((w & 0x7E000000) == 0x36000000) // tbz, tbnz
        return Rel::Jump14;
    if ((w & 0x3B000000) == 0x18000000)
        return Rel::Literal;
    if ((w & 0x1F000000) == 0x10000000)
        return (w >> 31) ? Rel::Adrp : Rel::Adr;
    return Rel::None;
}

inline std::int64_t SignExtend(std::uint32_t v, int bits) {
    return std::int64_t(std::uint64_t(v) << (64 - bits)) >> (64 - bits);
}

inline std::uint64_t RelTarget(Rel k, std::uint32_t w, std::uint64_t pc) {
    switch (k) {
    case Rel::Jump26: return pc + SignExtend(w & 0x3FFFFFF, 26) * 4;
    case Rel::Jump19:
    case Rel::Literal: return pc + SignExtend((w >> 5) & 0x7FFFF, 19) * 4;
    case Rel::Jump14: return pc + SignExtend((w >> 5) & 0x3FFF, 14) * 4;
    case Rel::Adr: return pc + SignExtend(((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3), 21);
    case Rel::Adrp: return (pc & ~0xFFFull) + SignExtend(((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3), 21) * 4096;
    default: return 0;
    }
}

// `w` at `pc` so that it means `target`; nothing when that is out of reach.
inline std::optional<std::uint32_t> Retarget(Rel k, std::uint32_t w, std::uint64_t pc, std::uint64_t target) {
    std::int64_t d = std::int64_t(target - (k == Rel::Adrp ? pc & ~0xFFFull : pc));
    const int unit = k == Rel::Adr ? 1 : k == Rel::Adrp ? 4096 : 4;
    const int bits = k == Rel::Jump26 ? 26 : k == Rel::Jump14 ? 14 : k == Rel::Adr || k == Rel::Adrp ? 21 : 19;
    if (k == Rel::None || d % unit != 0)
        return {};
    d /= unit;
    if (d < -(1ll << (bits - 1)) || d >= 1ll << (bits - 1))
        return {};
    const std::uint32_t v = std::uint32_t(d) & ((1u << bits) - 1);
    switch (k) {
    case Rel::Jump26: return (w & ~0x3FFFFFFu) | v;
    case Rel::Jump14: return (w & ~(0x3FFFu << 5)) | v << 5;
    case Rel::Adr:
    case Rel::Adrp: return (w & ~(0x7FFFFu << 5 | 3u << 29)) | (v >> 2) << 5 | (v & 3) << 29;
    default: return (w & ~(0x7FFFFu << 5)) | v << 5;
    }
}

// Nothing runs on past it: b, br, ret.
inline bool EndsFlow(std::uint32_t w) {
    return (w & 0xFC000000) == 0x14000000 || (w & 0xFFFFFC1F) == 0xD61F0000 || (w & 0xFFFFFC1F) == 0xD65F0000;
}

// Where pieces went, for the mods that follow: mods made with the same tool bring the same pieces, which then go to the
// same place.
struct Moved {
    struct Piece {
        std::vector<std::uint32_t> words; // as the mod had them
        std::uint64_t to = 0;
    };
    std::multimap<std::uint64_t, Piece> pieces; // by old place
};

// Moves the pieces of `patches` (one mod) that `taken` (the code words of the mods that stay where they are) has other
// code in. `used`: every code word any mod writes; the new places are added. Returns the number of pieces moved, or
// nothing (and `why`) when it can't be done safely; the patches are unchanged then.
inline std::optional<size_t> MoveAside(const std::vector<Patch*>& patches, const Words& taken, std::set<std::uint64_t>& used,
                                       Moved& before, const CodeImage& img, std::string& why) {
    const Words words = CodeWords(patches, img);
    struct Piece {
        std::uint64_t at = 0, to = 0;
        std::vector<std::uint32_t> words;
        bool move = false, own_place = false;
    };
    std::vector<Piece> pieces;
    std::map<std::uint64_t, size_t> piece_of;
    for (const auto& [a, v] : words) {
        if (!img.Free(a))
            continue;
        if (pieces.empty() || pieces.back().at + pieces.back().words.size() * 4 != a)
            pieces.push_back({a});
        pieces.back().words.push_back(v);
        piece_of[a] = pieces.size() - 1;
    }
    auto taken_as = [&](std::uint64_t a, std::uint32_t v) { // 0 not taken, 1 with this value, 2 with another
        const auto t = taken.find(a);
        return t == taken.end() ? 0 : t->second == v ? 1 : 2;
    };
    for (Piece& p : pieces)
        for (size_t i = 0; i < p.words.size(); i++)
            p.move |= taken_as(p.at + i * 4, p.words[i]) == 2;
    // A piece both mods have that jumps to one that moves is no longer the same in both: it moves too.
    for (bool again = true; again;) {
        again = false;
        for (const auto& [a, v] : words) {
            const Rel k = RelKind(v);
            if (k != Rel::Jump26 && k != Rel::Jump19 && k != Rel::Jump14)
                continue;
            const auto t = piece_of.find(RelTarget(k, v, a));
            if (t == piece_of.end() || !pieces[t->second].move || taken_as(a, v) != 1)
                continue;
            const auto own = piece_of.find(a);
            if (own == piece_of.end()) {
                why = "both change the same instruction of the game";
                return {};
            }
            if (!pieces[own->second].move)
                again = pieces[own->second].move = true;
        }
    }
    auto moving = [&](std::uint64_t a) {
        const auto t = piece_of.find(a & ~3ull);
        return t != piece_of.end() && pieces[t->second].move;
    };
    size_t count = 0;
    for (const Piece& p : pieces) {
        if (!p.move)
            continue;
        count++;
        const auto prev = words.find(p.at - 4);
        if (!EndsFlow(p.words.back()) || (prev != words.end() && !EndsFlow(prev->second))) {
            why = "its code there runs on into other code";
            return {};
        }
    }
    if (!count)
        return 0;
    // the address of a moving piece known in any other way than by a jump
    std::set<std::uint64_t> pages;
    for (const Piece& p : pieces)
        for (size_t i = 0; p.move && i < p.words.size(); i++)
            pages.insert((p.at + i * 4) >> 12);
    for (const auto& [a, v] : words) {
        const Rel k = RelKind(v);
        if (((k == Rel::Literal || k == Rel::Adr) && moving(RelTarget(k, v, a))) ||
            (k == Rel::Adrp && pages.count(RelTarget(k, v, a) >> 12))) {
            why = "its code there is also used as data";
            return {};
        }
    }
    for (const Patch* p : patches)
        for (const Record& r : p->records)
            for (size_t i = 0; r.offset >= img.code_end && i + 8 <= r.bytes.size(); i++) {
                if ((r.offset + i) % 4)
                    continue;
                std::uint64_t v;
                std::memcpy(&v, &r.bytes[i], 8);
                if (moving(v) || (v >= img.base && moving(v - img.base))) {
                    why = "its data points to its code there";
                    return {};
                }
            }
    // new places: the nearest unused padding at the end of a function, else the unused rest of the last code page
    std::set<std::uint64_t> now_used = used;
    auto usable = [&](std::uint64_t a) { return img.Free(a) && !now_used.count(a) && !TouchesPortPatches(a, 4); };
    auto pad_fits = [&](std::uint64_t a, size_t n) { // `a`: a 16-byte boundary, the padding before it
        std::uint64_t s = a;
        while (s >= 4 && a - s < 16 && img.read(s - 4) == 0)
            s -= 4;
        if (s < 4 || a - s > 12 || a - s < n * 4 || !EndsFlow(img.read(s - 4)))
            return std::uint64_t(0);
        for (std::uint64_t x = s; x < a; x += 4)
            if (!usable(x))
                return std::uint64_t(0);
        return s;
    };
    auto find_place = [&](const Piece& p) {
        const std::uint64_t n = p.words.size(), mid = p.at & ~15ull;
        for (std::uint64_t d = 16; n <= 3 && d < img.text_size; d += 16) {
            if (mid + d + 16 <= img.text_size)
                if (const std::uint64_t s = pad_fits(mid + d, n))
                    return s;
            if (mid > d)
                if (const std::uint64_t s = pad_fits(mid - d, n))
                    return s;
        }
        for (std::uint64_t s = (img.text_size + 15) & ~15ull; s + n * 4 <= img.code_end; s += 16) {
            bool ok = true;
            for (std::uint64_t i = 0; i < n && ok; i++)
                ok = usable(s + i * 4);
            if (ok)
                return s;
        }
        return std::uint64_t(0);
    };
    Words changed; // the new words, at their new places, and the jumps to them
    for (;;) {
        now_used = used;
        changed.clear();
        for (Piece& p : pieces) {
            if (!p.move)
                continue;
            p.to = 0;
            const auto [b, e] = before.pieces.equal_range(p.at);
            for (auto i = b; i != e && !p.own_place; ++i)
                if (i->second.words == p.words)
                    p.to = i->second.to;
            if (!p.to && !(p.to = find_place(p))) {
                why = "there is no free space left to move its code to";
                return {};
            }
            for (size_t i = 0; i < p.words.size(); i++)
                now_used.insert(p.to + i * 4);
        }
        auto new_place = [&](std::uint64_t a) {
            const auto t = piece_of.find(a);
            return t != piece_of.end() && pieces[t->second].move ? pieces[t->second].to + (a - pieces[t->second].at) : a;
        };
        for (const auto& [a, v] : words) {
            const Rel k = RelKind(v);
            const std::uint64_t pc = new_place(a), old_target = RelTarget(k, v, a);
            const std::uint64_t target = k == Rel::Adrp ? old_target : new_place(old_target);
            if (pc == a && (k == Rel::None || target == old_target))
                continue;
            const auto w = k == Rel::None ? std::optional(v) : Retarget(k, v, pc, target);
            if (!w) {
                why = "a jump would no longer reach its code";
                return {};
            }
            changed[pc] = *w;
        }
        // a place shared with an earlier mod's piece must hold exactly the same code after the jumps are set
        bool again = false;
        for (Piece& p : pieces)
            for (size_t i = 0; p.move && !p.own_place && i < p.words.size(); i++)
                if (taken_as(p.to + i * 4, changed[p.to + i * 4]) == 2)
                    again = p.own_place = true;
        if (!again)
            break;
    }
    // write it back: the moving and the changed words leave the old records, the new ones are records of their own
    for (Patch* p : patches) {
        std::vector<Record> out;
        for (Record& r : p->records) {
            if (TouchesPortPatches(r.offset, r.bytes.size()) || r.offset >= img.code_end) {
                out.push_back(std::move(r));
                continue;
            }
            bool open = false;
            for (size_t k = 0; k < r.bytes.size(); k++) {
                const std::uint64_t a = r.offset + k;
                if (moving(a) || changed.count(a & ~3ull)) {
                    open = false;
                    continue;
                }
                if (!open)
                    out.push_back({a, {}});
                open = true;
                out.back().bytes.push_back(r.bytes[k]);
            }
        }
        p->records = std::move(out);
    }
    for (const auto& [a, v] : changed)
        patches.back()->records.push_back({a, {std::uint8_t(v), std::uint8_t(v >> 8), std::uint8_t(v >> 16), std::uint8_t(v >> 24)}});
    for (const Piece& p : pieces)
        if (p.move)
            before.pieces.emplace(p.at, Moved::Piece{p.words, p.to});
    used = std::move(now_used);
    return count;
}

} // namespace ips
