"""G1CO collision (version "2", little-endian), as stored in the stage's COLRESPK (.pg1co) packs.

Shape header (16 bytes): "G1CO" (stored "OC1G"), "2\\0\\0\\0", u8 0, u8 0, u8 1, u8 kind (0 primitive, 1 mesh),
u32 size.
Primitive: u8 primitive type, then f32 centre[3]+pad, rotation rows 3 x (f32[3]+pad), half extents f32[3]+pad.
Mesh: a "BVH_" block: "_BVH", "2\\0\\0\\0", u32 0, u32 size, u32 node count, u32 node offset (48-byte nodes),
u32 triangle count, u32 triangle offset (3 x u16 each), u32 vertex count, u32 vertex offset (f32[4] each); offsets are
relative to the block.
"""
import struct

import numpy as np


class Box:
    def __init__(self, ptype, center, rot, extents):
        self.ptype, self.center, self.rot, self.extents = ptype, center, rot, extents


class Mesh:
    def __init__(self, verts, tris):
        self.verts, self.tris = verts, tris


def parse_shape(s):
    if len(s) < 16 or s[:4] != b'OC1G':
        return None
    kind = s[11]
    if kind == 0:
        if len(s) < 97:
            return None
        ptype = s[16]
        f = struct.unpack_from('<20f', s, 17)
        center = np.array(f[0:3])
        rot = np.array([f[4:7], f[8:11], f[12:15]])
        ext = np.array(f[16:19])
        return Box(ptype, center, rot, ext)
    b = 16
    if s[b:b + 4] != b'_BVH':
        return None
    nn, no, tc, to, vc, vo = struct.unpack_from('<6I', s, b + 16)
    tris = np.frombuffer(s, '<u2', tc * 3, b + to).reshape(-1, 3).astype(np.int64)
    verts = np.frombuffer(s, '<f4', vc * 4, b + vo).reshape(-1, 4)[:, :3].astype(np.float64)
    tris = tris[(tris < vc).all(1)]
    return Mesh(verts, tris)


def parse_pack(entry_shapes):
    """entry_shapes: list of sub-entries of one G1COPACK (first is HEAD_DAT). Returns [shape]."""
    out = []
    for s in entry_shapes:
        if s and s[:4] == b'OC1G':
            sh = parse_shape(s)
            if sh is not None:
                out.append(sh)
    return out
