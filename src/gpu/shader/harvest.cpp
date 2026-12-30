#include "gpu/shader/harvest.h"

#include <algorithm>
#include <cstring>

#include "gpu/shader/translator.h"

namespace gpu {

u64 Hash64(const void* data, size_t size) {
    // FNV-1a 64 over 8-byte words (fast enough for shader programs).
    const u8* p = static_cast<const u8*>(data);
    u64 h = 0xcbf29ce484222325ull;
    size_t i = 0;
    for (; i + 8 <= size; i += 8) {
        u64 w;
        std::memcpy(&w, p + i, 8);
        h ^= w;
        h *= 0x100000001b3ull;
        h ^= h >> 29;
    }
    for (; i < size; i++) {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

namespace shader {

namespace {

// Inflate (RFC 1951) for the game's .ZL_ files. Every read and write is bounds-checked: false for a damaged stream.
class Inflater {
public:
    Inflater(std::span<const u8> in, std::vector<u8>& out, size_t limit) : in_(in), out_(out), limit_(limit) {}
    bool Run() {
        for (bool last = false; !last;) {
            last = Bits(1) != 0;
            const u32 type = Bits(2);
            if (bad_ || !(type == 0 ? Stored() : type == 1 ? Fixed() : type == 2 ? Dynamic() : false))
                return false;
        }
        return !bad_;
    }
    size_t Consumed() const { return pos_ - count_ / 8; } // (whole bytes; the bits left of the last one are padding)

private:
    struct Codes { // canonical: the number of codes per length, and the symbols in code order
        u16 count[16]{}, symbol[288]{};
        bool Build(const u8* len, u32 n) {
            for (u32 i = 0; i < n; i++)
                count[len[i]]++;
            count[0] = 0;
            u16 at[16]{};
            s32 left = 1;
            for (u32 l = 1; l < 16; l++) {
                if ((left = left * 2 - count[l]) < 0)
                    return false; // more codes than the length allows
                at[l] = u16(at[l - 1] + count[l - 1]);
            }
            for (u32 i = 0; i < n; i++)
                if (len[i])
                    symbol[at[len[i]]++] = u16(i);
            return true;
        }
    };
    u32 Bits(u32 n) {
        while (count_ < n) {
            if (pos_ >= in_.size()) {
                bad_ = true;
                return 0;
            }
            buf_ |= u32(in_[pos_++]) << count_;
            count_ += 8;
        }
        const u32 v = buf_ & ((1u << n) - 1);
        buf_ >>= n;
        count_ -= n;
        return v;
    }
    u32 Symbol(const Codes& c) {
        s32 code = 0, first = 0, index = 0;
        for (u32 l = 1; l < 16; l++) {
            code |= s32(Bits(1));
            const s32 n = c.count[l];
            if (code - n < first)
                return c.symbol[index + (code - first)];
            index += n;
            first = (first + n) * 2;
            code *= 2;
        }
        bad_ = true;
        return 0;
    }
    bool Stored() {
        pos_ -= count_ / 8; // back to the first whole byte
        buf_ = count_ = 0;
        if (in_.size() - pos_ < 4)
            return false;
        const u32 n = in_[pos_] | in_[pos_ + 1] << 8, inv = in_[pos_ + 2] | in_[pos_ + 3] << 8;
        pos_ += 4;
        if (n != (~inv & 0xFFFF) || n > in_.size() - pos_ || n > limit_ - out_.size())
            return false;
        out_.insert(out_.end(), in_.begin() + pos_, in_.begin() + pos_ + n);
        pos_ += n;
        return true;
    }
    bool Fixed() {
        u8 len[288];
        for (u32 i = 0; i < 288; i++)
            len[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
        u8 dist[30];
        std::memset(dist, 5, sizeof(dist));
        Codes l, d;
        return l.Build(len, 288) && d.Build(dist, 30) && Block(l, d);
    }
    bool Dynamic() {
        constexpr u8 kOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
        const u32 nl = Bits(5) + 257, nd = Bits(5) + 1, nc = Bits(4) + 4;
        if (bad_ || nl > 286 || nd > 30)
            return false;
        u8 len[320]{};
        for (u32 i = 0; i < nc; i++)
            len[kOrder[i]] = u8(Bits(3));
        Codes c;
        if (!c.Build(len, 19))
            return false;
        std::memset(len, 0, sizeof(len));
        for (u32 i = 0; i < nl + nd;) {
            const u32 s = Symbol(c);
            if (bad_)
                return false;
            if (s < 16) {
                len[i++] = u8(s);
                continue;
            }
            if (s == 16 && !i)
                return false;
            const u8 v = s == 16 ? len[i - 1] : u8(0);
            const u32 n = s == 16 ? 3 + Bits(2) : s == 17 ? 3 + Bits(3) : 11 + Bits(7);
            if (bad_ || i + n > nl + nd)
                return false;
            std::memset(len + i, v, n);
            i += n;
        }
        Codes l, d;
        return l.Build(len, nl) && d.Build(len + nl, nd) && Block(l, d);
    }
    bool Block(const Codes& l, const Codes& d) {
        constexpr u16 kLen[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115,
                                  131, 163, 195, 227, 258};
        constexpr u8 kLenBits[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
        constexpr u16 kDist[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537,
                                   2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
        while (true) {
            u32 s = Symbol(l);
            if (bad_)
                return false;
            if (s == 256)
                return true;
            if (s < 256) {
                if (out_.size() >= limit_)
                    return false;
                out_.push_back(u8(s));
                continue;
            }
            if ((s -= 257) >= 29)
                return false;
            const u32 n = kLen[s] + Bits(kLenBits[s]);
            const u32 ds = Symbol(d);
            if (bad_ || ds >= 30)
                return false;
            const size_t back = kDist[ds] + Bits(ds < 4 ? 0 : ds / 2 - 1);
            if (bad_ || back > out_.size() || n > limit_ - out_.size())
                return false;
            for (u32 i = 0; i < n; i++)
                out_.push_back(out_[out_.size() - back]);
        }
    }

    std::span<const u8> in_;
    std::vector<u8>& out_;
    size_t limit_, pos_ = 0;
    u32 buf_ = 0, count_ = 0;
    bool bad_ = false;
};

size_t HarvestData(std::span<const u8> data, const fs::path& out, size_t max_program);

} // namespace

std::vector<u8> UnpackZl(std::span<const u8> file) {
    const auto word = [&](size_t at) { return common::Read<u32>(file.data() + at); };
    if (file.size() < 4 || word(0) > (512u << 20))
        return {};
    const size_t size = word(0);
    std::vector<u8> out, part;
    out.reserve(size);
    for (size_t at = 4; out.size() < size;) {
        if (file.size() - at < 4)
            return {};
        const size_t n = word(at);
        at += 4;
        if (n < 6 || n > file.size() - at || (file[at] & 15) != 8 || (file[at] << 8 | file[at + 1]) % 31 || file[at + 1] & 32)
            return {};
        part.clear();
        Inflater z(file.subspan(at + 2, n - 2), part, size - out.size()); // (each stream has its own window)
        if (!z.Run() || part.empty() || z.Consumed() + 6 > n)
            return {};
        u32 a = 1, b = 0;
        for (const u8 v : part)
            a = (a + v) % 65521, b = (b + a) % 65521;
        const u8* sum = &file[at + 2 + z.Consumed()];
        if ((b << 16 | a) != (u32(sum[0]) << 24 | sum[1] << 16 | sum[2] << 8 | sum[3]))
            return {};
        out.insert(out.end(), part.begin(), part.end());
        at += n;
    }
    return out;
}

size_t HarvestPrograms(const fs::path& root, const fs::path& out) {
    std::error_code ec;
    fs::create_directories(out, ec);
    size_t added = 0;
    for (const auto& e : fs::recursive_directory_iterator(root, ec))
        if (e.is_regular_file())
            added += HarvestData(common::ReadFile(e.path()), out, SIZE_MAX);
    return added;
}

size_t HarvestStagePrograms(const fs::path& romfs, const fs::path& out, size_t* files, size_t* damaged) {
    std::error_code ec;
    fs::create_directories(out, ec);
    size_t added = 0, read = 0, broken = 0;
    for (const auto& e : fs::recursive_directory_iterator(romfs / "STAGE", ec)) {
        if (!e.is_regular_file() || !e.path().filename().string().ends_with(".pktf.ZL_"))
            continue;
        read++;
        const auto data = UnpackZl(common::ReadFile(e.path()));
        broken += data.empty();
        // (these are mostly other data: the largest program of the game is 12 KB, a longer one is a chance match)
        added += HarvestData(data, out, 64 * 1024);
    }
    if (files)
        *files = read;
    if (damaged)
        *damaged = broken;
    return added;
}

namespace {

size_t HarvestData(std::span<const u8> data, const fs::path& out, size_t max_program) {
    size_t added = 0;
    for (size_t off = 0; off + 0x58 <= data.size(); off += 4) { // packages only keep 4-byte alignment
        u32 w0;
        std::memcpy(&w0, &data[off], 4);
        // SPH word 0: sph type (bits 0-4: 1 vertex, 2 pixel), version 3 (bits 5-9), shader type (bits 10-13:
        // 1 vertex B, 5 pixel) and SASS version 3 (bits 17-20). Package metadata can look like a header, so
        // check all four; candidates can also overlap real programs, so every offset is tried.
        const u32 type = w0 & 0x1F, version = (w0 >> 5) & 0x1F, stype = (w0 >> 10) & 0xF, sass = (w0 >> 17) & 0xF;
        if (!((type == 1 && stype == 1) || (type == 2 && stype == 5)) || version != 3 || sass != 3)
            continue;
        const size_t size = ProgramSize(&data[off], std::min(data.size() - off, max_program));
        if (size <= 0x58 || size == max_program) // (that long: no end found)
            continue;
        const Stage stage = type == 1 ? Stage::Vertex : Stage::Fragment;
        const u64 hash = Hash64(&data[off], size) ^ (u64(stage) << 60);
        const fs::path p = out / fmt::format("{:016x}.{}.bin", hash, type == 1 ? "vs" : "ps");
        if (fs::exists(p) || !Translate(stage, &data[off], size).ok)
            continue;
        common::WriteFile(p, std::span(&data[off], size));
        added++;
    }
    return added;
}

} // namespace

} // namespace shader
} // namespace gpu
