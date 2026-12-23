// On-screen controls for phones: a virtual pad from the fingers on the screen, merged into player 1.
// Sizes follow the height of the 16:9 area in the window, so the near-square inner screen of a foldable does not make
// them huge; the left group is anchored to the left edge, the right group to the right edge.
#pragma once
#include <mutex>
#include <vector>

#include "common/common.h"
#include "core/hle/hid.h"

union SDL_Event;

namespace android {

class Touch {
public:
    // A finger event from SDL (x, y from 0 to 1 across the window), and the window's size in pixels.
    void OnEvent(const SDL_Event& e, int width, int height);
    // Lifts every finger (the app left the screen, the phone was folded).
    void ReleaseAll();
    // Adds the fingers' state to player 1's pad. Returns true while a finger is down.
    bool Fill(hle::hid::PadInput& pad);

    // What to draw: circles in window pixels (the renderer's overlay).
    struct Shape {
        float x, y, r;
        bool pressed;
        const char* label; // "A", "ZL", "+", ... ; "" for a stick's base, null for its knob
    };
    std::vector<Shape> Shapes();

private:
    struct Control {
        u64 button;
        const char* label;
        int anchor;   // -1 left edge, 0 centre, 1 right edge
        float dx, dy; // in units of the 16:9 height: from the anchor, and from the top
        float r;
    };
    static const Control kControls[];
    struct Finger {
        u64 id = 0;
        bool down = false;
        int control = -1; // index in kControls, -2 left stick, -3 right stick
        float ox = 0, oy = 0, x = 0, y = 0; // where it landed and where it is (pixels)
    };
    void Place(const Control& c, float& x, float& y, float& r) const;
    std::mutex mutex_;
    Finger fingers_[10];
    int width_ = 1, height_ = 1;
};

} // namespace android
