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
    __slots__ = ('id', 'pos', 'rot', 'scale', 'type', 'code', 'instance', 'raw')

    def __init__(self, v):
        self.id = v[0]
        self.pos = v[1:4]
        self.rot = v[4:8]           # x, y, z, w
        self.scale = v[8:11]
        self.type = v[14]
        self.code = v[16]
        self.instance = v[21]
        self.raw = v


def placements(pld):
    """Section 0 of an area's STPL: the area's model instances (96-byte records)."""
    if pld[:4] != b'STPL':
        return []
    off, cnt = struct.unpack_from('<II', pld, 0x10)
    return [Placement(struct.unpack_from('<I3f4f3f12I', pld, off + 96 * i)) for i in range(cnt)]


def _perm_segment(vals, nseg):
    """Split vals into exactly nseg runs, each a permutation of 0..len-1 (None when impossible)."""
    n = len(vals)
    valid = [[] for _ in range(n)]
    for i in range(n):
        seen = set()
        mx = -1
        for j in range(i, n):
            v = vals[j]
            if v in seen or v >= n:
                break
            seen.add(v)
            mx = max(mx, v)
            if mx == j - i:
                valid[i].append(j + 1)
    memo = {}

    def can(i, k):
        if i == n:
            return k == 0
        if k == 0:
            return False
        key = i * (nseg + 1) + k
        r = memo.get(key)
        if r is None:
            r = any(can(j, k - 1) for j in valid[i])
            memo[key] = r
        return r
    import sys
    sys.setrecursionlimit(max(sys.getrecursionlimit(), 4 * n + 100))
    if not can(0, nseg):
        return None
    out = []
    i, k = 0, nseg
    while i < n:
        for j in reversed(valid[i]):
            if can(j, k - 1):
                out.append(j - i)
                i, k = j, k - 1
                break
    return out


def assign_models(recs, lib_count):
    """Map an area's placement records onto its model library.

    The records list the library's models in order, each model's instances as one run whose instance numbers
    are distinct. Returns ([(record, model index)], exact) where exact says the split was unambiguous
    (every run a full permutation, one run per model)."""
    recs = [r for r in recs if r.type in (0, 2)]
    if not recs or not lib_count:
        return [], True
    vals = [r.instance for r in recs]
    runs = _perm_segment(vals, lib_count) if len(recs) < 3000 else None
    exact = runs is not None
    if runs is None:
        runs = []
        seen = set()
        prev = None
        for r in recs:
            if r.instance in seen or r.type != prev or not runs:
                runs.append(0)
                seen = set()
            runs[-1] += 1
            seen.add(r.instance)
            prev = r.type
        exact = len(runs) == lib_count and lib_count <= 3
    out = []
    i = 0
    for m, n in enumerate(runs):
        mi = min(m, lib_count - 1)
        for r in recs[i:i + n]:
            out.append((r, mi))
        i += n
    return out, exact
