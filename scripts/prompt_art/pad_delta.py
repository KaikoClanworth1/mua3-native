#!/usr/bin/env python3
"""Pad art deltas for the MUA3 native port: PlayStation and Xbox versions of the game's button prompts and of the
screens that show a controller, based on CREDIT_NAME's hand-made controller icon set.

What is written to src/core/hle/pad_art_data.cpp is never a game texture and never a whole edited one: for every
texture the set changes, only the 4 x 4 pixel blocks that differ from the game's own texture (the same texture or
the closest one of the same pack, e.g. the set's Xbox "A" is the game's "B" icon unchanged: nothing is stored).
The port applies them at run time onto the player's own game files (hle::pad_art).

Left out of the set on purpose and drawn here instead, as our own art (no vendor artwork, no logos):
  - the controller drawings in the button configuration diagram (the set used third-party drawings there);
    the set's own lines, rings and button icons around them are kept;
  - the controller pictures of the "controller join" icons and of the title / hero select player icon;
  - the HOME icon stays the game's own (the set had platform logos).

  python scripts/prompt_art/pad_delta.py --friend <the set's folder> --game <game romfs>/UI/screenlayout
         [--preview out.png]

Needs Pillow and numpy; the set and the game files are only read, neither is in this repository.
"""
import argparse
import io
import math
import os
import struct
import sys

import numpy as np
from PIL import Image, ImageChops, ImageDraw, ImageFilter

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, '..', '..', 'tools'))
import embed  # noqa: E402
import gen  # noqa: E402
from mua3_formats import kslt as K  # noqa: E402

SETS = (('X1', 0, 'xbox'), ('PS3', 1, 'ps'))
PACK = '80_button_icon.ext'
# Not the set's own work (third-party drawings, platform logos): never read into the output
SKIP = {(PACK, 'btn_HOME_icon')}
REDRAWN = {('99_controller_join.ext', 'ctr_joy_con_double_icon'), ('99_controller_join.ext', 'ctr_joy_con_single_icon'),
           ('99_controller_join.ext', 'ctr_pro_icon'), ('10_title_menu_01', 'ctr_joy_con_double_icon'),
           ('05_chara_select_A_list_parts_B', 'ctr_joy_con_double_icon')}
DIAGRAM = ('09_option_btn_config', 'option_btn_config_img')
PAD_BOX = (298, 204, 588, 412)  # where the diagram's controller drawing is (x0, y0, x1, y1)
# The diagram's list of face buttons (light attack, heavy attack, jump, interact: the game's Y, X, B, A), drawn in the
# set for Switch positions. By letter the pad's buttons trade places in pairs (see pad_art.cpp): rows 1 <-> 2, 3 <-> 4.
FACE_X = (600, 632)
FACE_ROWS = ((248, 288), (332, 376))  # the tops of each pair of rows
FACE_H = 32


# ---- reading

def bc3_decode(px, w, h):
    dds = b'DDS ' + struct.pack('<7I', 124, 0x81007, h, w, len(px), 0, 1) + b'\0' * 44 + \
        struct.pack('<2I4s5I', 32, 4, b'DXT5', 0, 0, 0, 0, 0) + struct.pack('<5I', 0x1000, 0, 0, 0, 0)
    return np.asarray(Image.open(io.BytesIO(dds + bytes(px))).convert('RGBA'))


def game_rgba(k, t):
    """A game texture as RGBA (RGBA8 textures hold B, G, R, A)."""
    px = k.pixels(t)
    if t.kind == 'BC3':
        return bc3_decode(px, t.width, t.height)
    if t.kind == 'RGBA8':
        return np.frombuffer(px, np.uint8).reshape(t.height, t.width, 4)[..., [2, 1, 0, 3]]
    return None


def friend_rgba(path, t):
    """The set's image for game texture t as RGBA, or None if it cannot be compared (another size)."""
    raw = open(path, 'rb').read()
    if t.kind == 'RGBA8':
        body = raw[128:128 + t.size]
        if len(body) != t.size:
            return None
        # the set's tool wrote the game's bytes g0..g3 as g0, g3, g2, g1: back to the game's order, then to RGBA
        g = np.frombuffer(body, np.uint8).reshape(t.height, t.width, 4)[..., [0, 3, 2, 1]]
        return g[..., [2, 1, 0, 3]]
    a = np.asarray(Image.open(io.BytesIO(raw)).convert('RGBA'))
    return a if a.shape == (t.height, t.width, 4) else None


def blocks_changed(a, b, exact):
    """Which 4 x 4 blocks of a differ from b (a boolean array, rows of blocks)."""
    h, w = a.shape[:2]
    bh, bw = (h + 3) // 4, (w + 3) // 4
    if exact:
        d = (a != b).any(axis=2)
    else:  # BC3 both ways: what is visibly different (colour under alpha, or alpha)
        pa = a[..., :3].astype(np.int32) * a[..., 3:4] // 255
        pb = b[..., :3].astype(np.int32) * b[..., 3:4] // 255
        d = (np.abs(pa - pb).max(axis=2) > 20) | (np.abs(a[..., 3].astype(np.int32) - b[..., 3]) > 20)
    full = np.zeros((bh * 4, bw * 4), bool)
    full[:h, :w] = d
    return full.reshape(bh, 4, bw, 4).any(axis=(1, 3))


# ---- our own drawings (flat technical style for the diagram, the prompt family's grey for the small icons)

def _glyphs(draw, s, cap, cx, cy, fill, k):
    w = gen.text_width(s, cap)
    x = cx - w / 2
    y = cy - cap / 2
    for ch in s:
        adv, ops = gen.GLYPHS[ch]
        for op in ops:
            pts = [((x + px * cap) * k, (y + py * cap) * k) for px, py in op[1]]
            if op[0] == 'S':
                wd = op[2] * cap * k
                for i in range(len(pts) - 1):
                    (ax, ay), (bx, by) = pts[i], pts[i + 1]
                    ln = math.hypot(bx - ax, by - ay) or 1
                    nx, ny = -(by - ay) / ln * wd / 2, (bx - ax) / ln * wd / 2
                    draw.polygon([(ax + nx, ay + ny), (bx + nx, by + ny), (bx - nx, by - ny), (ax - nx, ay - ny)], fill=fill)
                for ax, ay in pts[1:-1]:
                    draw.ellipse([ax - wd / 2, ay - wd / 2, ax + wd / 2, ay + wd / 2], fill=fill)
            else:
                draw.polygon(pts, fill=fill if op[0] == 'P' else None)
        x += (adv + 0.09) * cap


class Flat:
    """A small flat-colour painter: shapes in drawing units, supersampled, with outlines grown around masks."""

    def __init__(self, w, h, ss=4):
        self.w, self.h, self.k = w, h, ss
        self.im = Image.new('RGBA', (w * ss, h * ss), (0, 0, 0, 0))

    def mask(self):
        return Image.new('L', self.im.size, 0)

    def paint(self, mask, col, outline=0.0, line=(26, 28, 34)):
        if outline > 0:
            r = int(round(outline * self.k))
            grown = mask.filter(ImageFilter.MaxFilter(2 * r + 1)).filter(ImageFilter.GaussianBlur(r * 0.35)).point(lambda v: 255 if v > 96 else 0)
            self.im.paste(Image.new('RGBA', self.im.size, line + (255,)), (0, 0), grown)
        self.im.paste(Image.new('RGBA', self.im.size, tuple(col) + (255,)), (0, 0), mask)

    def result(self):
        # premultiplied downsample
        a = np.asarray(self.im, np.float32)
        k = self.k
        al = a[..., 3:4] / 255.0
        pm = (a[..., :3] * al).reshape(self.h, k, self.w, k, 3).mean(axis=(1, 3))
        am = al.reshape(self.h, k, self.w, k, 1).mean(axis=(1, 3))
        out = np.zeros((self.h, self.w, 4), np.float32)
        nz = am[..., 0] > 1e-5
        out[..., :3][nz] = pm[nz] / am[nz]
        out[..., 3] = am[..., 0] * 255
        return np.clip(np.rint(out), 0, 255).astype(np.uint8)


def draw_pad(f, kind, ox=0.0, oy=0.0, s=1.0, pal=None, detail=True):
    """Our drawing of a twin-stick pad. kind 'ps': sticks side by side below, a cross of four keys on the left;
    'xbox': the left stick above, the d-pad below. Drawn in the diagram's coordinates (so that its buttons sit where
    the set's lines end), moved by (ox, oy) and scaled by s around the pad's centre for the small icons."""
    pal = pal or dict(body=(203, 205, 209), dark=(58, 61, 68), mid=(96, 100, 108), line=(26, 28, 34), mark=(203, 205, 209))
    k = f.k
    CX, CY = 444.0, 300.0

    def X(v):
        return (CX + (v - CX) * s + ox) * k

    def Y(v):
        return (CY + (v - CY) * s + oy) * k

    def R(v):
        return v * s * k

    def ell(d, cx, cy, rx, ry=None, fill=255):
        ry = rx if ry is None else ry
        d.ellipse([X(cx) - R(rx), Y(cy) - R(ry), X(cx) + R(rx), Y(cy) + R(ry)], fill=fill)

    def rr(d, x0, y0, x1, y1, r, fill=255):
        d.rounded_rectangle([X(x0), Y(y0), X(x1), Y(y1)], radius=R(r), fill=fill)

    def poly(d, pts, fill=255):
        d.polygon([(X(x), Y(y)) for x, y in pts], fill=fill)

    def part(fn, col, outline=1.4):
        m = f.mask()
        fn(ImageDraw.Draw(m))
        f.paint(m, col, outline * s if outline else 0, pal['line'])

    ow = 1.5 if detail else 2.0 / max(s, 0.01) * 0.75
    if kind == 'ps':
        dp, fc, ls, rs = (366, 274), (526, 274), (407, 318), (485, 318)
        # grips behind, shoulders on top, then the body: two round ends joined by a bar, a housing for each stick
        part(lambda d: [poly(d, [(322, 286), (356, 300), (372, 330), (352, 376), (334, 384), (316, 372), (312, 320)]),
                        poly(d, [(570, 286), (536, 300), (520, 330), (540, 376), (558, 384), (576, 372), (580, 320)])], pal['dark'], ow)
        part(lambda d: [rr(d, 344, 212, 390, 240, 7), rr(d, 502, 212, 548, 240, 7)], pal['dark'], ow)
        part(lambda d: [ell(d, dp[0], dp[1], 45), ell(d, fc[0], fc[1], 45), rr(d, 366, 240, 526, 314, 6),
                        ell(d, ls[0], ls[1], 28), ell(d, rs[0], rs[1], 28)], pal['body'], ow)
        if detail:
            part(lambda d: [rr(d, 360, 251, 372, 268, 3), rr(d, 360, 280, 372, 297, 3), rr(d, 343, 268, 360, 280, 3),
                            rr(d, 372, 268, 389, 280, 3)], pal['mid'], 1.0)
            for (x, y), shape in (((fc[0], fc[1] - 18), 'triangle'), ((fc[0] - 18, fc[1]), 'square'), ((fc[0] + 18, fc[1]), 'circle'),
                                  ((fc[0], fc[1] + 18), 'cross')):
                part(lambda d, x=x, y=y: ell(d, x, y, 9.2), pal['mid'], 1.0)
                m = f.mask()
                d = ImageDraw.Draw(m)
                w = R(1.7)
                if shape == 'circle':
                    d.ellipse([X(x) - R(5), Y(y) - R(5), X(x) + R(5), Y(y) + R(5)], outline=255, width=int(w))
                elif shape == 'square':
                    d.rectangle([X(x) - R(4.4), Y(y) - R(4.4), X(x) + R(4.4), Y(y) + R(4.4)], outline=255, width=int(w))
                elif shape == 'cross':
                    d.line([X(x) - R(4.3), Y(y) - R(4.3), X(x) + R(4.3), Y(y) + R(4.3)], fill=255, width=int(w))
                    d.line([X(x) - R(4.3), Y(y) + R(4.3), X(x) + R(4.3), Y(y) - R(4.3)], fill=255, width=int(w))
                else:
                    p = [(X(x), Y(y) - R(5.6)), (X(x) + R(5.4), Y(y) + R(3.8)), (X(x) - R(5.4), Y(y) + R(3.8))]
                    d.line(p + [p[0], p[1]], fill=255, width=int(w), joint='curve')
                f.paint(m, pal['mark'])
            part(lambda d: [rr(d, 420, 262, 436, 270, 3), rr(d, 456, 262, 472, 270, 3)], pal['mid'], 1.0)
            part(lambda d: ell(d, 446, 288, 7.5), pal['mid'], 1.0)
            m = f.mask()
            d = ImageDraw.Draw(m)
            _glyphs(d, 'L', 8 * s, (CX + (367 - CX) * s + ox), (CY + (226.5 - CY) * s + oy), 255, k)
            _glyphs(d, 'R', 8 * s, (CX + (525 - CX) * s + ox), (CY + (226.5 - CY) * s + oy), 255, k)
            f.paint(m, pal['mark'])
        else:
            part(lambda d: [rr(d, 359, 252, 373, 296, 3), rr(d, 344, 267, 388, 281, 3)], pal['dark'], 0)
            part(lambda d: [ell(d, fc[0], fc[1] - 17, 8), ell(d, fc[0] - 17, fc[1], 8), ell(d, fc[0] + 17, fc[1], 8),
                            ell(d, fc[0], fc[1] + 17, 8)], pal['dark'], 0)
        for c in (ls, rs):
            part(lambda d, c=c: ell(d, c[0], c[1], 18.5), pal['dark'], 1.2 if detail else 0)
            if detail:
                part(lambda d, c=c: ell(d, c[0], c[1], 12.5), pal['mid'], 0)
    else:
        ls, dp, rs, fc = (373, 262), (408, 309), (481, 306), (518, 264)
        part(lambda d: [rr(d, 338, 212, 400, 240, 10), rr(d, 490, 212, 552, 240, 10)], pal['dark'], ow)
        # the body: a wide top with the grips growing out of it
        part(lambda d: [rr(d, 322, 220, 568, 336, 44),
                        poly(d, [(322, 262), (372, 290), (384, 330), (357, 388), (320, 388), (306, 356), (310, 300)]),
                        poly(d, [(568, 262), (518, 290), (506, 330), (533, 388), (570, 388), (584, 356), (580, 300)]),
                        ell(d, 338.5, 384, 19, 17), ell(d, 551.5, 384, 19, 17)], pal['body'], ow)
        if detail:
            part(lambda d: ell(d, dp[0], dp[1], 20), pal['mid'], 1.0)
            part(lambda d: [rr(d, dp[0] - 5.5, dp[1] - 16, dp[0] + 5.5, dp[1] + 16, 2.5), rr(d, dp[0] - 16, dp[1] - 5.5, dp[0] + 16, dp[1] + 5.5, 2.5)],
                 pal['dark'], 0)
            for (x, y), ch in (((fc[0], fc[1] - 16), 'Y'), ((fc[0] - 16, fc[1]), 'X'), ((fc[0] + 16, fc[1]), 'B'), ((fc[0], fc[1] + 16), 'A')):
                part(lambda d, x=x, y=y: ell(d, x, y, 8.6), pal['mid'], 1.0)
                m = f.mask()
                _glyphs(ImageDraw.Draw(m), ch, 8.2 * s, CX + (x - CX) * s + ox, CY + (y - CY) * s + oy, 255, k)
                f.paint(m, pal['mark'])
            part(lambda d: [ell(d, 431, 264, 5), ell(d, 459, 264, 5)], pal['mid'], 1.0)
            part(lambda d: ell(d, 445, 240, 8), pal['mid'], 1.0)
        else:
            part(lambda d: [rr(d, dp[0] - 6.5, dp[1] - 17, dp[0] + 6.5, dp[1] + 17, 3), rr(d, dp[0] - 17, dp[1] - 6.5, dp[0] + 17, dp[1] + 6.5, 3)],
                 pal['dark'], 0)
            part(lambda d: [ell(d, fc[0], fc[1] - 16, 7.6), ell(d, fc[0] - 16, fc[1], 7.6), ell(d, fc[0] + 16, fc[1], 7.6),
                            ell(d, fc[0], fc[1] + 16, 7.6)], pal['dark'], 0)
        for c in (ls, rs):
            part(lambda d, c=c: ell(d, c[0], c[1], 16.5), pal['dark'], 1.2 if detail else 0)
            if detail:
                part(lambda d, c=c: ell(d, c[0], c[1], 11), pal['mid'], 0)


def diagram_pad(kind):
    """Our pad drawing for the button configuration diagram: RGBA the size of PAD_BOX."""
    x0, y0, x1, y1 = PAD_BOX
    f = Flat(x1 - x0, y1 - y0)
    draw_pad(f, kind, ox=-x0, oy=-y0)
    return f.result()


def pad_icon(kind, players=1):
    """A 64 x 64 icon of our pad in the prompt family's look (grey, black outline, soft shadow)."""
    f = Flat(64, 64, 8)
    pal = dict(body=gen.FILL, dark=(40, 43, 50), mid=(40, 43, 50), line=(0, 0, 0), mark=gen.FILL)
    s = 0.205
    # (the pad's centre in drawing units is 444, 300 for 'ps' and about 444, 306 for 'xbox')
    draw_pad(f, kind, ox=32 - 444, oy=(33 if kind == 'ps' else 32) - 300, s=s, pal=pal, detail=False)
    icon = f.result().astype(np.float32)
    # shadow below right, like the game's icons
    a = Image.fromarray(icon[..., 3].astype(np.uint8), 'L')
    sh = ImageChops.offset(a, 2, 3).filter(ImageFilter.GaussianBlur(1.4))
    sha = np.asarray(sh, np.float32) / 255 * 0.5
    ia = icon[..., 3] / 255
    oa = ia + sha * (1 - ia)
    out = np.zeros_like(icon)
    nz = oa > 1e-4
    out[..., :3][nz] = (icon[..., :3][nz] * ia[nz][:, None]) / oa[nz][:, None]
    out[..., 3] = oa * 255
    return np.clip(np.rint(out), 0, 255).astype(np.uint8)


# ---- the deltas

class Entry:
    def __init__(self, set_id, file, texture, base, kind, w, h, changed, rgba, layout=2):
        self.set_id, self.file, self.texture, self.base, self.kind, self.w, self.h = set_id, file, texture, base, kind, w, h
        self.layout = layout  # 2: both BUTTONS layouts; 0 / 1: that one only, applied after the entry for both
        self.changed, self.rgba = changed, rgba  # (bh, bw) bool; (h, w, 4) RGBA the texture becomes

    def blob(self):
        bh, bw = self.changed.shape
        bits = np.packbits(self.changed.reshape(-1), bitorder='little').tobytes()
        full = np.zeros((bh * 4, bw * 4, 4), np.uint8)
        full[:self.h, :self.w] = self.rgba
        blocks = full.reshape(bh, 4, bw, 4, 4).transpose(0, 2, 1, 3, 4).reshape(bh * bw, 64)
        return bits + blocks[self.changed.reshape(-1)].tobytes()


def build(friend, game):
    entries = []
    notes = []
    pack = K.Kslt(open(os.path.join(game, '80_button_icon', PACK + '.kslt'), 'rb').read())
    pack_px = {bytes(pack.pixels(t)) for t in pack.textures}
    root = os.path.join(friend, 'screenlayout')
    for dev, set_id, set_name in SETS:
        for layout in sorted(os.listdir(root)):
            ddir = os.path.join(root, layout, dev)
            if not os.path.isdir(ddir):
                continue
            for kfile in sorted(os.listdir(ddir)):
                tdir = os.path.join(ddir, kfile)
                gp = os.path.join(game, layout, kfile + '.kslt')
                if not os.path.isdir(tdir) or not os.path.exists(gp):
                    continue
                k = K.Kslt(open(gp, 'rb').read())
                decoded = {}

                def dec(t):
                    if t.name not in decoded:
                        decoded[t.name] = game_rgba(k, t)
                    return decoded[t.name]

                for t in k.textures:
                    key = (kfile, t.name)
                    if not t.kind or key in SKIP:
                        continue
                    if key in REDRAWN:
                        icon = pad_icon(set_name)
                        if (t.width, t.height) != (64, 64):
                            notes.append('%s %s/%s: not 64 x 64, left alone' % (set_name, kfile, t.name))
                            continue
                        entries.append(Entry(set_id, kfile + '.kslt', t.name, '', t.kind, 64, 64, np.ones((16, 16), bool), icon))
                        continue
                    p = os.path.join(tdir, t.name + '.dds')
                    if not os.path.exists(p):
                        continue
                    a = friend_rgba(p, t)
                    if a is None:
                        continue
                    exact = t.kind == 'RGBA8'
                    g = dec(t)
                    if key == DIAGRAM:
                        # the set's diagram with its controller drawing taken out (only its yellow lines and rings
                        # stay inside the box) and ours put in
                        x0, y0, x1, y1 = PAD_BOX
                        a = a.copy()
                        box = a[y0:y1, x0:x1].astype(np.int32)
                        yellow = (box[..., 0] > 200) & (box[..., 1] > 165) & (box[..., 2] < 90) & (box[..., 3] > 128)
                        ours = diagram_pad(set_name).astype(np.float32)
                        res = ours.copy()
                        res[yellow] = box[yellow]
                        a[y0:y1, x0:x1] = np.clip(res, 0, 255).astype(np.uint8)
                    ch = blocks_changed(a, g, exact)
                    if key == DIAGRAM:  # every block of the box: nothing of the game's drawing may show through
                        x0, y0, x1, y1 = PAD_BOX
                        ch[y0 // 4:(y1 + 3) // 4, x0 // 4:(x1 + 3) // 4] = True
                    if not ch.any():
                        continue
                    if layout != '80_button_icon' and bytes(k.pixels(t)) in pack_px:
                        continue  # a copy of a button icon: swapped live with the pack's
                    base, best = t.name, int(ch.sum())
                    if key != DIAGRAM:
                        for o in k.textures:
                            if o.name != t.name and o.kind == t.kind and (o.width, o.height) == (t.width, t.height):
                                c2 = blocks_changed(a, dec(o), exact)
                                if int(c2.sum()) < best:
                                    base, best, ch = o.name, int(c2.sum()), c2
                    entries.append(Entry(set_id, kfile + '.kslt', t.name, base if best else base, t.kind, t.width, t.height, ch, a))
                    if key == DIAGRAM:
                        # by letter: the face button list with each pair of rows traded
                        b = a.copy()
                        ch0 = np.zeros_like(ch)
                        fx0, fx1 = FACE_X
                        for ya, yb in FACE_ROWS:
                            b[ya:ya + FACE_H, fx0:fx1] = a[yb:yb + FACE_H, fx0:fx1]
                            b[yb:yb + FACE_H, fx0:fx1] = a[ya:ya + FACE_H, fx0:fx1]
                            for y in (ya, yb):
                                ch0[y // 4:(y + FACE_H) // 4, fx0 // 4:fx1 // 4] = True
                        entries.append(Entry(set_id, kfile + '.kslt', t.name, t.name, t.kind, t.width, t.height, ch0, b, layout=0))
    return entries, notes


def write_cpp(path, entries):
    raw = bytearray()
    rows = []
    for e in entries:
        off = len(raw)
        raw += e.blob()
        rows.append('    {%d, %d, "%s", "%s", "%s", %d, %d, %d, %d, %d},' % (
            e.set_id, e.layout, e.file, e.texture, e.base, 0 if e.kind == 'BC3' else 1, e.w, e.h, off, int(e.changed.sum())))
    blob = embed.lz4_block(bytes(raw), 64)
    assert embed.lz4_unpack(blob, len(raw)) == bytes(raw)
    L = ['// GENERATED by scripts/prompt_art/pad_delta.py - do not edit. Pad art as differences from the game\'s own textures',
         '// (see pad_art.h): based on CREDIT_NAME\'s controller icon set, with our own controller drawings.',
         '#include "core/hle/pad_art_data.h"', '', 'namespace hle::pad_art::data {', '',
         'const u32 kRawSize = %d, kPackedSize = %d, kEntryCount = %d;' % (len(raw), len(blob), len(entries)),
         '// {set (0 Xbox, 1 PlayStation), BUTTONS layout (2 both; 0 by letter only, applied after), .kslt file, texture, the game texture it is applied onto ("" = none: every block is',
         '//  given), kind (0 BC3, 1 RGBA8 stored B G R A), width, height, offset in the unpacked data, changed 4x4 blocks}',
         '// data: a bit per block (rows of blocks, LSB first), then 64 bytes (16 RGBA pixels, by row) per changed block',
         'const Entry kEntries[] = {'] + rows + ['};', '', 'const u8 kPacked[] = {']
    for i in range(0, len(blob), 40):
        L.append(','.join(str(b) for b in blob[i:i + 40]) + ',')
    L += ['};', '', '} // namespace hle::pad_art::data']
    with open(path, 'w', encoding='utf-8', newline='\n') as f:
        f.write('\n'.join(L) + '\n')
    print('%s: %d entries, %d -> %d bytes packed' % (os.path.normpath(path), len(entries), len(raw), len(blob)))


def apply_entry(e, game):
    """What the port makes of an entry (for the preview): the base texture with the changed blocks put in."""
    layout = [d for d in os.listdir(game) if os.path.exists(os.path.join(game, d, e.file))][0]
    k = K.Kslt(open(os.path.join(game, layout, e.file), 'rb').read())
    bh, bw = e.changed.shape
    out = np.zeros((bh * 4, bw * 4, 4), np.uint8)
    if e.base:
        out[:e.h, :e.w] = game_rgba(k, k.find(e.base))
    full = np.zeros_like(out)
    full[:e.h, :e.w] = e.rgba
    m = np.repeat(np.repeat(e.changed, 4, axis=0), 4, axis=1)
    out[m] = full[m]
    return out[:e.h, :e.w]


def preview(path, entries, game):
    ims = []
    for e in entries:
        if e.layout != 2:  # (shown whole: the layout's version of the texture)
            im = Image.fromarray(e.rgba, 'RGBA').crop((0, 0, 900, e.h))
            ims.append((e, im))
            continue
        im = Image.fromarray(apply_entry(e, game), 'RGBA')
        if im.width > 600:
            im = im.crop((0, 0, 900, im.height))
        ims.append((e, im))
    W = 1840
    x = y = rowh = 0
    place = []
    for e, im in ims:
        if x + im.width + 6 > W:
            x, y, rowh = 0, y + rowh + 6, 0
        place.append((x, y, im))
        x += im.width + 6
        rowh = max(rowh, im.height)
    sheet = Image.new('RGBA', (W, y + rowh + 6), (30, 38, 62, 255))
    for x, y, im in place:
        sheet.alpha_composite(im, (x, y))
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    sheet.convert('RGB').save(path)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--friend', required=True)
    ap.add_argument('--game', required=True)
    ap.add_argument('--preview')
    ap.add_argument('--out', default=os.path.join(HERE, '..', '..', 'src', 'core', 'hle', 'pad_art_data.cpp'))
    a = ap.parse_args()
    entries, notes = build(a.friend, a.game)
    for n in notes:
        print('note:', n)
    for e in entries:
        print('%s%-5s %-32s %-28s onto %-24s %4dx%-4d %-5s %5d of %5d blocks' % (
            '' if e.layout == 2 else 'L%d ' % e.layout, 'ps' if e.set_id else 'xbox', e.file, e.texture, e.base or '(none)', e.w, e.h, e.kind, int(e.changed.sum()), e.changed.size))
    if a.preview:
        preview(a.preview, entries, a.game)
    write_cpp(a.out, entries)


if __name__ == '__main__':
    main()
