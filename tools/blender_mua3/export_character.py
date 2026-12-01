"""Export an imported (and edited) character as mod files: ACTION\\MODEL\\<id>_mdl.bin.ZL_ (and edited textures as
ACTION\\TEXTURE\\<id>_000.g1t.ZL_) under mods\\<Mod>\\romfs\\."""
import os
import re

import bpy
import numpy as np

from . import catalog, prefs
from .formats import g1m, g1m_write, g1t, pkg, zl
from .import_character import SCALE, trs_root

MAX_PALETTE = 85            # vertex joint indices are palette index * 3 in a byte


class ExportError(Exception):
    pass


def _rig_meshes(rig):
    return [o for o in bpy.data.objects if o.type == 'MESH' and o.parent == rig]


def _bone_local_index(sk):
    """bone name -> base skeleton local index"""
    out = {}
    for li, j in enumerate(sk.joints):
        gid = j.gid if j.gid >= 0 else li
        out['bone_%03d' % gid] = li
    return out


def _mesh_data(obj, rig, root_inv, bone_li, uv_layers_wanted, eval_mesh=True):
    """Triangulated, split-by-corner vertex data of obj in game space (relative to the root joint)."""
    # evaluate without the armature deform (rest shape, other modifiers applied)
    arm_mods = [m for m in obj.modifiers if m.type == 'ARMATURE' and m.show_viewport]
    for m in arm_mods:
        m.show_viewport = False
    try:
        dg = bpy.context.evaluated_depsgraph_get()
        ob_eval = obj.evaluated_get(dg) if eval_mesh else obj
        me = ob_eval.to_mesh()
        me.calc_loop_triangles()
        has_uv = len(me.uv_layers) > 0
        if has_uv:
            try:
                me.calc_tangents(uvmap=me.uv_layers[0].name)
            except RuntimeError:
                has_uv = False
        nl = len(me.loops)
        nv = len(me.vertices)
        co = np.empty(nv * 3, np.float32)
        me.vertices.foreach_get('co', co)
        co = co.reshape(nv, 3).astype(np.float64)
        lv = np.empty(nl, np.int32)
        me.loops.foreach_get('vertex_index', lv)
        lnorm = np.empty(nl * 3, np.float32)
        try:
            me.corner_normals.foreach_get('vector', lnorm)
        except AttributeError:
            me.loops.foreach_get('normal', lnorm)
        lnorm = lnorm.reshape(nl, 3)
        ltan = np.zeros((nl, 4), np.float32)
        if has_uv:
            t = np.empty(nl * 3, np.float32)
            me.loops.foreach_get('tangent', t)
            sgn = np.empty(nl, np.float32)
            me.loops.foreach_get('bitangent_sign', sgn)
            ltan[:, :3] = t.reshape(nl, 3)
            ltan[:, 3] = sgn
        uvs = []
        for k in range(uv_layers_wanted):
            if k < len(me.uv_layers):
                a = np.empty(nl * 2, np.float32)
                me.uv_layers[k].data.foreach_get('uv', a)
                a = a.reshape(nl, 2)
                a[:, 1] = 1.0 - a[:, 1]
                uvs.append(a)
            else:
                uvs.append(np.zeros((nl, 2), np.float32))
        col = None
        if len(me.color_attributes):
            ca = me.color_attributes.active_color or me.color_attributes[0]
            c = np.empty(len(ca.data) * 4, np.float32)
            ca.data.foreach_get('color', c)
            c = c.reshape(-1, 4)
            col = c if ca.domain == 'CORNER' else c[lv]
        tris = np.empty(len(me.loop_triangles) * 3, np.int32)
        me.loop_triangles.foreach_get('loops', tris)
        # weights per original vertex (top 4)
        groups = {g.index: g.name for g in obj.vertex_groups}
        W = np.zeros((nv, 4), np.float64)
        J = np.zeros((nv, 4), np.int64)
        unknown = set()
        for v in me.vertices:
            ws = []
            for g in v.groups:
                nm = groups.get(g.group)
                if nm is None or g.weight <= 0:
                    continue
                li = bone_li.get(nm)
                if li is None:
                    unknown.add(nm)
                    continue
                ws.append((g.weight, li))
            ws.sort(reverse=True)
            ws = ws[:4]
            tot = sum(w for w, _ in ws)
            for k, (w, li) in enumerate(ws):
                W[v.index, k] = w / tot
                J[v.index, k] = li
            if not ws:
                W[v.index, 0] = 1.0
                J[v.index, 0] = bone_li.get('bone_000', 0)
        obj_eval_mat = np.array(obj.matrix_world) if eval_mesh else np.identity(4)
        ob_eval.to_mesh_clear()
    finally:
        for m in arm_mods:
            m.show_viewport = True
    # object -> rig space
    rel = np.linalg.inv(np.array(rig.matrix_world)) @ np.array(obj.matrix_world)
    co = co @ rel[:3, :3].T + rel[:3, 3]
    nrot = np.linalg.inv(rel[:3, :3]).T
    lnorm = lnorm @ nrot.T
    ltan[:, :3] = ltan[:, :3] @ rel[:3, :3].T
    # Blender -> game: g = (x, z, -y) / SCALE, then relative to the root joint
    def to_game_p(p):
        g = np.stack([p[:, 0], p[:, 2], -p[:, 1]], 1) / SCALE
        return g @ root_inv[:3, :3].T + root_inv[:3, 3]

    def to_game_d(d):
        g = np.stack([d[:, 0], d[:, 2], -d[:, 1]], 1)
        g = g @ root_inv[:3, :3].T
        n = np.linalg.norm(g, axis=1, keepdims=True)
        return g / np.maximum(n, 1e-12)
    # split corners into unique vertices
    keyparts = [lv[:, None].astype(np.float64), np.round(lnorm, 4)]
    for a in uvs:
        keyparts.append(np.round(a, 5))
    if col is not None:
        keyparts.append(np.round(col, 3))
    keys = np.concatenate(keyparts, 1)
    uniq, first, inverse = np.unique(keys, axis=0, return_index=True, return_inverse=True)
    inverse = inverse.reshape(-1)
    corners = first
    vtx = lv[corners]
    out = {
        'pos': to_game_p(co[vtx]),
        'normal': to_game_d(lnorm[corners].astype(np.float64)),
        'tangent': np.concatenate([to_game_d(ltan[corners, :3].astype(np.float64)), ltan[corners, 3:4]], 1),
        'uvs': [a[corners] for a in uvs],
        'color': col[corners] if col is not None else None,
        'weights': W[vtx],
        'joints': J[vtx],
        'tris': inverse[tris],
        'unknown_bones': unknown,
    }
    return out


def _split_by_palette(md):
    """Split a mesh whose triangles use more than MAX_PALETTE bones. Returns [(md, palette)]."""
    tris = md['tris'].reshape(-1, 3)
    used = [set(md['joints'][v][md['weights'][v] > 0]) for v in range(len(md['pos']))]
    parts = []
    cur_t, cur_b = [], set()
    for t in tris:
        b = used[t[0]] | used[t[1]] | used[t[2]]
        if len(cur_b | b) > MAX_PALETTE and cur_t:
            parts.append((cur_t, cur_b))
            cur_t, cur_b = [], set()
        cur_t.append(t)
        cur_b |= b
    if cur_t:
        parts.append((cur_t, cur_b))
    out = []
    for ts, bs in parts:
        ts = np.array(ts)
        verts, inv = np.unique(ts.reshape(-1), return_inverse=True)
        sub = {k: (v[verts] if isinstance(v, np.ndarray) else v) for k, v in md.items()
               if k not in ('tris', 'uvs', 'unknown_bones')}
        sub['uvs'] = [a[verts] for a in md['uvs']]
        sub['color'] = md['color'][verts] if md['color'] is not None else None
        sub['tris'] = inv
        sub['unknown_bones'] = md['unknown_bones']
        out.append((sub, sorted(int(b) for b in bs)))
    return out


def _encode(md, layout, stride, palette):
    n = len(md['pos'])
    pidx = {li: k for k, li in enumerate(palette)}
    jl = np.vectorize(lambda li: pidx.get(int(li), 0))(md['joints']) * 3
    data = {
        (g1m.SEM_POSITION, 0): np.concatenate([md['pos'], np.ones((n, 1))], 1),
        (g1m.SEM_NORMAL, 0): np.concatenate([md['normal'], np.zeros((n, 1))], 1),
        (g1m.SEM_TANGENT, 0): md['tangent'],
        (g1m.SEM_WEIGHT, 0): md['weights'],
        (g1m.SEM_JOINT, 0): jl,
        (g1m.SEM_COLOR, 0): md['color'] if md['color'] is not None else np.ones((n, 4)),
    }
    # binormal = normal x tangent * sign
    bn = np.cross(md['normal'], md['tangent'][:, :3]) * md['tangent'][:, 3:4]
    data[(g1m.SEM_BINORMAL, 0)] = np.concatenate([bn, np.zeros((n, 1))], 1)
    for k, a in enumerate(md['uvs']):
        data[(g1m.SEM_UV, k)] = a
    # rigid layouts (no weight attribute) use palette entry 0: keep the mesh on its first bone
    return g1m_write.encode_vertices(layout, stride, n, data)


def _template(model, sm_index):
    sm = model.submeshes[sm_index]
    lay = model.layouts[sm.vbuf]
    stride = model.vbufs[lay.buffers[0]].stride
    # this writer keeps one vertex buffer per layout; layouts spanning several buffers are flattened
    if len(lay.buffers) != 1:
        raise ExportError('submesh %d uses a multi-buffer vertex layout (not supported yet)' % sm_index)
    return sm, lay, stride


def build_package(context, rig, base_data):
    """Rebuild the model package bytes from the rig's meshes. Returns (bytes, warnings)."""
    warnings = []
    ents = pkg.read(base_data)
    g1ms = {i: g1m.G1M(e) for i, e in enumerate(ents) if e and e[:4] == b'_M1G'}
    base_i = rig.get('mua3_base_entry', -1)
    if base_i not in g1ms:
        base_i = next((i for i, m in g1ms.items() if not m.submeshes), None)
    if base_i is None:
        raise ExportError('no base skeleton in the model file')
    base = g1ms[base_i]
    sk = base.skeleton
    root = trs_root(sk)
    root_inv = np.linalg.inv(root)
    bone_li = _bone_local_index(sk)
    parts = [i for i, m in g1ms.items() if m.submeshes]
    main = parts[0] if parts else None
    meshes = _rig_meshes(rig)
    if not meshes:
        raise ExportError('the rig has no meshes')
    by_part = {}
    for o in meshes:
        by_part.setdefault(o.get('mua3_part', main), []).append(o)
    new_ents = list(ents)
    for pi, objs in sorted(by_part.items()):
        if pi not in g1ms:
            warnings.append('%s: part %s is not in the model file, skipped' % (objs[0].name, pi))
            continue
        model = g1ms[pi]
        # material -> template submesh (layout, shader)
        tmpl_of_mat = {}
        for si, sm in enumerate(model.submeshes):
            tmpl_of_mat.setdefault(sm.material, si)
        uv_count = max((sum(1 for a in l.attrs if a[4] == g1m.SEM_UV) for l in model.layouts), default=1)
        subs = []
        for o in sorted(objs, key=lambda x: (x.get('mua3_submesh', 9999), x.name)):
            if not o.data.polygons:
                continue
            mat = o.active_material
            mi = None
            if mat is not None and mat.get('mua3_index') is not None and mat.get('mua3_part', pi) == pi:
                mi = int(mat['mua3_index'])
            if mi is None and o.get('mua3_material') is not None:
                mi = int(o['mua3_material'])
            if mi is None or mi not in tmpl_of_mat:
                mi = model.submeshes[0].material
                warnings.append('%s: no imported material of this part, using material %d' % (o.name, mi))
            si = o.get('mua3_submesh')
            if si is None or si >= len(model.submeshes) or model.submeshes[si].material != mi:
                si = tmpl_of_mat[mi]
            sm, lay, stride = _template(model, si)
            group = o.get('mua3_group') or (model.lods[0].groups[0].name if model.lods else '')
            md = _mesh_data(o, rig, root_inv, bone_li, uv_count)
            if md['unknown_bones']:
                warnings.append('%s: weights to unknown bones ignored: %s' % (o.name, ', '.join(sorted(md['unknown_bones']))[:80]))
            has_skin = any(a[4] == g1m.SEM_JOINT for a in lay.attrs)
            if not has_skin:
                # rigid layout: one bone, the one most of the mesh follows
                vals, cnt = np.unique(md['joints'][:, 0], return_counts=True)
                pieces = [(md, [int(vals[np.argmax(cnt)])])]
            else:
                pieces = _split_by_palette(md)
            for piece, palette in pieces:
                vb = _encode(piece, lay, stride, palette)
                subs.append(g1m_write.NewSubmesh(lay, stride, vb, len(piece['pos']), piece['tris'], palette, mi,
                                                 sm.shader, group, sm.flags))
        if not subs:
            continue
        new_ents[pi] = g1m_write.rebuild(model, sk, subs, root)
    return pkg.write(new_ents), warnings


# ---------------------------------------------------------------------------------------------------------------
# textures

def _edited_images(rig):
    imgs = {}
    for o in _rig_meshes(rig):
        for slot in o.material_slots:
            m = slot.material
            if not m or not m.use_nodes:
                continue
            for n in m.node_tree.nodes:
                img = getattr(n, 'image', None)
                if img is None or img.get('mua3_bank') is None:
                    continue
                src = bpy.path.abspath(img.filepath)
                edited = img.is_dirty or img.get('mua3_edited') or not src.lower().endswith('.dds') \
                    or img.packed_file is not None
                if edited:
                    imgs[(img['mua3_bank'], int(img['mua3_index']))] = img
    return imgs


def _image_rgba8(img, w, h):
    if img.size[0] != w or img.size[1] != h:
        img = img.copy()
        img.scale(w, h)
    px = np.empty(w * h * 4, np.float32)
    img.pixels.foreach_get(px)
    a = (np.clip(px, 0, 1) * 255 + 0.5).astype(np.uint8).reshape(h, w, 4)[::-1]   # Blender rows go bottom-up
    return a.tobytes()


def build_texture_bank(bank_path, edits):
    bank = g1t.G1T(zl.read_file(bank_path))
    for (_, idx), img in edits.items():
        if idx >= len(bank.textures):
            continue
        old = bank.textures[idx]
        w, h = img.size
        pw, ph = 1 << max(2, (w - 1).bit_length()), 1 << max(2, (h - 1).bit_length())
        if (w, h) != (pw, ph):
            w, h = pw, ph
        t = g1t.rgba8_texture(w, h, _image_rgba8(img, w, h), srgb=old.srgb, mips=None)
        t.flags = old.flags
        bank.textures[idx] = t
    return bank.write()


# ---------------------------------------------------------------------------------------------------------------

def export_mod(context, rig, mods_dir, mod_name, with_textures=True, target=''):
    romfs = prefs.romfs()
    src = rig.get('mua3_source', '')
    tex_src = rig.get('mua3_texture', '')
    if target:
        ents = {e.id: e for e in catalog.scan_characters(romfs)}
        t = ents.get(target.strip())
        if t is None:
            raise ExportError('Unknown model id "%s" (use the id shown in the list, e.g. 0001_IRON_MAN)' % target)
        out_model = os.path.basename(t.path)
        out_tex = os.path.basename(t.texture) if t.texture else ''
    else:
        out_model = os.path.basename(src)
        out_tex = os.path.basename(tex_src) if tex_src else ''
    if not src or not os.path.isfile(src):
        raise ExportError('The rig\'s source model file is missing: %s' % src)
    data, warnings = build_package(context, rig, zl.read_file(src))
    safe = re.sub(r'[<>:"/\\|?*]', '_', mod_name).strip() or 'My MUA3 mod'
    root = os.path.join(mods_dir, safe, 'romfs', 'ACTION')
    os.makedirs(os.path.join(root, 'MODEL'), exist_ok=True)
    written = []
    p = os.path.join(root, 'MODEL', out_model if out_model.upper().endswith('.ZL_') else out_model + '.ZL_')
    with open(p, 'wb') as f:
        f.write(zl.compress(data))
    written.append(p)
    if with_textures and tex_src and out_tex:
        edits = _edited_images(rig)
        if edits:
            os.makedirs(os.path.join(root, 'TEXTURE'), exist_ok=True)
            tp = os.path.join(root, 'TEXTURE', out_tex)
            with open(tp, 'wb') as f:
                f.write(zl.compress(build_texture_bank(tex_src, edits)))
            written.append(tp)
    return written, warnings
