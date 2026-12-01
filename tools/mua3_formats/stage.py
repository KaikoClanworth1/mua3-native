"""Stage containers: RESPK resource packs (MDLRESPK .pg1m, COLRESPK .pg1co, LMPK, SCEN ...), G1M_PACK entries and
STPL placement files (.pld).

RESPK: 8-byte magic, u32 0x0101, u32 header size 0x30, u32 file size, u32 entry count, u32 count2, u32 0,
u32 offsets table, u32 sizes table, u32 name table (0 = none), u32 0. Name table: u32 bucket count, u32 names size,
buckets of (u32 name offset, u32 entry index) (0xFFFFFFFF = empty), then the NUL-terminated names.
"""
import struct


def respk(d):
    """[bytes or None] entries of a resource pack."""
    n = struct.unpack_from('<I', d, 0x14)[0]
    t1, t2, t3, _ = struct.unpack_from('<4I', d, 0x20)
    offs = struct.unpack_from('<%dI' % n, d, t1)
    sizes = struct.unpack_from('<%dI' % n, d, t2)
    return [d[o:o + s] if s else None for o, s in zip(offs, sizes)]


def respk_names(d):
    """{entry index: name}"""
    t3 = struct.unpack_from('<I', d, 0x28)[0]
    if not t3:
        return {}
    nb, size = struct.unpack_from('<II', d, t3)
    base = t3 + 8 + 8 * nb
    out = {}
    for b in range(nb):
        o, idx = struct.unpack_from('<II', d, t3 + 8 + 8 * b)
        if o == 0xFFFFFFFF:
            continue
        e = d.find(b'\0', base + o)
        out[idx] = d[base + o:e].decode('ascii', 'replace')
    return out


def pack_g1m(entry):
    """The G1M inside a G1M_PACK entry (or None), and whether it holds destruction data (DEST_DAT)."""
    sub = respk(entry)
    g = None
    dest = False
    for s in sub:
        if not s:
            continue
        if s[:4] == b'_M1G' and g is None:
            g = s
        elif s[:8] == b'HEAD_DAT':
            for h in respk(s):
                if h and h[:8] == b'DEST_DAT':
                    dest = True
    return g, dest


class Placement:
    __slots__ = ('id', 'name', 'pos', 'rot', 'scale', 'type', 'code', 'instance', 'raw')

    def __init__(self, v, name=''):
        self.id = v[0]
        self.name = name
        self.pos = v[1:4]
        self.rot = v[4:8]           # x, y, z, w
        self.scale = v[8:11]
        self.type = v[14]
        self.code = v[16]
        self.instance = v[21]
        self.raw = v


def placements(pld):
    """Section 0 of an area's STPL: the area's model instances (96-byte records). The first u32 of a record is
    the offset from the record to its model's name (a NUL-terminated string in the file): the name the area's
    MDLRESPK library knows the model by (the game looks it up in the pack's name table)."""
    if pld[:4] != b'STPL':
        return []
    off, cnt = struct.unpack_from('<II', pld, 0x10)
    out = []
    for i in range(cnt):
        ra = off + 96 * i
        v = struct.unpack_from('<I3f4f3f12I', pld, ra)
        p = ra + v[0]
        e = pld.find(b'\0', p) if 0 < v[0] and p < len(pld) else -1
        out.append(Placement(v, pld[p:e].decode('ascii', 'replace') if e > p else ''))
    return out


def assign_models(recs, names):
    """[(record, model index)] for the records whose model name is in the library ({index: name})."""
    by_name = {n: i for i, n in names.items()}
    return [(r, by_name[r.name]) for r in recs if r.name in by_name]


def zone_of(rec):
    """The zone (room) a placement belongs to: the game shows or hides a stage area's zones depending on where the
    player is. High byte of the record's field 18; 0 = shared by several zones."""
    return rec.raw[18] >> 24
