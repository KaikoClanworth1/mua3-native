// On-screen controls for phones: a virtual pad from the fingers on the screen, merged into player 1, and what the
// renderer's overlay draws for it.
//
// Sizes follow the height of the 16:9 area in the window, so the near-square inner screen of a foldable does not make
// the controls huge. The play controls are anchored to the window's left and right edges and to its bottom (under the
// thumbs; on a tall screen they sit over the black bar below the picture); + and - are at the top.
#pragma once
#include <atomic>
#include <chrono>
#include <mutex>
#include <vector>

#include "common/common.h"
#include "core/hle/hid.h"
#include "gpu/overlay.h"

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
    // A controller is connected: the controls fade out until the screen is touched again.
    void SetControllerConnected(bool on) { controller_ = on; }
    // The "building shaders" notice at the top of the screen (shown with or without the controls).
    void SetNotice(bool on) { notice_ = on; }

    // The labels' font (a TrueType file's bytes): bakes the atlas the overlay's glyphs come from. False: no labels.
    bool LoadFont(const u8* ttf, size_t size);
    const std::vector<u8>& AtlasPixels() const { return atlas_; }
    u32 AtlasWidth() const { return atlas_w_; }
    u32 AtlasHeight() const { return atlas_h_; }
    // The overlay for a window of this size (the renderer's thread).
    void Draw(std::vector<gpu::OverlayItem>& out, u32 width, u32 height);

private:
    enum Shape : u8 { Circle, Pill, Arm };
    struct Control {
        u64 button;
        const char* label; // "" = none
        Shape shape;
        int anchor;   // -1 left edge, 0 centre, 1 right edge
        bool top;     // from the top edge (else from the bottom)
        float dx, dy; // centre, in units of the 16:9 height: from the anchor, and down from the top of that height
        float hw, hh; // half size, in the same units (a circle's radius is hw)
    };
    static const Control kControls[];
    struct Finger {
        u64 id = 0;
        bool down = false;
        int control = -1; // index in kControls, -2 left stick, -3 right stick
        float ox = 0, oy = 0, x = 0, y = 0; // where it landed and where it is (pixels)
    };
    struct Glyph {
        const char* label;
        float u0, v0, u1, v1, aspect; // in the atlas; width / height
    };
    struct Box {
        float x, y, hw, hh;
    };
    static float Unit(int width, int height);
    static Box Place(const Control& c, int width, int height);
    static int Hit(float x, float y, int width, int height);
    const Glyph* FindGlyph(const char* label) const;

    std::mutex mutex_;
    Finger fingers_[10];
    int width_ = 1, height_ = 1;
    bool controller_ = false;
    std::atomic<bool> notice_{false};
    std::chrono::steady_clock::time_point last_touch_ = std::chrono::steady_clock::now();
    std::vector<u8> atlas_;
    u32 atlas_w_ = 0, atlas_h_ = 0;
    std::vector<Glyph> glyphs_;
};

} // namespace android
