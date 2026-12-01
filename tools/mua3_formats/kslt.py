"""UI layouts with their textures: UI\\screenlayout\\<layout>\\*.kslt ("TLSK3100", MUA3 Switch 4.0.1).

Layout (little-endian):
  0x00 "TLSK3100", u32 texture count, u32 ?, u32 params size, u32 ?, u32 texture count again, zeros to 0x40
  0x40 params (layout data, `params size` bytes)
  then count entries of 0x14 bytes (u32 texture offset from the file start, 16 more bytes), then the texture
  names (0-terminated, in entry order), then the textures, packed back to back.
  texture: 0x48-byte header, then its pixels:
    +0x00 u32 format: 3 = BC3 (DXT5), 0 = RGBA8 (a few 0 textures hold 16-byte blocks, kept as they are)
    +0x04 u16 width, u16 height
    +0x08 5 x u32 (0 then flags, usually 1 1 1 1)
    +0x1c u32 pixel bytes, +0x20 u32 row pitch (BC3: 16 bytes per 4x4 block across)
  Pixels are linear, rows of 4x4 blocks for BC3 (not Tegra block-linear swizzled), mip 0 only.
Replacing a texture's pixels with the same byte count keeps every offset (what the Mod Maker does).
"""
import struct

HEAD = 0x48
FMT_BC3 = 3
FMT_RGBA8 = 0


class Texture:
    __slots__ = ('name', 'offset', 'fmt', 'width', 'height', 'size', 'pitch')

    @property
    def kind(self):
        if self.fmt == FMT_BC3 and self.size == ((self.width + 3) // 4) * ((self.height + 3) // 4) * 16:
            return 'BC3'
        if self.fmt == FMT_RGBA8 and self.size == self.width * self.height * 4:
            return 'RGBA8'
        return None  # unknown: shown, not editable

    @property
    def pixels_at(self):
        return self.offset + HEAD


class Kslt:
    def __init__(self, data):
        if data[:8] != b'TLSK3100':
            raise ValueError('not a KSLT file')
        self.data = bytearray(data)
        n, params = struct.unpack_from('<I', data, 8)[0], struct.unpack_from('<I', data, 0x10)[0]
        table = 0x40 + params
        p = table + 0x14 * n
        self.textures = []
        for i in range(n):
            e = data.index(b'\0', p)
            t = Texture()
            t.name = data[p:e].decode('ascii', 'replace')
            p = e + 1
            t.offset = struct.unpack_from('<I', data, table + 0x14 * i)[0]
            t.fmt = struct.unpack_from('<I', data, t.offset)[0]
            t.width, t.height = struct.unpack_from('<HH', data, t.offset + 4)
            t.size, t.pitch = struct.unpack_from('<II', data, t.offset + 0x1c)
            if t.offset + HEAD + t.size > len(data):
                raise ValueError('texture %s runs past the end of the file' % t.name)
            self.textures.append(t)

    def find(self, name):
        for t in self.textures:
            if t.name == name:
                return t
        return None

    def pixels(self, t):
        return bytes(self.data[t.pixels_at:t.pixels_at + t.size])

    def replace(self, t, pixels):
        if len(pixels) != t.size:
            raise ValueError('%s needs %d bytes of pixels, got %d' % (t.name, t.size, len(pixels)))
        self.data[t.pixels_at:t.pixels_at + t.size] = pixels

    def write(self):
        return bytes(self.data)
