#include "android/touch.h"

#include <algorithm>
#include <cmath>

#include <SDL3/SDL.h>

namespace android {

using namespace hle::hid;

// (the face buttons as on the console's pad: A right, B bottom, X top, Y left)
const Touch::Control Touch::kControls[] = {
    {A, "A", 1, -0.16f, 0.64f, 0.085f},     {B, "B", 1, -0.30f, 0.82f, 0.085f},     {X, "X", 1, -0.30f, 0.46f, 0.085f},
    {Y, "Y", 1, -0.44f, 0.64f, 0.085f},     {R, "R", 1, -0.13f, 0.30f, 0.070f},     {ZR, "ZR", 1, -0.29f, 0.14f, 0.070f},
    {L, "L", -1, 0.13f, 0.30f, 0.070f},     {ZL, "ZL", -1, 0.29f, 0.14f, 0.070f},   {Plus, "+", 0, 0.12f, 0.08f, 0.050f},
    {Minus, "-", 0, -0.12f, 0.08f, 0.050f}, {Up, "^", -1, 0.62f, 0.72f, 0.050f},    {Down, "v", -1, 0.62f, 0.90f, 0.050f},
    {Left, "<", -1, 0.53f, 0.81f, 0.050f},  {Right, ">", -1, 0.71f, 0.81f, 0.050f},
};

void Touch::Place(const Control& c, float& x, float& y, float& r) const {
    const float unit = std::min(float(height_), float(width_) * 9.0f / 16.0f);
    const float top = (float(height_) - unit) * 0.5f;
    const float base = c.anchor < 0 ? 0.0f : c.anchor > 0 ? float(width_) : float(width_) * 0.5f;
    x = base + c.dx * unit;
    y = top + c.dy * unit;
    r = c.r * unit;
}

void Touch::OnEvent(const SDL_Event& e, int width, int height) {
    if (e.type != SDL_EVENT_FINGER_DOWN && e.type != SDL_EVENT_FINGER_MOTION && e.type != SDL_EVENT_FINGER_UP &&
        e.type != SDL_EVENT_FINGER_CANCELED)
        return;
    std::lock_guard lk(mutex_);
    width_ = std::max(width, 1), height_ = std::max(height, 1);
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
        *f = {id, true, -1, x, y, x, y};
        float best = 1e30f;
        for (int i = 0; i < int(std::size(kControls)); i++) {
            float cx, cy, r;
            Place(kControls[i], cx, cy, r);
            const float d = std::hypot(x - cx, y - cy);
            if (d <= r * 1.25f && d < best) // (a little slack around each button)
                best = d, f->control = i;
        }
        if (f->control < 0) // anywhere else: the left half moves, the right half turns the camera
            f->control = x < float(width_) * 0.5f ? -2 : -3;
    } else if (f) {
        f->x = x, f->y = y;
        if (e.type != SDL_EVENT_FINGER_MOTION)
            f->down = false;
    }
}

void Touch::ReleaseAll() {
    std::lock_guard lk(mutex_);
    for (auto& f : fingers_)
        f.down = false;
}

bool Touch::Fill(PadInput& pad) {
    std::lock_guard lk(mutex_);
    const float unit = std::min(float(height_), float(width_) * 9.0f / 16.0f);
    bool any = false;
    for (auto& f : fingers_) {
        if (!f.down)
            continue;
        any = true;
        if (f.control >= 0) {
            pad.buttons |= kControls[f.control].button;
            continue;
        }
        const float reach = unit * (f.control == -2 ? 0.14f : 0.20f);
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

std::vector<Touch::Shape> Touch::Shapes() {
    std::lock_guard lk(mutex_);
    std::vector<Shape> out;
    bool held[std::size(kControls)] = {};
    const float unit = std::min(float(height_), float(width_) * 9.0f / 16.0f);
    for (auto& f : fingers_) {
        if (!f.down)
            continue;
        if (f.control >= 0) {
            held[f.control] = true;
            continue;
        }
        const float reach = unit * (f.control == -2 ? 0.14f : 0.20f);
        float dx = f.x - f.ox, dy = f.y - f.oy;
        if (const float len = std::hypot(dx, dy); len > reach)
            dx *= reach / len, dy *= reach / len;
        out.push_back({f.ox, f.oy, reach, false, ""});
        out.push_back({f.ox + dx, f.oy + dy, reach * 0.45f, true, nullptr});
    }
    for (int i = 0; i < int(std::size(kControls)); i++) {
        Shape s{};
        Place(kControls[i], s.x, s.y, s.r);
        s.pressed = held[i];
        s.label = kControls[i].label;
        out.push_back(s);
    }
    return out;
}

} // namespace android
