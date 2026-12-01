"""Rebuild a G1M with new geometry, keeping its skeleton, materials and shader parameters.

The caller gives one NewSubmesh per mesh: encoded vertex bytes for a layout taken from an existing submesh, 16/32-bit
triangle indices, the palette (local joint indices of the base skeleton) and the material/shader indices.
Every LOD block of the original points at the same new submeshes (the game picks a LOD; all of them show the edit).
"""
import struct

import numpy as np

from . import g1m


class NewSubmesh:
    def __init__(self, layout, stride, vbytes, vcount, indices, palette, material, shader, group, flags=0x35):
        self.layout = layout          # g1m.Layout (attrs; buffers are rewritten)
        self.stride = stride
        self.vbytes = vbytes
        self.vcount = vcount
        self.indices = indices        # numpy int array, triangle list
        self.palette = palette        # list of base-skeleton local joint indices
        self.material = material
        self.shader = shader
        self.group = group            # mesh group name (0x10009)
        self.flags = flags


def _sec(t, count, body):
    return struct.pack('<III', t, 12 + len(body), count) + body


def encode_vertices(layout, stride, n, data):
    """data: {(semantic, layer): float/int array (n, k)}. Returns bytes."""
    buf = np.zeros(n * stride, np.uint8)
    for slot, off, atype, _, sem, lyr in layout.attrs:
        dt, comps, norm = g1m.ATTR_TYPES[atype]
        v = data.get((sem, lyr))
        arr = np.zeros((n, comps), np.float64)
        if v is not None:
            v = np.asarray(v, np.float64).reshape(n, -1)
            k = min(comps, v.shape[1])
            arr[:, :k] = v[:, :k]
        if norm:
            arr = np.clip(np.round(arr * norm), -norm if dt.startswith('i') else 0, norm)
        a = arr.astype(np.dtype(dt))
        raw = a.view(np.uint8).reshape(n, -1)
        w = raw.shape[1]
        view = buf.reshape(n, stride)
        view[:, off:off + w] = raw
    return buf.tobytes()


def rebuild(model, base_skeleton, subs, root_world):
    """model: g1m.G1M (the part being replaced). base_skeleton: g1m.Skeleton the palettes index into.
    subs: [NewSubmesh]. root_world: 4x4 numpy, the base skeleton's root bind (vertices are relative to it).
    Returns the new G1M bytes."""
    joint_flag = 0x80000000
    phys_val = 0x80000000
    for pal in model.palettes:
        if pal:
            joint_flag = pal[0][2] & 0x80000000
            phys_val = pal[0][1]
            break
    # G1MM: one matrix per joint used, inverse bind relative to the root, stored row-vector style
    worlds = base_skeleton.world_matrices() if base_skeleton is not None else []
    root_inv = np.linalg.inv(root_world)
    mm_index = {}
    mats = []
    for s in subs:
        for li in s.palette:
            if li not in mm_index:
                mm_index[li] = len(mats)
                w = worlds[li] if li < len(worlds) else np.identity(4)
                mats.append(np.linalg.inv(root_inv @ w).T)
    # sections
    secs = {}
    vb_body = bytearray()
    lay_body = bytearray()
    pal_body = bytearray()
    ib_body = bytearray()
    sm_body = bytearray()
    lo = np.full(3, np.inf)
    hi = np.full(3, -np.inf)
    for i, s in enumerate(subs):
        vb_body += struct.pack('<4I', 0, s.stride, s.vcount, 0) + s.vbytes
        lay_body += struct.pack('<II', 1, i) + struct.pack('<I', len(s.layout.attrs))
        for slot, off, atype, dummy, sem, lyr in s.layout.attrs:
            lay_body += struct.pack('<HHBBBB', 0, off, atype, dummy, sem, lyr)
        pal_body += struct.pack('<I', len(s.palette))
        for li in s.palette:
            pal_body += struct.pack('<3I', mm_index[li], phys_val, li | joint_flag)
        idx = np.asarray(s.indices, np.int64)
        if s.vcount <= 0xFFFF:
            itype, raw = 0x10, idx.astype('<u2').tobytes()
        else:
            itype, raw = 0x20, idx.astype('<u4').tobytes()
        ib_body += struct.pack('<3I', len(idx), itype, 0) + raw + b'\0' * ((-len(raw)) % 4)
        sm_body += struct.pack('<14I', s.flags, i, i, 0, 3, s.shader, s.material, i, 1, 3, 0, s.vcount, 0, len(idx))
    secs[0x10004] = _sec(0x10004, len(subs), bytes(vb_body))
    secs[0x10005] = _sec(0x10005, len(subs), bytes(lay_body))
    secs[0x10006] = _sec(0x10006, len(subs), bytes(pal_body))
    secs[0x10007] = _sec(0x10007, len(subs), bytes(ib_body))
    secs[0x10008] = _sec(0x10008, len(subs), bytes(sm_body))
    # LOD / mesh groups: same structure, every block lists the new submeshes by group name
    by_group = {}
    for i, s in enumerate(subs):
        by_group.setdefault(s.group, []).append(i)
    first_names = [g.name for g in model.lods[0].groups] if model.lods else []
    lod_body = bytearray()
    for l in model.lods:
        head = list(l.head)
        head[5], head[6] = 0, len(mats)
        lod_body += struct.pack('<9I', *[h & 0xFFFFFFFF for h in head])
        for gi, g in enumerate(l.groups):
            name = first_names[gi] if gi < len(first_names) else g.name
            ids = by_group.get(name, [])
            nm = g.name.encode('ascii', 'replace')[:16].ljust(16, b'\0')
            lod_body += nm + struct.pack('<IiI', g.mtype, g.extern_id, len(ids)) + struct.pack('<%dI' % len(ids), *ids)
    secs[0x10009] = _sec(0x10009, len(model.lods), bytes(lod_body))
    # G1MG
    for s in subs:
        pos = s_positions(s)
        if pos is not None and len(pos):
            lo = np.minimum(lo, pos.min(0))
            hi = np.maximum(hi, pos.max(0))
    if not np.isfinite(lo).all():
        lo = hi = np.zeros(3)
    gbody = bytearray()
    for t, raw in model.sections:
        gbody += secs.get(t, raw)
    g1mg_ver = [c for c in model.chunks if c[0] == 'G1MG'][0][1]
    head = model.platform + struct.pack('<I', 0) + struct.pack('<6f', *lo, *hi) + struct.pack('<I', len(model.sections))
    g1mg = _chunk('G1MG', g1mg_ver, head + gbody)
    mm_ver = [c for c in model.chunks if c[0] == 'G1MM']
    mm_ver = mm_ver[0][1] if mm_ver else '0020'
    g1mm = _chunk('G1MM', mm_ver, struct.pack('<I', len(mats)) + b''.join(
        struct.pack('<16f', *m.flatten()) for m in mats))
    # G1MF counts
    out_chunks = []
    for name, ver, raw in model.chunks:
        if name == 'G1MG':
            out_chunks.append(g1mg)
        elif name == 'G1MM':
            out_chunks.append(g1mm)
        elif name == 'G1MF':
            vals = list(struct.unpack_from('<%dI' % ((len(raw) - 12) // 4), raw, 12))
            n = len(subs)
            groups = sum(len(l.groups) for l in model.lods)
            gidx = 0
            for l in model.lods:
                for gi, g in enumerate(l.groups):
                    name_ = first_names[gi] if gi < len(first_names) else g.name
                    gidx += len(by_group.get(name_, []))
            upd = {3: len(mats), 10: n, 11: n, 12: n, 13: n, 14: sum(len(s.palette) for s in subs), 15: n, 16: n,
                   17: n, 18: len(model.lods), 19: groups, 20: gidx}
            for k, v in upd.items():
                if k < len(vals):
                    vals[k] = v
            out_chunks.append(raw[:12] + struct.pack('<%dI' % len(vals), *vals))
        else:
            out_chunks.append(raw)
    body = b''.join(out_chunks)
    hdr = struct.pack('<4s4sIIII', b'_M1G', model.version[::-1].encode(), 24 + len(body), 24, model.header_unk,
                      len(out_chunks))
    return hdr + body


def _chunk(name, ver, body):
    return struct.pack('<4s4sI', name[::-1].encode(), ver[::-1].encode(), 12 + len(body)) + body


def s_positions(s):
    for slot, off, atype, _, sem, lyr in s.layout.attrs:
        if sem == g1m.SEM_POSITION and lyr == 0:
            dt, comps, norm = g1m.ATTR_TYPES[atype]
            rec = np.dtype({'names': ['v'], 'formats': [(dt, comps)], 'offsets': [off], 'itemsize': s.stride})
            return np.frombuffer(s.vbytes, rec, s.vcount)['v'][:, :3].astype(np.float64)
    return None
