"""KTFK terrain (STAGE\\STnnn\\STnnn.pktf, entry 0 of its TRRRESPK pack), as MUA3 stores it.

Header (after "KFTK", "0280"): u32[40]:
  [0] ?, [1] end, [2] layer texture bank (G1T, 16 BC3), [3] normal bank (G1T), [4] macro colour bank (G1T, 1 BC3),
  [5] KHM_ per-cell colour map, [8..11] ?, [10] node count, [11] leaf count, [12] patch count,
  [13] ?, [14] vertex buffer bytes, [15] index buffer bytes, f32 [31] cell size, [34] grid cells (u16 x, u16 z).
Then the quadtree nodes: records starting f32 centre[3], 1.0, half extents[3] (variable-length lists follow).
Right before the vertex buffer: patch count x (u32 vertex byte offset, u32 index byte offset).
Vertex buffer (16 bytes per vertex): u16 grid x, u16 height (int16), u16 grid z, i16 morph, u32, u32 (normals).
Index buffer: u16 triangle strips (degenerate triangles join the runs), indices local to the patch.
Before the patch table: [13] draw records of 6 u32 (flags, layers, vertex start, vertex count, index start,
index count). Each patch's draws start with flags 0x10000: its base strip (the whole ground); the patch's later
draws are extra strips that overlay blend layers on parts of it.

World position (game units, Y up): x = gx * cell, z = gz * cell,
y = q.centre_y + int16(h) * q.extent_y / 32767, where q is the root's child (quadrant) node holding the patch.
(Read off the game's terrain vertex shader: height = h * scale + offset per draw; checked against placed
objects on several stages.)
"""
import struct

import numpy as np

from . import g1t

VERT = np.dtype([('x', '<u2'), ('h', '<u2'), ('z', '<u2'), ('m', '<i2'), ('n0', '<u4'), ('n1', '<u4')])


class Node:
    __slots__ = ('cx', 'cy', 'cz', 'ex', 'ey', 'ez')

    def __init__(self, f):
        self.cx, self.cy, self.cz, _, self.ex, self.ey, self.ez = f

    def contains(self, x0, x1, z0, z1, slack=1.0):
        return (self.cx - self.ex - slack <= x0 and x1 <= self.cx + self.ex + slack and
                self.cz - self.ez - slack <= z0 and z1 <= self.cz + self.ez + slack)


class Patch:
    def __init__(self, verts, indices, node, quadrant, cell):
        self.verts = verts
        self.indices = indices
        self.node = node              # smallest node holding the patch (its LOD level)
        self.quadrant = quadrant
        self.cell = cell

    def positions(self):
        q = self.quadrant
        h = self.verts['h'].astype(np.int16).astype(np.float64)
        y = q.cy + h * q.ey / 32767.0
        return np.stack([self.verts['x'] * self.cell, y, self.verts['z'] * self.cell], 1)

    def triangles(self):
        idx = self.indices.astype(np.int64)
        if len(idx) < 3:
            return np.zeros((0, 3), np.int64)
        a, b, c = idx[:-2], idx[1:-1], idx[2:]
        odd = (np.arange(len(a)) & 1).astype(bool)
        t = np.stack([a, np.where(odd, c, b), np.where(odd, b, c)], 1)
        keep = (a != b) & (b != c) & (a != c) & (t < len(self.verts)).all(1)
        return t[keep]


class Terrain:
    def __init__(self, data):
        if data[:4] != b'KFTK':
            raise ValueError('not a KTFK terrain')
        self.data = data
        H = struct.unpack_from('<40I', data, 8)
        F = struct.unpack_from('<40f', data, 8)
        self.H, self.F = H, F
        self.cell = F[31]
        self.cells = (H[34] & 0xFFFF, H[34] >> 16)
        npatch, vbytes, ibytes = H[12], H[14], H[15]
        vb = H[2] - ibytes - vbytes
        ib = vb + vbytes
        tab = vb - 8 * npatch
        self.nodes = []
        for o in range(0xA8, tab - 28, 4):
            f = struct.unpack_from('<7f', data, o)
            if f[3] == 1.0 and f[4] > 0 and f[6] > 0 and f[0] >= 0 and f[2] >= 0 and 0 <= f[5] < 1e6 \
                    and f[4] < 1e7 and abs(f[4] - f[6]) < 1e-3:
                self.nodes.append(Node(f))
        root = max(self.nodes, key=lambda n: n.ex)
        quads = [n for n in self.nodes if abs(n.ex - root.ex / 2) < 1.0] or [root]
        pairs = [struct.unpack_from('<II', data, tab + 8 * i) for i in range(npatch)] + [(vbytes, ibytes)]
        ndraw = H[13]
        draws = [struct.unpack_from('<6I', data, tab - 24 * ndraw + 24 * i) for i in range(ndraw)]
        base = [d for d in draws if d[0] == 0x10000]
        if len(base) != npatch:
            base = [None] * npatch
        self.patches = []
        for i in range(npatch):
            v = np.frombuffer(data[vb + pairs[i][0]:vb + pairs[i + 1][0]], VERT)
            ix = np.frombuffer(data[ib + pairs[i][1]:ib + pairs[i + 1][1]], '<u2')
            if base[i] is not None:
                ix = ix[base[i][4]:base[i][4] + base[i][5]] + 0   # base strip only
                ix = ix + base[i][2] if base[i][2] else ix
            if not len(v):
                continue
            x0, x1 = v['x'].min() * self.cell, v['x'].max() * self.cell
            z0, z1 = v['z'].min() * self.cell, v['z'].max() * self.cell
            holders = [n for n in self.nodes if n.contains(x0, x1, z0, z1)]
            node = min(holders, key=lambda n: n.ex) if holders else root
            cx, cz = (x0 + x1) / 2, (z0 + z1) / 2
            quad = min(quads, key=lambda n: (n.cx - cx) ** 2 + (n.cz - cz) ** 2)
            self.patches.append(Patch(v, ix, node, quad, self.cell))
        self.size = (self.cells[0] * self.cell, self.cells[1] * self.cell)

    def finest(self):
        """The patches to draw: the coarse LOD patches are left out where finer patches cover their node."""
        out = []
        for p in self.patches:
            n = p.node
            finer = any(q is not p and q.node.ex < n.ex - 1 and n.contains(q.node.cx, q.node.cx, q.node.cz, q.node.cz)
                        for q in self.patches)
            if not finer:
                out.append(p)
        return out

    def texture_bank(self, which):
        """which: 'layers' (H[2]), 'normals' (H[3]) or 'colour' (H[4])."""
        a = {'layers': self.H[2], 'normals': self.H[3], 'colour': self.H[4]}[which]
        b = sorted(x for x in (self.H[2], self.H[3], self.H[4], self.H[5], self.H[1]) if x > a)[0]
        return g1t.G1T(self.data[a:b])
