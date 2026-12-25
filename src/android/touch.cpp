#include "android/touch.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include <SDL3/SDL.h>

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "imstb_truetype.h" // (Dear ImGui's copy of stb_truetype, public domain)

namespace android {

using namespace hle::hid;

namespace {
// The stick areas: a resting left stick is shown here; a finger anywhere else on the left half makes its own.
constexpr float kStickX = 0.24f, kStickY = 0.80f, kStickReach = 0.14f, kCameraReach = 0.20f;
// The look: the game's own yellow on dark.
constexpr float kGold[3] = {1.00f, 0.82f, 0.12f}, kDark[3] = {0.03f, 0.03f, 0.05f}, kWhite[3] = {1.0f, 1.0f, 1.0f};
constexpr float kOpacity = 0.80f;
constexpr auto kFadeAfter = std::chrono::seconds(4); // with a controller connected
} // namespace

// (the face buttons as on the console's pad: A right, B bottom, X top, Y left)
const Touch::Control Touch::kControls[] = {
    {A, "A", Circle, 1, false, -0.13f, 0.66f, 0.082f, 0.082f},
    {B, "B", Circle, 1, false, -0.27f, 0.83f, 0.082f, 0.082f},
    {X, "X", Circle, 1, false, -0.27f, 0.49f, 0.082f, 0.082f},
    {Y, "Y", Circle, 1, false, -0.41f, 0.66f, 0.082f, 0.082f},
    {R, "R", Pill, 1, false, -0.13f, 0.29f, 0.090f, 0.052f},
    {ZR, "ZR", Pill, 1, false, -0.13f, 0.15f, 0.090f, 0.052f},
    {L, "L", Pill, -1, false, 0.13f, 0.29f, 0.090f, 0.052f},
    {ZL, "ZL", Pill, -1, false, 0.13f, 0.15f, 0.090f, 0.052f},
    {Plus, "+", Pill, 0, true, 0.11f, 0.07f, 0.060f, 0.038f},
    {Minus, "-", Pill, 0, true, -0.11f, 0.07f, 0.060f, 0.038f},
    {Up, "^", Arm, -1, false, 0.15f, 0.41f, 0.046f, 0.050f},
    {Down, "v", Arm, -1, false, 0.15f, 0.59f, 0.046f, 0.050f},
    {Left, "<", Arm, -1, false, 0.06f, 0.50f, 0.050f, 0.046f},
    {Right, ">", Arm, -1, false, 0.24f, 0.50f, 0.050f, 0.046f},
};

// Shown while the driver compiles the big compute kernels (the game stutters until it is done).
constexpr const char* kNotice = "BUILDING SHADERS";

float Touch::Unit(int width, int height) { return std::min(float(height), float(width) * 9.0f / 16.0f); }

Touch::Box Touch::Place(const Control& c, int width, int height) {
    const float u = Unit(width, height);
    const float base = c.anchor < 0 ? 0.0f : c.anchor > 0 ? float(width) : float(width) * 0.5f;
    return {base + c.dx * u, c.top ? c.dy * u : float(height) - (1.0f - c.dy) * u, c.hw * u, c.hh * u};
}

// The control under a point, with some slack around each; -1 if none.
int Touch::Hit(float x, float y, int width, int height) {
    int best = -1;
    float best_d = 1e30f;
    for (int i = 0; i < int(std::size(kControls)); i++) {
        const Box b = Place(kControls[i], width, height);
        float d;
        if (kControls[i].shape == Circle) {
            d = std::hypot(x - b.x, y - b.y) - b.hw * 1.22f;
        } else {
            const float qx = std::fabs(x - b.x) - b.hw * 1.15f, qy = std::fabs(y - b.y) - b.hh * 1.25f;
            d = std::max(qx, qy);
        }
        if (d <= 0 && d < best_d)
            best_d = d, best = i;
    }
    return best;
}

void Touch::OnEvent(const SDL_Event& e, int width, int height) {
    if (e.type != SDL_EVENT_FINGER_DOWN && e.type != SDL_EVENT_FINGER_MOTION && e.type != SDL_EVENT_FINGER_UP &&
        e.type != SDL_EVENT_FINGER_CANCELED)
        return;
    std::lock_guard lk(mutex_);
    width_ = std::max(width, 1), height_ = std::max(height, 1);
    last_touch_ = std::chrono::steady_clock::now();
    const float x = e.tfinger.x * float(width_), y = e.tfinger.y * float(height_);
    const u64 id = u64(e.tfinger.fingerID) + 1;
    Finger* f = nullptr;
    for (auto& k : fingers_)
        if (k.down && k.id == id)
            f = &k;
    if (e.type == SDL_EVENT_FINGER_DOWN) {
        if (!f)
            for (auto& k : fingers_)
                if (!k.down) {
                    f = &k;
                    break;
                }
        if (!f)
            return;
        *f = {id, true, Hit(x, y, width_, height_), x, y, x, y};
        if (f->control < 0) { // anywhere else: the left half moves (around the resting stick when the finger lands on
                              // it), the right half turns the camera
            if (x < float(width_) * 0.5f) {
                f->control = -2;
                const float u = Unit(width_, height_);
                const float sx = kStickX * u, sy = float(height_) - (1.0f - kStickY) * u;
                if (std::hypot(x - sx, y - sy) <= kStickReach * u * 1.3f)
                    f->ox = sx, f->oy = sy;
            } else {
                f->control = -3;
            }
        }
    } else if (f) {
        f->x = x, f->y = y;
        if (e.type != SDL_EVENT_FINGER_MOTION) {
            f->down = false;
        } else if (f->control >= 0) { // a finger sliding from one button onto another presses that one
            if (const int now = Hit(x, y, width_, height_); now >= 0)
                f->control = now;
        }
    }
}

void Touch::ReleaseAll() {
    std::lock_guard lk(mutex_);
    for (auto& f : fingers_)
        f.down = false;
}

bool Touch::Fill(PadInput& pad) {
    std::lock_guard lk(mutex_);
    const float u = Unit(width_, height_);
    bool any = false;
    for (auto& f : fingers_) {
        if (!f.down)
            continue;
        any = true;
        if (f.control >= 0) {
            pad.buttons |= kControls[f.control].button;
            continue;
        }
        const float reach = u * (f.control == -2 ? kStickReach : kCameraReach);
        float dx = (f.x - f.ox) / reach, dy = (f.oy - f.y) / reach; // (+y = up)
        const float len = std::hypot(dx, dy);
        if (len > 1.0f)
            dx /= len, dy /= len;
        const s32 sx = s32(dx * 32767.0f), sy = s32(dy * 32767.0f);
        if (f.control == -2)
            pad.lx = sx, pad.ly = sy;
        else
            pad.rx = sx, pad.ry = sy;
    }
    return any;
}

// ---------------------------------------------------------------- labels
bool Touch::LoadFont(const u8* ttf, size_t size) {
    if (!ttf || size < 64)
        return false;
    stbtt_fontinfo font;
    if (!stbtt_InitFont(&font, ttf, stbtt_GetFontOffsetForIndex(ttf, 0)))
        return false;
    constexpr int kPx = 72, kPad = 3;
    const float scale = stbtt_ScaleForPixelHeight(&font, float(kPx));
    int ascent, descent, gap;
    stbtt_GetFontVMetrics(&font, &ascent, &descent, &gap);
    const int cell_h = int(std::ceil(float(ascent - descent) * scale)) + 2 * kPad;
    std::vector<const char*> labels;
    labels.push_back(kNotice);
    for (const Control& c : kControls)
        if (c.label[0] && c.shape != Arm) // (the D-pad's arrows are drawn below, not typed)
            labels.push_back(c.label);
    // One row: each label's letters side by side.
    std::vector<int> widths;
    int total = 0;
    for (const char* l : labels) {
        int w = 2 * kPad;
        for (const char* p = l; *p; p++) {
            int adv, lsb;
            stbtt_GetCodepointHMetrics(&font, *p, &adv, &lsb);
            w += int(std::ceil(float(adv) * scale));
        }
        widths.push_back(w);
        total += w;
    }
    std::lock_guard lk(mutex_);
    atlas_w_ = u32(common::AlignUp(u64(total) + 4 * u64(cell_h), 4));
    atlas_h_ = u32(cell_h);
    atlas_.assign(size_t(atlas_w_) * atlas_h_, 0);
    glyphs_.clear();
    int x0 = 0;
    for (size_t i = 0; i < labels.size(); i++) {
        float pen = float(x0 + kPad);
        for (const char* p = labels[i]; *p; p++) {
            int adv, lsb, bx0, by0, bx1, by1;
            stbtt_GetCodepointHMetrics(&font, *p, &adv, &lsb);
            stbtt_GetCodepointBitmapBox(&font, *p, scale, scale, &bx0, &by0, &bx1, &by1);
            const int gx = int(pen) + bx0, gy = kPad + int(float(ascent) * scale) + by0;
            if (gx >= 0 && gy >= 0 && gx + (bx1 - bx0) <= int(atlas_w_) && gy + (by1 - by0) <= int(atlas_h_))
                stbtt_MakeCodepointBitmap(&font, atlas_.data() + size_t(gy) * atlas_w_ + gx, bx1 - bx0, by1 - by0, int(atlas_w_), scale,
                                          scale, *p);
            pen += float(adv) * scale;
        }
        glyphs_.push_back({labels[i], float(x0) / float(atlas_w_), 0.0f, float(x0 + widths[i]) / float(atlas_w_), 1.0f,
                           float(widths[i]) / float(cell_h)});
        x0 += widths[i];
    }
    // Four arrowheads for the D-pad: triangles, 4x4 samples a pixel.
    static const char* const kArrows[4] = {"^", "v", "<", ">"};
    for (int k = 0; k < 4; k++) {
        for (int y = 0; y < cell_h; y++)
            for (int x = 0; x < cell_h; x++) {
                int hits = 0;
                for (int sy = 0; sy < 4; sy++)
                    for (int sx = 0; sx < 4; sx++) {
                        float px = (float(x) + (float(sx) + 0.5f) / 4.0f) / float(cell_h) * 2.0f - 1.0f;
                        float py = (float(y) + (float(sy) + 0.5f) / 4.0f) / float(cell_h) * 2.0f - 1.0f;
                        if (k == 1)
                            py = -py;
                        else if (k == 2)
                            std::swap(px, py);
                        else if (k == 3)
                            std::swap(px, py), py = -py;
                        // (pointing up: the tip at y = -0.62, the base at y = 0.5)
                        hits += py <= 0.5f && py >= -0.62f && std::fabs(px) <= (py + 0.62f) * 0.72f;
                    }
                atlas_[size_t(y) * atlas_w_ + size_t(x0 + x)] = u8(hits * 255 / 16);
            }
        glyphs_.push_back({kArrows[k], float(x0) / float(atlas_w_), 0.0f, float(x0 + cell_h) / float(atlas_w_), 1.0f, 1.0f});
        x0 += cell_h;
    }
    return true;
}

const Touch::Glyph* Touch::FindGlyph(const char* label) const {
    for (const Glyph& g : glyphs_)
        if (!std::strcmp(g.label, label))
            return &g;
    return nullptr;
}

// ---------------------------------------------------------------- overlay
void Touch::Draw(std::vector<gpu::OverlayItem>& out, u32 width, u32 height) {
    using Item = gpu::OverlayItem;
    std::lock_guard lk(mutex_);
    const int w = int(width), h = int(height);
    const float u = Unit(w, h);
    if (notice_.load(std::memory_order_relaxed)) { // under the + and - buttons, at full strength whatever the controls do
        if (const Glyph* g = FindGlyph(kNotice)) {
            Item box, text;
            text.glyph = true;
            text.hh = 0.022f * u, text.hw = text.hh * g->aspect;
            text.x = float(w) * 0.5f, text.y = 0.165f * u;
            text.u0 = g->u0, text.v0 = g->v0, text.u1 = g->u1, text.v1 = g->v1;
            text.fill[0] = kGold[0], text.fill[1] = kGold[1], text.fill[2] = kGold[2], text.fill[3] = 0.95f;
            box.x = text.x, box.y = text.y, box.hw = text.hw + 0.030f * u, box.hh = 0.034f * u, box.radius = box.hh;
            box.fill[0] = kDark[0], box.fill[1] = kDark[1], box.fill[2] = kDark[2], box.fill[3] = 0.62f;
            out.push_back(box);
            out.push_back(text);
        }
    }
    // With a controller in use the controls are in the way: they fade out a while after the last touch.
    float opacity = kOpacity;
    if (controller_) {
        const float idle = std::chrono::duration<float>(std::chrono::steady_clock::now() - last_touch_).count();
        const float limit = std::chrono::duration<float>(kFadeAfter).count();
        opacity *= std::clamp(1.0f - (idle - limit) * 2.0f, 0.0f, 1.0f);
    }
    if (opacity <= 0.01f)
        return;
    auto color = [&](float* dst, const float* rgb, float a) {
        dst[0] = rgb[0], dst[1] = rgb[1], dst[2] = rgb[2], dst[3] = a * opacity;
    };
    auto shape = [&](float x, float y, float hw, float hh, float radius, bool pressed, float ring_px) {
        Item it;
        it.x = x, it.y = y, it.hw = hw, it.hh = hh, it.radius = radius, it.ring_px = ring_px;
        color(it.fill, pressed ? kGold : kDark, pressed ? 0.85f : 0.34f);
        color(it.ring, pressed ? kWhite : kGold, 0.95f);
        out.push_back(it);
    };
    bool held[std::size(kControls)] = {};
    const Finger* left = nullptr;
    const Finger* right = nullptr;
    for (auto& f : fingers_) {
        if (!f.down)
            continue;
        if (f.control >= 0)
            held[f.control] = true;
        else if (f.control == -2)
            left = &f;
        else
            right = &f;
    }
    const float ring = std::max(2.0f, u * 0.006f);
    // The left stick: at rest in its corner, or where the finger landed.
    {
        const float reach = kStickReach * u;
        float bx = kStickX * u, by = float(h) - (1.0f - kStickY) * u, kx = bx, ky = by;
        if (left) {
            bx = left->ox, by = left->oy;
            float dx = left->x - bx, dy = left->y - by;
            if (const float len = std::hypot(dx, dy); len > reach)
                dx *= reach / len, dy *= reach / len;
            kx = bx + dx, ky = by + dy;
        }
        shape(bx, by, reach, reach, reach, false, ring);
        shape(kx, ky, reach * 0.46f, reach * 0.46f, reach * 0.46f, left != nullptr, ring);
    }
    if (right) { // the camera: shown only while it is dragged
        const float reach = kCameraReach * u;
        float dx = right->x - right->ox, dy = right->y - right->oy;
        if (const float len = std::hypot(dx, dy); len > reach)
            dx *= reach / len, dy *= reach / len;
        shape(right->ox, right->oy, reach, reach, reach, false, ring);
        shape(right->ox + dx, right->oy + dy, reach * 0.36f, reach * 0.36f, reach * 0.36f, true, ring);
    }
    { // the D-pad's centre, joining its four arms
        Item it;
        it.x = 0.15f * u, it.y = float(h) - (1.0f - 0.50f) * u;
        it.hw = it.hh = 0.040f * u;
        it.radius = 0.008f * u;
        color(it.fill, kDark, 0.34f);
        out.push_back(it);
    }
    for (int i = 0; i < int(std::size(kControls)); i++) {
        const Control& c = kControls[i];
        const Box b = Place(c, w, h);
        const float radius = c.shape == Circle ? b.hw : c.shape == Pill ? b.hh : std::min(b.hw, b.hh) * 0.35f;
        shape(b.x, b.y, b.hw, b.hh, radius, held[i], ring);
        if (const Glyph* g = c.label[0] ? FindGlyph(c.label) : nullptr) {
            Item it;
            it.glyph = true;
            it.hh = c.shape == Circle ? b.hw * 0.62f : c.shape == Arm ? std::min(b.hw, b.hh) * 0.62f
                    : b.hh * (c.label[1] ? 0.80f : 1.05f); // (a single sign on a pill, such as +, a little larger)
            it.hw = it.hh * g->aspect;
            it.x = b.x, it.y = b.y;
            it.u0 = g->u0, it.v0 = g->v0, it.u1 = g->u1, it.v1 = g->v1;
            color(it.fill, held[i] ? kDark : kWhite, 0.95f);
            out.push_back(it);
        }
    }
}

} // namespace android
