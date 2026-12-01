"""Koei Tecmo ".ZL_" zlib container.

Layout (little-endian): u32 decompressed size, then chunks of [u32 compressed size, zlib stream] until the
decompressed size is reached, then a u32 0 terminator. Each chunk inflates to 0x8000 bytes (the last one less).
"""
import struct
import zlib

CHUNK = 0x8000


def is_zl(data):
    if len(data) < 10:
        return False
    return data[8] == 0x78  # zlib header of the first chunk


def decompress(data):
    total = struct.unpack_from('<I', data, 0)[0]
    out = bytearray()
    off = 4
    while len(out) < total:
        n = struct.unpack_from('<I', data, off)[0]
        off += 4
        if n == 0:
            break
        out += zlib.decompress(data[off:off + n])
        off += n
    return bytes(out)


def compress(data, level=9):
    out = bytearray(struct.pack('<I', len(data)))
    for i in range(0, len(data), CHUNK):
        c = zlib.compress(data[i:i + CHUNK], level)
        out += struct.pack('<I', len(c))
        out += c
    out += b'\0\0\0\0'
    return bytes(out)


def read_file(path):
    """Read a game file, inflating it when the name ends in .ZL_."""
    with open(path, 'rb') as f:
        data = f.read()
    if str(path).upper().endswith('.ZL_'):
        return decompress(data)
    return data
