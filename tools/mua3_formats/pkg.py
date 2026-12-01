"""The game's simple packages: u32 count, u32 offsets[count], then the entries (each 0x10 aligned).

Used by ACTION\\MODEL\\*_mdl.bin (MDLPKG header, RIGB, joint list, then one G1M per part) and
ACTION\\MOTION\\*_mot.bin (one G2A per motion slot; offset 0 = empty slot).
"""
import struct


def read(data):
    n = struct.unpack_from('<I', data, 0)[0]
    offs = list(struct.unpack_from('<%dI' % n, data, 4))
    # an entry ends where the next non-empty entry starts
    entries = []
    for i, o in enumerate(offs):
        if o == 0:
            entries.append(None)
            continue
        end = len(data)
        for o2 in offs[i + 1:]:
            if o2:
                end = o2
                break
        entries.append(data[o:end])
    return entries


def write(entries, align=0x10, header_align=0x10):
    """entries: list of bytes or None (empty slot). Returns the package bytes."""
    n = len(entries)
    head = 4 + 4 * n
    pos = (head + header_align - 1) & ~(header_align - 1)
    offs = []
    body = bytearray()
    for e in entries:
        if not e:
            offs.append(0)
            continue
        offs.append(pos + len(body))
        body += e
        pad = (-len(body)) % align
        body += b'\0' * pad
    out = bytearray(struct.pack('<I%dI' % n, n, *offs))
    out += b'\0' * (pos - len(out))
    out += body
    return bytes(out)
