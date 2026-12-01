"""G2A animations (version 0050, little-endian), one per slot of ACTION\\MOTION\\*_mot.bin.

Header (0x20 bytes; 0x1C in version 0030, which has no flags word): "_A2G", "0500", u32 file size, f32 fps,
u32 [bits 0-15 last frame, 16-19 motion type (0 model), 20-31 target count], u32 key-info size,
u32 curve count, u32 flags. Then u32 per target: [bits 0-3 channel count, 4-13 global bone id,
14-31 dword offset into the key-info block]. Each channel: u16 kind (0 rotation, 1 translation, 2 scale),
u16 key count, u32 first curve, u16 key frames[count], padded to 4. Curves (32 bytes each) follow the key
info: four u64 rows (constant, linear, quadratic, cubic), each holding x, y, z as signed 20-bit values with a
shared 4-bit exponent: value = v * 2^(e-15). Rotations are exponential maps (axis * angle). All channels are
absolute local transforms (relative to the parent joint).

Format layout learnt from public notes on the KT G1 family (Project-G1M by Joschuka and forks); this is an
independent implementation.
"""
import math
import struct

ROT, TRANS, SCALE = 0, 1, 2


def _s20(v):
    v &= 0xFFFFF
    return v - 0x100000 if v & 0x80000 else v


def _row(u):
    e = (u >> 60) & 15
    f = 2.0 ** (e - 15)
    return (_s20(u >> 40) * f, _s20(u >> 20) * f, _s20(u) * f)


class Channel:
    __slots__ = ('kind', 'frames', 'curves')

    def __init__(self, kind, frames, curves):
        self.kind, self.frames, self.curves = kind, frames, curves

    def eval(self, f, last):
        fr = self.frames
        if len(fr) == 1:
            return self.curves[0][0]
        ends = list(fr)
        if ends[-1] != last:
            ends.append(last)
        k = 0
        while k + 1 < len(ends) - 1 and f >= ends[k + 1]:
            k += 1
        k = min(k, len(self.curves) - 1)
        t0, t1 = ends[k], ends[k + 1] if k + 1 < len(ends) else ends[k]
        u = (f - t0) / (t1 - t0) if t1 > t0 else 0.0
        u = min(max(u, 0.0), 1.0)
        c0, c1, c2, c3 = self.curves[k]
        return tuple(c0[i] + c1[i] * u + c2[i] * u * u + c3[i] * u * u * u for i in range(3))


class G2A:
    def __init__(self, data):
        magic, ver, size, fps, w, kis, ncurves = struct.unpack_from('<4s4sIfIII', data, 0)
        if magic != b'_A2G':
            raise ValueError('not a G2A')
        self.version = ver[::-1].decode()
        head = 0x20 if self.version >= '0040' else 0x1C     # version 0030 has no flags word
        self.fps = fps
        self.last_frame = w & 0xFFFF
        self.motion_type = (w >> 16) & 15
        ntargets = w >> 20
        kbase = head + ntargets * 4
        cbase = kbase + kis
        self.tracks = {}            # gid -> {kind: Channel}
        for i in range(ntargets):
            t = struct.unpack_from('<I', data, head + 4 * i)[0]
            n, gid, off = t & 15, (t >> 4) & 0x3FF, (t >> 14) * (4 if head == 0x20 else 1)  # 0030: bytes
            p = kbase + off
            chans = {}
            for _ in range(n):
                kind, kc, ci = struct.unpack_from('<HHI', data, p)
                frames = struct.unpack_from('<%dH' % kc, data, p + 8)
                p += 8 + 2 * kc
                p = (p + 3) & ~3
                curves = []
                for k in range(kc):
                    rows = struct.unpack_from('<4Q', data, cbase + 32 * (ci + k))
                    curves.append(tuple(_row(r) for r in rows))
                chans[kind] = Channel(kind, frames, curves)
            self.tracks[gid] = chans

    @property
    def frame_count(self):
        return self.last_frame + 1

    def sample(self, gid, kind, f):
        ch = self.tracks.get(gid, {}).get(kind)
        if ch is None:
            return None
        return ch.eval(f, self.last_frame)


def expmap_quat(v):
    """exponential map (x, y, z) -> quaternion (x, y, z, w)"""
    x, y, z = v
    th = math.sqrt(x * x + y * y + z * z)
    if th < 1.2e-5:
        return (x * 0.5, y * 0.5, z * 0.5, math.cos(th * 0.5))
    s = math.sin(th * 0.5) / th
    return (x * s, y * s, z * s, math.cos(th * 0.5))
