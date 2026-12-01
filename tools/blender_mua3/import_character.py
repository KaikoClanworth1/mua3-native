"""Character import: ACTION\\MODEL\\*_mdl.bin.ZL_ -> armature + skinned meshes + materials with textures."""
import os

import bpy
import numpy as np
from mathutils import Matrix

from .formats import g1m, g1t, pkg, zl

SCALE = 0.01                                   # game units (cm) -> metres
# game space (Y up) -> Blender space (Z up)
C_ROT = np.array([[1, 0, 0, 0], [0, 0, -1, 0], [0, 1, 0, 0], [0, 0, 0, 1]], dtype=np.float64)
# Blender bone axes -> game joint axes: the bone's Y (along the bone) is the joint's X
K = np.array([[0, 1, 0, 0], [-1, 0, 0, 0], [0, 0, 1, 0], [0, 0, 0, 1]], dtype=np.float64)
K_INV = K.T
# mirrored joints (negative scale) get their mirror folded out of the Blender bone: world @ F is a rotation
F = np.diag([1.0, 1.0, -1.0, 1.0])


def bone_axes(world):
    """K for a joint, or F @ K when its world matrix is mirrored."""
    return F @ K if np.linalg.det(world[:3, :3]) < 0 else K


def bone_name(gid):
    return 'bone_%03d' % gid


def scaled(m):
    m = np.array(m, dtype=np.float64)
    m[:3, 3] *= SCALE
    return m


def to_blender_points(p):
    """(n,3) game positions -> Blender positions."""
    return np.stack([p[:, 0], -p[:, 2], p[:, 1]], 1) * SCALE


def to_blender_dirs(v):
    return np.stack([v[:, 0], -v[:, 2], v[:, 1]], 1)


# ---------------------------------------------------------------------------------------------------------------
# texture cache

def cache_dir(context=None):
    from . import prefs
    d = prefs.cache_dir()
    os.makedirs(d, exist_ok=True)
    return d


def load_bank(path):
    if not path or not os.path.isfile(path):
        return None
    try:
        return g1t.G1T(zl.read_file(path))
    except (ValueError, OSError):
        return None


def bank_image(bank, bank_name, index, colorspace='sRGB'):
    """bpy image for texture `index` of a g1t bank (written once to the cache as DDS)."""
    name = '%s_%02d' % (bank_name, index)
    img = bpy.data.images.get(name)
    if img:
        return img
    if bank is None or index >= len(bank.textures):
        return None
    t = bank.textures[index]
    path = os.path.join(cache_dir(), name + '.v2.dds')     # v2: BC1-BC5 always as FourCC DDS
    if not os.path.isfile(path):
        try:
            data = g1t.to_dds(t)
        except ValueError:
            return None
        with open(path, 'wb') as f:
            f.write(data)
    img = bpy.data.images.load(path)
    img.name = name
    img['mua3_bank'] = bank_name
    img['mua3_index'] = index
    try:
        img.colorspace_settings.name = colorspace
    except TypeError:
        pass
    return img


# ---------------------------------------------------------------------------------------------------------------
# materials

TEX_KIND_LABEL = {1: 'Diffuse', 2: 'Normal', 3: 'Specular/mask', 5: 'Emission?', 19: 'Detail', 38: 'Detail 2',
                  61: 'Toon ramp'}


def build_material(name, mat, bank, bank_name, shader_params=None):
    m = bpy.data.materials.new(name)
    m.use_nodes = True
    nt = m.node_tree
    bsdf = nt.nodes.get('Principled BSDF')
    bsdf.inputs['Roughness'].default_value = 0.6
    if 'Specular IOR Level' in bsdf.inputs:
        bsdf.inputs['Specular IOR Level'].default_value = 0.3
    y = 300
    used_diffuse = used_normal = False
    diffuse_node = None
    for k, t in enumerate(mat.textures):
        cs = 'sRGB' if t.kind == g1m.TEX_DIFFUSE else 'Non-Color'
        img = bank_image(bank, bank_name, t.index, cs)
        node = nt.nodes.new('ShaderNodeTexImage')
        node.location = (-700, y)
        y -= 280
        node.image = img
        node.label = '%s (tex %d, kind %d)' % (TEX_KIND_LABEL.get(t.kind, 'Map'), t.index, t.kind)
        node['mua3_kind'] = t.kind
        node['mua3_tex'] = t.index
        if t.kind == g1m.TEX_DIFFUSE and not used_diffuse and t.layer == 0:
            nt.links.new(node.outputs['Color'], bsdf.inputs['Base Color'])
            diffuse_node = node
            used_diffuse = True
        elif t.kind == g1m.TEX_NORMAL and not used_normal and t.layer == 0:
            nm = nt.nodes.new('ShaderNodeNormalMap')
            nm.location = (-300, y + 280)
            nt.links.new(node.outputs['Color'], nm.inputs['Color'])
            nt.links.new(nm.outputs['Normal'], bsdf.inputs['Normal'])
            used_normal = True
    if diffuse_node is not None:
        nt.nodes.active = diffuse_node      # what Solid view's Texture colour mode shows
    m['mua3_textures'] = [[t.index, t.layer, t.kind, t.subkind, t.tile_u, t.tile_v] for t in mat.textures]
    m['mua3_mat'] = [mat.unk0, mat.unk1, mat.unk2]
    return m


# ---------------------------------------------------------------------------------------------------------------
# skeleton

def local_gid(sk, jid):
    """Global bone id of a palette joint (a local index into skeleton sk)."""
    li = jid & 0x7FFFFFFF
    if sk is not None and li < len(sk.joints):
        j = sk.joints[li]
        return j.gid if j.gid >= 0 else li
    return 10000 + li            # unknown joint: an extra bone placed from G1MM


def skeleton_joints(base, models):
    """Gather joints: the base skeleton's, plus bones a palette names that the base lacks (placed from their
    G1MM inverse bind, which is relative to the root joint). Returns {gid: (world 4x4 game space, parent gid,
    joint record or None)}."""
    joints = {}
    if base is not None and base.skeleton is not None and base.skeleton.joints:
        sk = base.skeleton
        worlds = sk.world_matrices()
        for li, j in enumerate(sk.joints):
            gid = j.gid if j.gid >= 0 else li
            pg = -1
            if j.parent >= 0 and not (j.parent & 0x80000000):
                pj = sk.joints[j.parent]
                pg = pj.gid if pj.gid >= 0 else j.parent
            joints[gid] = (worlds[li], pg, j)
    sk = base.skeleton if base is not None else None
    root = np.identity(4)
    if sk is not None and sk.joints:
        root = trs_root(sk)
    for m in models:
        for pal in m.palettes:
            for mi, phys, jid in pal:
                gid = local_gid(sk, jid)
                if gid in joints or mi >= len(m.matrices):
                    continue
                inv_bind = m.matrices[mi].T          # stored row-vector style
                try:
                    world = root @ np.linalg.inv(inv_bind)
                except np.linalg.LinAlgError:
                    continue
                joints[gid] = (world, None, None)
    # extra bones: parent to the nearest base joint
    base_gids = [g for g, v in joints.items() if v[1] is not None]
    for gid, (w, pg, j) in list(joints.items()):
        if pg is None:
            best, bd = -1, 1e30
            for b in base_gids:
                d = np.linalg.norm(joints[b][0][:3, 3] - w[:3, 3])
                if d < bd:
                    best, bd = b, d
            joints[gid] = (w, best, None)
    return joints


def trs_root(sk):
    return sk.world_matrices()[0]


def build_armature(context, name, joints, collection):
    arm = bpy.data.armatures.new(name)
    arm.display_type = 'STICK'
    obj = bpy.data.objects.new(name, arm)
    collection.objects.link(obj)
    view_layer = context.view_layer
    prev_active = view_layer.objects.active
    view_layer.objects.active = obj
    obj.select_set(True)
    bpy.ops.object.mode_set(mode='EDIT')
    ebs = {}
    children = {}
    for gid, (w, pg, j) in joints.items():
        children.setdefault(pg, []).append(gid)
    for gid in sorted(joints):
        w, pg, j = joints[gid]
        eb = arm.edit_bones.new(bone_name(gid))
        length = 0.04
        kids = [c for c in children.get(gid, []) if c in joints]
        if kids:
            ds = [np.linalg.norm(joints[c][0][:3, 3] - w[:3, 3]) * SCALE for c in kids]
            ds = [d for d in ds if d > 1e-4]
            if ds:
                length = max(0.01, min(ds))
        eb.head = (0, 0, 0)
        eb.tail = (0, length, 0)
        mb = C_ROT @ scaled(w) @ bone_axes(w)
        # strip scale from the rotation part for the edit bone
        r = mb[:3, :3]
        u, _, vt = np.linalg.svd(r)
        mb[:3, :3] = u @ vt
        eb.matrix = Matrix(mb.tolist())
        ebs[gid] = eb
    for gid, (w, pg, j) in joints.items():
        if pg is not None and pg >= 0 and pg in ebs:
            ebs[gid].parent = ebs[pg]
    bpy.ops.object.mode_set(mode='OBJECT')
    # remember the game bind (local, scaled) of each bone for animation and export
    for gid, (w, pg, j) in joints.items():
        b = arm.bones[bone_name(gid)]
        b['mua3_gid'] = gid
        b['mua3_physics'] = j is None
        if j is not None:
            b['mua3_local'] = [float(x) for x in list(j.pos[:3]) + list(j.rot) + list(j.scale)]
        b['mua3_world'] = [float(x) for x in w.flatten()]
        b['mua3_flip'] = bool(np.linalg.det(w[:3, :3]) < 0)
    view_layer.objects.active = prev_active or obj
    return obj


# ---------------------------------------------------------------------------------------------------------------
# meshes

def build_submesh(name, model, sm, pal_gids, arm_obj, material, collection, root=None):
    """root: the base skeleton's root bind matrix; G1M vertices are stored relative to it."""
    lay = sm.vbuf
    s, n = sm.vstart, sm.vcount
    ib = model.ibufs[sm.ibuf].indices()[sm.istart:sm.istart + sm.icount].astype(np.int64)
    if sm.prim == 4:   # triangle strip
        tris = []
        flip = False
        for i in range(len(ib) - 2):
            a, b, c = ib[i], ib[i + 1], ib[i + 2]
            if a != b and b != c and a != c and a != 0xFFFF and b != 0xFFFF and c != 0xFFFF:
                tris.append((a, c, b) if flip else (a, b, c))
            flip = not flip
        ib = np.array(tris, dtype=np.int64).reshape(-1)
    if len(ib) and ib.max() >= s + n:
        pass
    if len(ib) and ib.min() >= s:
        ib = ib - s
    ib = ib[:len(ib) // 3 * 3]
    pos = model.attribute(lay, g1m.SEM_POSITION, 0, s, n)
    if pos is None:
        return None
    pos = pos[:, :3].astype(np.float64)
    if root is not None:
        pos = pos @ root[:3, :3].T + root[:3, 3]
    pos = to_blender_points(pos)
    me = bpy.data.meshes.new(name)
    tris = ib.reshape(-1, 3)
    valid = (tris < n).all(1)
    tris = tris[valid]
    # game triangles are clockwise when seen from the front with Y-up; mirroring Y->Z keeps handedness,
    # so keep the order and let the normals decide
    me.vertices.add(n)
    me.vertices.foreach_set('co', pos.astype(np.float32).ravel())
    me.loops.add(len(tris) * 3)
    me.loops.foreach_set('vertex_index', tris.ravel().astype(np.int32))
    me.polygons.add(len(tris))
    me.polygons.foreach_set('loop_start', (np.arange(len(tris)) * 3).astype(np.int32))
    me.polygons.foreach_set('loop_total', np.full(len(tris), 3, np.int32))
    loop_v = tris.ravel()
    # UVs
    for layer in range(4):
        uv = model.attribute(lay, g1m.SEM_UV, layer, s, n)
        if uv is None:
            break
        uvl = me.uv_layers.new(name='UVMap' if layer == 0 else 'UV%d' % layer)
        u = uv[loop_v, :2].astype(np.float32).copy()
        u[:, 1] = 1.0 - u[:, 1]
        uvl.data.foreach_set('uv', u.ravel())
    # vertex colours
    col = model.attribute(lay, g1m.SEM_COLOR, 0, s, n)
    if col is not None:
        ca = me.color_attributes.new('Col', 'BYTE_COLOR', 'CORNER')
        c = np.clip(col[loop_v, :4].astype(np.float32), 0, 1)
        if c.shape[1] < 4:
            c = np.concatenate([c, np.ones((len(c), 4 - c.shape[1]), np.float32)], 1)
        ca.data.foreach_set('color', c.ravel())
    me.update(calc_edges=True)
    me.validate(clean_customdata=False)
    nrm = model.attribute(lay, g1m.SEM_NORMAL, 0, s, n)
    if nrm is not None and len(me.loops):
        nv = nrm[:, :3].astype(np.float64)
        if root is not None:
            nv = nv @ root[:3, :3].T
        nv = to_blender_dirs(nv)
        ln = np.linalg.norm(nv, axis=1, keepdims=True)
        nv = nv / np.maximum(ln, 1e-8)
        try:
            me.normals_split_custom_set_from_vertices(nv.astype(np.float32).tolist())
        except (RuntimeError, ValueError):
            pass
    if material is not None:
        me.materials.append(material)
    obj = bpy.data.objects.new(name, me)
    collection.objects.link(obj)
    # skinning
    ji = model.attribute(lay, g1m.SEM_JOINT, 0, s, n)
    wt = model.attribute(lay, g1m.SEM_WEIGHT, 0, s, n)
    if arm_obj is not None and ji is None and pal_gids:
        # rigid part: every vertex follows the palette's first bone
        vg = obj.vertex_groups.new(name=bone_name(pal_gids[0]))
        vg.add(list(range(n)), 1.0, 'REPLACE')
        obj.parent = arm_obj
        mod = obj.modifiers.new('Armature', 'ARMATURE')
        mod.object = arm_obj
    elif arm_obj is not None and ji is not None:
        ji = ji.astype(np.int64)
        # vertex joint indices are palette index * 3
        div = 3 if not (ji % 3).any() else 1
        ji = ji // div
        if wt is None:
            wt = np.zeros((n, ji.shape[1]), np.float32)
            wt[:, 0] = 1
        wt = wt.astype(np.float32)
        if wt.shape[1] < ji.shape[1]:   # last weight implied
            rest = np.clip(1.0 - wt.sum(1, keepdims=True), 0, 1)
            wt = np.concatenate([wt, rest, np.zeros((n, ji.shape[1] - wt.shape[1] - 1), np.float32)], 1)
        groups = {}
        for k in range(ji.shape[1]):
            for v in np.nonzero(wt[:, k] > 0)[0]:
                p = ji[v, k]
                if p >= len(pal_gids):
                    continue
                g = pal_gids[p]
                groups.setdefault(g, ([], []))
                groups[g][0].append(int(v))
                groups[g][1].append(float(wt[v, k]))
        for g, (vs, ws) in sorted(groups.items()):
            vg = obj.vertex_groups.get(bone_name(g)) or obj.vertex_groups.new(name=bone_name(g))
            # group by weight value to keep the add() calls few
            order = np.argsort(ws)
            wsa = np.array(ws)[order]
            vsa = np.array(vs)[order]
            cuts = np.nonzero(np.diff(wsa))[0] + 1
            for a, b in zip(np.r_[0, cuts], np.r_[cuts, len(wsa)]):
                vg.add(vsa[a:b].tolist(), float(wsa[a]), 'REPLACE')
        obj.parent = arm_obj
        mod = obj.modifiers.new('Armature', 'ARMATURE')
        mod.object = arm_obj
    return obj


def import_character(context, entry, romfs, lod=0, parts='ALL', with_textures=True):
    """entry: catalog.Entry. Returns the armature object."""
    data = zl.read_file(entry.path)
    ents = pkg.read(data)
    g1ms = []
    for i, e in enumerate(ents):
        if e and e[:4] == b'_M1G':
            g1ms.append((i, g1m.G1M(e)))
    if not g1ms:
        raise ValueError('no G1M in %s' % entry.path)
    # the first G1M without geometry is the base skeleton
    base = None
    models = []
    for i, m in g1ms:
        if not m.submeshes and m.skeleton is not None and len(m.skeleton.joints) > 1 and base is None:
            base = (i, m)
        elif m.submeshes:
            models.append((i, m))
    if base is None:
        # models with their own skeleton
        for i, m in models:
            if m.skeleton is not None and not m.skeleton.external and len(m.skeleton.joints) > 1:
                base = (i, m)
                break
    bank = load_bank(entry.texture) if with_textures else None
    bank_name = os.path.basename(entry.texture).split('.')[0] if entry.texture else entry.id
    coll = bpy.data.collections.new(entry.name)
    context.scene.collection.children.link(coll)
    joints = skeleton_joints(base[1] if base else None, [m for _, m in models])
    root = trs_root(base[1].skeleton) if base and base[1].skeleton and base[1].skeleton.joints else None
    arm_obj = build_armature(context, entry.name, joints, coll) if joints else None
    if arm_obj:
        arm_obj['mua3_kind'] = 'character'
        arm_obj['mua3_id'] = entry.id
        arm_obj['mua3_source'] = entry.path
        arm_obj['mua3_texture'] = entry.texture or ''
        arm_obj['mua3_base_entry'] = base[0] if base else -1
        arm_obj.show_in_front = True
    first_model = models[0][0] if models else -1
    for pi, m in models:
        is_main = pi == first_model
        if parts == 'MAIN' and not is_main:
            continue
        sub_coll = coll
        if not is_main:
            sub_coll = bpy.data.collections.new('%s part %d' % (entry.name, pi))
            coll.children.link(sub_coll)
        mats = {}
        lodsel = [l for l in m.lods if l.head[0] == lod] or m.lods[:1]
        sm_ids = []
        groups = {}
        for l in lodsel:
            for gr in l.groups:
                for si in gr.indices:
                    if si not in sm_ids:
                        sm_ids.append(si)
                        groups[si] = gr.name
        if not sm_ids:
            sm_ids = list(range(len(m.submeshes)))
        for si in sm_ids:
            sm = m.submeshes[si]
            if sm.material not in mats and sm.material < len(m.materials):
                mats[sm.material] = build_material('%s_p%d_m%d' % (entry.id, pi, sm.material),
                                                   m.materials[sm.material], bank, bank_name)
                mats[sm.material]['mua3_part'] = pi
                mats[sm.material]['mua3_index'] = sm.material
            pal = m.palettes[sm.palette] if sm.palette < len(m.palettes) else []
            # palette joint = local index into the base skeleton (bit 31: "the other skeleton")
            sk = base[1].skeleton if base else m.skeleton
            pal_gids = [local_gid(sk, jid) for _, _, jid in pal]
            name = '%s.p%d.%s.%02d' % (entry.id, pi, groups.get(si, 'mesh'), si)
            obj = build_submesh(name, m, sm, pal_gids, arm_obj, mats.get(sm.material), sub_coll, root)
            if obj is None:
                continue
            obj['mua3_part'] = pi
            obj['mua3_submesh'] = si
            obj['mua3_group'] = groups.get(si, '')
            obj['mua3_material'] = sm.material
            obj['mua3_shader'] = sm.shader
    return arm_obj
