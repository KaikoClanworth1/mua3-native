"""G1M models (Koei Tecmo G1 family), as MUA3 (Switch) stores them: container version 0037, G1MF 0029,
G1MS 0032, G1MM 0020, G1MG 0044, little-endian.

Reading keeps every chunk's raw bytes so the writer (g1m_write.py) can rebuild a file that only changes what the
modder changed.
"""
import struct

import numpy as np

# G1MG vertex attribute data types: (numpy dtype, component count, normalise divisor or None)
ATTR_TYPES = {
    0x00: ('<f4', 1, None),
    0x01: ('<f4', 2, None),
    0x02: ('<f4', 3, None),
    0x03: ('<f4', 4, None),
    0x05: ('u1', 4, None),
    0x07: ('<u2', 4, None),
    0x09: ('<u4', 4, None),
    0x0A: ('<f2', 2, None),
    0x0B: ('<f2', 4, None),
    0x0D: ('u1', 4, 255.0),
    0x0F: ('i1', 4, 127.0),
}

SEM_POSITION, SEM_WEIGHT, SEM_JOINT, SEM_NORMAL, SEM_PSIZE, SEM_UV, SEM_TANGENT, SEM_BINORMAL = range(8)
SEM_COLOR = 0x0A

# material texture kinds (G1MG 0x10002 texture entry "kind")
TEX_DIFFUSE, TEX_NORMAL, TEX_SPECULAR = 1, 2, 3


class Joint:
    __slots__ = ('scale', 'parent', 'rot', 'pos', 'gid')

    def __init__(self, scale, parent, rot, pos, gid=-1):
        self.scale, self.parent, self.rot, self.pos, self.gid = scale, parent, rot, pos, gid


class Skeleton:
    def __init__(self):
        self.joints = []          # local joint records
        self.index = []           # global id -> local index (0xFFFF none)
        self.layer = 0
        self.external = False     # model skeleton that points at the base skeleton (parent flag 0x80000000)

    def local_of(self, gid):
        if 0 <= gid < len(self.index) and self.index[gid] != 0xFFFF:
            return self.index[gid]
        return -1

    def world_matrices(self):
        """4x4 world bind matrices (column vectors, numpy) for every local joint."""
        mats = [None] * len(self.joints)

        def get(i):
            if mats[i] is not None:
                return mats[i]
            j = self.joints[i]
            m = trs_matrix(j.pos, j.rot, j.scale)
            if j.parent >= 0 and not (j.parent & 0x80000000):
                m = get(j.parent) @ m
            mats[i] = m
            return m
        for i in range(len(self.joints)):
            get(i)
        return mats


def quat_matrix(q):
    x, y, z, w = q
    return np.array([
        [1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
        [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
        [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)]])


def trs_matrix(t, q, s):
    m = np.identity(4)
    m[:3, :3] = quat_matrix(q) * np.array(s)[None, :]
    m[:3, 3] = t[:3]
    return m


class Texture:
    __slots__ = ('index', 'layer', 'kind', 'subkind', 'tile_u', 'tile_v')

    def __init__(self, *a):
        self.index, self.layer, self.kind, self.subkind, self.tile_u, self.tile_v = a


class Material:
    def __init__(self):
        self.unk0 = 0
        self.textures = []
        self.unk1 = 1
        self.unk2 = 1


class Submesh:
    FIELDS = ('flags', 'vbuf', 'palette', 'unk3', 'unk4', 'shader', 'material', 'ibuf', 'unk8', 'prim',
              'vstart', 'vcount', 'istart', 'icount')

    def __init__(self, vals):
        for k, v in zip(self.FIELDS, vals):
            setattr(self, k, v)

    def values(self):
        return [getattr(self, k) for k in self.FIELDS]


class VertexBuffer:
    def __init__(self, unk0, stride, count, unk1, data):
        self.unk0, self.stride, self.count, self.unk1, self.data = unk0, stride, count, unk1, data


class Layout:
    def __init__(self, buffers, attrs):
        self.buffers = buffers    # vertex buffer indices
        self.attrs = attrs        # list of (buffer slot, offset, type, dummy, semantic, layer)


class IndexBuffer:
    def __init__(self, count, itype, unk, data):
        self.count, self.itype, self.unk, self.data = count, itype, unk, data

    def indices(self):
        dt = {0x08: 'u1', 0x10: '<u2', 0x20: '<u4'}[self.itype]
        return np.frombuffer(self.data, dt, self.count)


class MeshGroup:
    """One 0x10009 mesh record: a named group of submeshes inside a LOD block."""

    def __init__(self, name, mtype, extern_id, indices, raw_head):
        self.name, self.mtype, self.extern_id, self.indices, self.raw_head = name, mtype, extern_id, indices, raw_head


class LOD:
    def __init__(self, head, groups):
        self.head = head          # (lod level, unk, group count fields) raw u32s
        self.groups = groups


class G1M:
    def __init__(self, data):
        self.raw = data
        magic, ver, size, hsize, unk, nchunks = struct.unpack_from('<4s4sIIII', data, 0)
        if magic != b'_M1G':
            raise ValueError('not a G1M')
        self.version = ver[::-1].decode()
        self.header_unk = unk
        self.chunks = []          # (name, version, raw bytes incl. header)
        p = hsize
        for _ in range(nchunks):
            m, v, sz = struct.unpack_from('<4s4sI', data, p)
            self.chunks.append((m[::-1].decode(), v[::-1].decode(), data[p:p + sz]))
            p += sz
        self.skeleton = None
        self.matrices = []
        self.materials = []
        self.shader_params = []
        self.vbufs, self.layouts, self.palettes, self.ibufs, self.submeshes, self.lods = [], [], [], [], [], []
        self.bbox = None
        for name, ver_, raw in self.chunks:
            if name == 'G1MS' and self.skeleton is None:
                self.skeleton = self._skeleton(raw)
            elif name == 'G1MM':
                n = struct.unpack_from('<I', raw, 12)[0]
                self.matrices = [np.array(struct.unpack_from('<16f', raw, 16 + 64 * i)).reshape(4, 4) for i in range(n)]
            elif name == 'G1MG':
                self._geometry(raw)

    # ---- skeleton -----------------------------------------------------------------------------------------------
    @staticmethod
    def _skeleton(raw):
        s = Skeleton()
        joff, cond, jc, jic, layer, _ = struct.unpack_from('<IIHHHH', raw, 12)
        s.layer = layer
        s.index = list(struct.unpack_from('<%dH' % jic, raw, 28))
        for i in range(jc):
            r = struct.unpack_from('<3fI4f4f', raw, joff + 48 * i)
            par = r[3]
            if par == 0xFFFFFFFF:
                par = -1
            elif par & 0x80000000:
                s.external = True
            s.joints.append(Joint(r[0:3], par, r[4:8], r[8:12]))
        for gid, li in enumerate(s.index):
            if li != 0xFFFF and li < jc:
                s.joints[li].gid = gid
        return s

    # ---- geometry -----------------------------------------------------------------------------------------------
    def _geometry(self, raw):
        self.platform = raw[12:16]
        self.bbox = struct.unpack_from('<6f', raw, 20)
        nsec = struct.unpack_from('<I', raw, 44)[0]
        q = 48
        self.sections = []
        for _ in range(nsec):
            t, sz = struct.unpack_from('<II', raw, q)
            sec = raw[q:q + sz]
            self.sections.append((t, sec))
            fn = getattr(self, '_sec_%x' % t, None)
            if fn:
                fn(sec)
            q += sz

    def _sec_10002(self, s):
        n = struct.unpack_from('<I', s, 8)[0]
        p = 12
        for _ in range(n):
            m = Material()
            m.unk0, tc, m.unk1, m.unk2 = struct.unpack_from('<IIii', s, p)
            p += 16
            for _ in range(tc):
                m.textures.append(Texture(*struct.unpack_from('<6H', s, p)))
                p += 12
            self.materials.append(m)

    def _sec_10003(self, s):
        # shader parameter blocks: count, then per block: u32 param count, params of
        # (u32 size, u32 name len, u32 unk, u16 type, u16 count, name, values)
        n = struct.unpack_from('<I', s, 8)[0]
        p = 12
        for _ in range(n):
            pc = struct.unpack_from('<I', s, p)[0]
            p += 4
            params = {}
            for _ in range(pc):
                size, nlen, unk, ptype, pcount = struct.unpack_from('<IIIHH', s, p)
                name = s[p + 16:p + 16 + nlen].split(b'\0')[0].decode('ascii', 'replace')
                vals = s[p + 16 + nlen:p + size]
                if ptype == 1:
                    params[name] = struct.unpack_from('<%df' % pcount, vals)
                elif ptype == 5:
                    params[name] = struct.unpack_from('<%di' % pcount, vals)
                else:
                    params[name] = (ptype, bytes(vals))
                p += size
            self.shader_params.append(params)

    def _sec_10004(self, s):
        n = struct.unpack_from('<I', s, 8)[0]
        p = 12
        for _ in range(n):
            unk0, stride, count, unk1 = struct.unpack_from('<4I', s, p)
            p += 16
            self.vbufs.append(VertexBuffer(unk0, stride, count, unk1, s[p:p + stride * count]))
            p += stride * count

    def _sec_10005(self, s):
        n = struct.unpack_from('<I', s, 8)[0]
        p = 12
        for _ in range(n):
            bc = struct.unpack_from('<I', s, p)[0]
            bufs = list(struct.unpack_from('<%dI' % bc, s, p + 4))
            p += 4 + 4 * bc
            ac = struct.unpack_from('<I', s, p)[0]
            p += 4
            attrs = [struct.unpack_from('<HHBBBB', s, p + 8 * i) for i in range(ac)]
            p += 8 * ac
            self.layouts.append(Layout(bufs, attrs))

    def _sec_10006(self, s):
        n = struct.unpack_from('<I', s, 8)[0]
        p = 12
        for _ in range(n):
            c = struct.unpack_from('<I', s, p)[0]
            p += 4
            self.palettes.append([struct.unpack_from('<3I', s, p + 12 * i) for i in range(c)])
            p += 12 * c

    def _sec_10007(self, s):
        n = struct.unpack_from('<I', s, 8)[0]
        p = 12
        for _ in range(n):
            count, itype, unk = struct.unpack_from('<3I', s, p)
            p += 12
            sz = count * (itype // 8)
            self.ibufs.append(IndexBuffer(count, itype, unk, s[p:p + sz]))
            p += (sz + 3) & ~3

    def _sec_10008(self, s):
        n = struct.unpack_from('<I', s, 8)[0]
        for i in range(n):
            self.submeshes.append(Submesh(struct.unpack_from('<14I', s, 12 + 56 * i)))

    def _sec_10009(self, s):
        n = struct.unpack_from('<I', s, 8)[0]
        p = 12
        for _ in range(n):
            # lod, group, group entry, count1, count2, range start, range length, unk, unk
            head = struct.unpack_from('<9I', s, p)
            c1, c2 = head[3], head[4]
            p += 36
            groups = []
            for _ in range(c1 + c2):
                name = s[p:p + 16].split(b'\0')[0].decode('ascii', 'replace')
                mtype, ext, ic = struct.unpack_from('<IiI', s, p + 16)
                idx = list(struct.unpack_from('<%dI' % ic, s, p + 28))
                groups.append(MeshGroup(name, mtype, ext, idx, None))
                p += 28 + 4 * ic
            self.lods.append(LOD(head, groups))

    # ---- vertex decode ------------------------------------------------------------------------------------------
    def attribute(self, layout_index, semantic, layer=0, start=0, count=None):
        """Decode one vertex attribute for a vertex range. Returns float array (count, comps) or None."""
        lay = self.layouts[layout_index]
        for slot, off, atype, _, sem, lyr in lay.attrs:
            if sem != semantic or lyr != layer:
                continue
            vb = self.vbufs[lay.buffers[slot]]
            if count is None:
                count = vb.count - start
            dt, comps, norm = ATTR_TYPES[atype]
            rec = np.dtype({'names': ['v'], 'formats': [(dt, comps)], 'offsets': [off], 'itemsize': vb.stride})
            arr = np.frombuffer(vb.data, rec, count, start * vb.stride)['v']
            if norm or dt.endswith('f2') or dt.endswith('f4'):
                arr = arr.astype(np.float32)
                if norm:
                    arr = arr / norm
            return arr
        return None

    def attr_type(self, layout_index, semantic, layer=0):
        for slot, off, atype, _, sem, lyr in self.layouts[layout_index].attrs:
            if sem == semantic and lyr == layer:
                return atype
        return None
