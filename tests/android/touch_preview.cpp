// Host-side picture of the on-screen controls (src/android/touch.cpp), without a phone: lays them out for a window of
// the given size and draws them with the overlay pixel shader's own formulas over a grey stand-in for the game.
//   touch_preview <font.ttf> <width> <height> <out.png> [pressed button names...]
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

#include <SDL3/SDL_events.h>

#include "android/touch.h"

static u32 Crc(const u8* p, size_t n, u32 c = 0) {
    c = ~c;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}
static void Chunk(std::ofstream& f, const char* type, const std::vector<u8>& data) {
    auto be = [&](u32 v) {
        const u8 b[4] = {u8(v >> 24), u8(v >> 16), u8(v >> 8), u8(v)};
        f.write(reinterpret_cast<const char*>(b), 4);
    };
    be(u32(data.size()));
    std::vector<u8> t(type, type + 4);
    t.insert(t.end(), data.begin(), data.end());
    f.write(reinterpret_cast<const char*>(t.data()), std::streamsize(t.size()));
    be(Crc(t.data(), t.size()));
}
// A PNG with stored (uncompressed) deflate blocks.
static void WritePng(const char* path, const std::vector<u8>& rgb, u32 w, u32 h) {
    std::ofstream f(path, std::ios::binary);
    f.write("\x89PNG\r\n\x1a\n", 8);
    std::vector<u8> ihdr = {u8(w >> 24), u8(w >> 16), u8(w >> 8), u8(w), u8(h >> 24), u8(h >> 16), u8(h >> 8), u8(h), 8, 2, 0, 0, 0};
    Chunk(f, "IHDR", ihdr);
    std::vector<u8> raw;
    for (u32 y = 0; y < h; y++) {
        raw.push_back(0);
        raw.insert(raw.end(), rgb.begin() + size_t(y) * w * 3, rgb.begin() + size_t(y + 1) * w * 3);
    }
    std::vector<u8> z = {0x78, 0x01};
    u32 a = 1, b = 0;
    for (size_t at = 0; at < raw.size();) {
        const size_t n = std::min<size_t>(65535, raw.size() - at);
        z.push_back(at + n == raw.size() ? 1 : 0);
        z.push_back(u8(n)), z.push_back(u8(n >> 8)), z.push_back(u8(~n)), z.push_back(u8(~n >> 8));
        for (size_t i = 0; i < n; i++) {
            a = (a + raw[at + i]) % 65521, b = (b + a) % 65521;
            z.push_back(raw[at + i]);
        }
        at += n;
    }
    const u32 adler = (b << 16) | a;
    z.push_back(u8(adler >> 24)), z.push_back(u8(adler >> 16)), z.push_back(u8(adler >> 8)), z.push_back(u8(adler));
    Chunk(f, "IDAT", z);
    Chunk(f, "IEND", {});
}

int main(int argc, char** argv) {
    if (argc < 5)
        return 1;
    const u32 w = u32(std::atoi(argv[2])), h = u32(std::atoi(argv[3]));
    android::Touch touch;
    std::ifstream ff(argv[1], std::ios::binary);
    std::vector<u8> ttf((std::istreambuf_iterator<char>(ff)), std::istreambuf_iterator<char>());
    if (!touch.LoadFont(ttf.data(), ttf.size()))
        std::printf("no font: no labels\n");
    // Fingers on the named controls ("stick" = the left stick pushed up and right, "camera" = a drag on the right).
    SDL_Event e{};
    u64 finger = 1;
    auto down = [&](float x, float y) {
        e.type = SDL_EVENT_FINGER_DOWN;
        e.tfinger.fingerID = finger;
        e.tfinger.x = x / float(w), e.tfinger.y = y / float(h);
        touch.OnEvent(e, int(w), int(h));
    };
    auto move = [&](float x, float y) {
        e.type = SDL_EVENT_FINGER_MOTION;
        e.tfinger.x = x / float(w), e.tfinger.y = y / float(h);
        touch.OnEvent(e, int(w), int(h));
    };
    const float u = std::min(float(h), float(w) * 9.0f / 16.0f);
    for (int i = 5; i < argc; i++, finger++) {
        const std::string n = argv[i];
        if (n == "stick") {
            down(0.24f * u, float(h) - 0.32f * u);
            move(0.24f * u + 0.09f * u, float(h) - 0.32f * u - 0.07f * u);
        } else if (n == "camera") {
            down(float(w) - 0.75f * u, float(h) - 0.55f * u);
            move(float(w) - 0.66f * u, float(h) - 0.60f * u);
        } else if (n == "A") {
            down(float(w) - 0.17f * u, float(h) - 0.34f * u);
        } else if (n == "ZR") {
            down(float(w) - 0.13f * u, float(h) - 0.85f * u);
        } else if (n == "left") {
            down(0.51f * u, float(h) - 0.19f * u);
        }
    }
    std::vector<gpu::OverlayItem> items;
    touch.Draw(items, w, h);
    hle::hid::PadInput pad;
    touch.Fill(pad);
    std::printf("%zu items; pad buttons %llx, left stick %d %d, right stick %d %d\n", items.size(), (unsigned long long)pad.buttons, pad.lx,
                pad.ly, pad.rx, pad.ry);

    // The stand-in picture: black bars around a 16:9 gradient.
    std::vector<float> img(size_t(w) * h * 3, 0.0f);
    const float pw = std::min(float(w), float(h) * 16.0f / 9.0f), ph = pw * 9.0f / 16.0f;
    const float px0 = (float(w) - pw) / 2, py0 = (float(h) - ph) / 2;
    for (u32 y = 0; y < h; y++)
        for (u32 x = 0; x < w; x++)
            if (float(x) >= px0 && float(x) < px0 + pw && float(y) >= py0 && float(y) < py0 + ph) {
                const float t = (float(y) - py0) / ph, s = (float(x) - px0) / pw;
                float* p = &img[(size_t(y) * w + x) * 3];
                p[0] = 0.16f + 0.25f * t, p[1] = 0.20f + 0.18f * s, p[2] = 0.42f - 0.20f * t;
            }
    const auto& atlas = touch.AtlasPixels();
    const u32 aw = touch.AtlasWidth(), ah = touch.AtlasHeight();
    for (const gpu::OverlayItem& it : items) {
        const int x0 = std::max(0, int(it.x - it.hw - 2)), x1 = std::min(int(w) - 1, int(it.x + it.hw + 2));
        const int y0 = std::max(0, int(it.y - it.hh - 2)), y1 = std::min(int(h) - 1, int(it.y + it.hh + 2));
        for (int y = y0; y <= y1; y++)
            for (int x = x0; x <= x1; x++) {
                const float lx = float(x) + 0.5f - it.x, ly = float(y) + 0.5f - it.y;
                float rgb[3], a;
                if (it.glyph) {
                    if (std::fabs(lx) > it.hw || std::fabs(ly) > it.hh || !aw)
                        continue;
                    const float uu = it.u0 + (lx / it.hw * 0.5f + 0.5f) * (it.u1 - it.u0), vv = it.v0 + (ly / it.hh * 0.5f + 0.5f) * (it.v1 - it.v0);
                    const u32 ax = std::min(aw - 1, u32(uu * float(aw))), ay = std::min(ah - 1, u32(vv * float(ah)));
                    a = it.fill[3] * float(atlas[size_t(ay) * aw + ax]) / 255.0f;
                    rgb[0] = it.fill[0], rgb[1] = it.fill[1], rgb[2] = it.fill[2];
                } else { // (the overlay pixel shader, line for line)
                    const float qx = std::fabs(lx) - (it.hw - it.radius), qy = std::fabs(ly) - (it.hh - it.radius);
                    const float mx = std::max(qx, 0.0f), my = std::max(qy, 0.0f);
                    const float d = std::sqrt(mx * mx + my * my) + std::min(std::max(qx, qy), 0.0f) - it.radius;
                    const float inside = std::clamp(0.5f - d, 0.0f, 1.0f);
                    const float ring = inside * std::clamp(d + it.ring_px + 0.5f, 0.0f, 1.0f);
                    const float af = it.fill[3] * inside * (1.0f - ring), ar = it.ring[3] * ring;
                    a = af + ar;
                    const float inv = 1.0f / std::max(a, 0.0001f);
                    for (int k = 0; k < 3; k++)
                        rgb[k] = (it.fill[k] * af + it.ring[k] * ar) * inv;
                }
                float* p = &img[(size_t(y) * w + size_t(x)) * 3];
                for (int k = 0; k < 3; k++)
                    p[k] = p[k] * (1.0f - a) + rgb[k] * a;
            }
    }
    std::vector<u8> out(img.size());
    for (size_t i = 0; i < img.size(); i++)
        out[i] = u8(std::clamp(img[i], 0.0f, 1.0f) * 255.0f + 0.5f);
    WritePng(argv[4], out, w, h);
    return 0;
}
