"""G1T texture banks (version 0060, platform 0x0A = Switch), little-endian.

Header: "GT1G", "0600", u32 file size, u32 table offset, u32 texture count, u32 platform, u32 unk,
u32 flags[count] (per texture), then at the table offset u32 offsets[count] relative to the table.
Each texture: 8 bytes [mips<<4 | z, format, log2 w | log2 h << 4, unk, unk, unk, unk, ext], when ext & 0x10 an
extended header (u32 size, then size-4 bytes; size >= 0x14 adds u32 width, u32 height), then the mip chain.
MUA3 stores texture data linearly (not Tegra block-linear swizzled).
"""
import struct

# format id -> (name, block bytes (0 = uncompressed), bytes per pixel when uncompressed, DDS FourCC or DXGI format)
FORMATS = {
    0x00: ('RGBA8', 0, 4, None),
    0x01: ('RGBA8', 0, 4, None),
    0x02: ('BGRA8', 0, 4, None),
    0x06: ('BC1', 8, 0, 71),
    0x07: ('BC2', 16, 0, 74),
    0x08: ('BC3', 16, 0, 77),
    0x59: ('BC1', 8, 0, 71),
    0x5A: ('BC2', 16, 0, 74),
    0x5B: ('BC3', 16, 0, 77),
    0x5C: ('BC4', 8, 0, 80),
    0x5D: ('BC5', 16, 0, 83),
    0x5E: ('BC6H', 16, 0, 95),
    0x5F: ('BC7', 16, 0, 98),
}
SRGB_DXGI = {71: 72, 74: 75, 77: 78, 98: 99}


class Tex:
    def __init__(self):
        self.mips = 1
        self.zbits = 0
        self.fmt = 0
        self.width = self.height = 0
        self.head = b''         # the 8 header bytes
        self.ext = b''          # the extended header (incl. its size field)
        self.data = b''         # mip chain
        self.flags = 0          # the per-texture u32 from the file header

    @property
    def srgb(self):
        return len(self.ext) >= 12 and self.ext[11] == 1

    def mip0_size(self):
        name, bb, bpp, _ = FORMATS.get(self.fmt, ('?', 0, 4, None))
        if bb:
            return max(1, (self.width + 3) // 4) * max(1, (self.height + 3) // 4) * bb
        return self.width * self.height * bpp


class G1T:
    def __init__(self, data=None):
        self.version = b'0600'
        self.platform = 0x0A
        self.unk = 0
        self.textures = []
        if data is not None:
            self._read(data)

    def _read(self, d):
        magic, ver, size, toff, cnt, plat, unk = struct.unpack_from('<4s4sIIIII', d, 0)
        if magic != b'GT1G':
            raise ValueError('not a G1T')
        self.version, self.platform, self.unk = ver, plat, unk
        flags = struct.unpack_from('<%dI' % cnt, d, 0x1C)
        offs = list(struct.unpack_from('<%dI' % cnt, d, toff))
        ends = offs[1:] + [len(d) - toff]
        for i, o in enumerate(offs):
            p = toff + o
            t = Tex()
            t.flags = flags[i]
            t.head = d[p:p + 8]
            t.mips, t.zbits = d[p] >> 4, d[p] & 15
            t.fmt = d[p + 1]
            t.width, t.height = 1 << (d[p + 2] & 15), 1 << (d[p + 2] >> 4)
            q = p + 8
            if d[p + 7] & 0x10:
                es = struct.unpack_from('<I', d, q)[0]
                t.ext = d[q:q + es]
                if es >= 0x14:
                    w, h = struct.unpack_from('<II', d, q + 12)
                    if w and h:
                        t.width, t.height = w, h
                q += es
            t.data = d[q:toff + ends[i]]
            self.textures.append(t)

    def write(self):
        cnt = len(self.textures)
        toff = 0x1C + 4 * cnt
        out = bytearray()
        body = bytearray()
        offs = []
        for t in self.textures:
            offs.append(4 * cnt + len(body))
            head = bytearray(t.head)
            head[0] = (t.mips << 4) | (t.zbits & 15)
            head[1] = t.fmt
            lw, lh = (t.width - 1).bit_length(), (t.height - 1).bit_length()
            head[2] = (lw & 15) | ((lh & 15) << 4)
            body += head + t.ext + t.data
        out += struct.pack('<4s4sIIIII', b'GT1G', self.version, 0, toff, cnt, self.platform, self.unk)
        out += struct.pack('<%dI' % cnt, *[t.flags for t in self.textures])
        out += struct.pack('<%dI' % cnt, *offs)
        out += body
        struct.pack_into('<I', out, 8, len(out))
        return bytes(out)


def to_dds(t):
    """DDS bytes for a texture (mip 0 only), readable by Blender's image loader."""
    name, bb, bpp, dxgi = FORMATS.get(t.fmt, (None, 0, 0, None))
    if name is None:
        raise ValueError('unknown g1t format 0x%x' % t.fmt)
    w, h = t.width, t.height
    data = t.data[:t.mip0_size()]
    if bb:
        fourcc = {'BC1': b'DXT1', 'BC2': b'DXT3', 'BC3': b'DXT5', 'BC4': b'ATI1', 'BC5': b'ATI2'}.get(name)
        if fourcc:      # legacy FourCC also for sRGB data: Blender cannot decode the DX10 sRGB BC3 header
            pf = struct.pack('<II4s5I', 32, 4, fourcc, 0, 0, 0, 0, 0)
            dx10 = b''
        else:
            pf = struct.pack('<II4s5I', 32, 4, b'DX10', 0, 0, 0, 0, 0)
            fmt = SRGB_DXGI.get(dxgi, dxgi) if t.srgb else dxgi
            dx10 = struct.pack('<5I', fmt, 3, 0, 1, 0)
        flags = 0x1007 | 0x80000
        pitch = len(data)
    else:
        if name == 'BGRA8':
            masks = (0x00FF0000, 0x0000FF00, 0x000000FF, 0xFF000000)
        else:
            masks = (0x000000FF, 0x0000FF00, 0x00FF0000, 0xFF000000)
        pf = struct.pack('<II4s5I', 32, 0x41, b'\0\0\0\0', 32, *masks)
        dx10 = b''
        flags = 0x1007 | 0x8
        pitch = w * 4
    hdr = struct.pack('<4sIIIIIII44x', b'DDS ', 124, flags, h, w, pitch, 0, 1) + pf + \
        struct.pack('<5I', 0x1000, 0, 0, 0, 0)
    return hdr + dx10 + data


def rgba8_texture(width, height, rgba_bytes, srgb=True, mips=None):
    """A G1T texture holding uncompressed RGBA8 (with a box-filtered mip chain): what the exporter writes for
    edited images, since the port and the Switch game both read it."""
    import numpy as np
    img = np.frombuffer(rgba_bytes, np.uint8).reshape(height, width, 4)
    chain = [img]
    while (mips is None or len(chain) < mips) and chain[-1].shape[0] > 1 and chain[-1].shape[1] > 1:
        a = chain[-1].astype(np.uint16)
        a = (a[0::2, 0::2] + a[1::2, 0::2] + a[0::2, 1::2] + a[1::2, 1::2] + 2) // 4
        chain.append(a.astype(np.uint8))
    t = Tex()
    t.fmt = 0x01
    t.width, t.height = width, height
    t.mips = len(chain)
    t.head = bytes([0, 0x01, 0, 0, 0, 0x10, 0x11, 0x10])
    t.ext = struct.pack('<IfI', 12, -1.0, 0x01000000 if srgb else 0)
    t.data = b''.join(c.tobytes() for c in chain)
    return t
