"""UI text tables (UI\\string\\mes_*_<lang>.bin).

u32 group count, u32 group offsets; each group: u32 string count, u32 string offsets (relative to the group),
UTF-16LE strings ending in a 0 code unit.
"""
import struct


def read(data):
    n = struct.unpack_from('<I', data, 0)[0]
    offs = struct.unpack_from('<%dI' % n, data, 4)
    groups = []
    for o in offs:
        if not o:
            groups.append([])
            continue
        c = struct.unpack_from('<I', data, o)[0]
        so = struct.unpack_from('<%dI' % c, data, o + 4)
        strs = []
        for s in so:
            p = e = o + s
            while e + 1 < len(data) and data[e:e + 2] != b'\0\0':
                e += 2
            strs.append(data[p:e].decode('utf-16le', 'replace'))
        groups.append(strs)
    return groups
