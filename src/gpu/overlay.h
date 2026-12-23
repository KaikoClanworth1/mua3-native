#pragma once
// What a renderer draws over the shown frame for the platform layer (the on-screen controls): rounded boxes with a
// fill and a ring, and pieces of a one-channel atlas (text), in window pixels, back to front.
#include "common/common.h"

namespace gpu {

struct OverlayItem {
    float x = 0, y = 0;         // centre
    float hw = 0, hh = 0;       // half size (a circle is a box whose corner radius is its half size)
    float radius = 0;           // corner radius
    float ring_px = 0;          // ring width, inside the edge
    float fill[4] = {0, 0, 0, 0};
    float ring[4] = {0, 0, 0, 0};
    bool glyph = false;         // a piece of the atlas instead, tinted with `fill`
    float u0 = 0, v0 = 0, u1 = 0, v1 = 0;
};

} // namespace gpu
