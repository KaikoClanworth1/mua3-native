"""Map import: STAGE\\STnnn -> collections of area models (placed from the area .pld), collision and textures,
sorted into object groups the panel can show or hide (geometry, collision, breakables, gadgets, other objects)."""
import os
import re

import bpy
import numpy as np
from mathutils import Matrix, Quaternion, Vector

from . import catalog
from .formats import g1co, g1m, stage, zl
from .import_character import SCALE, build_material, build_submesh, load_bank, to_blender_points

# game (Y up, cm) -> Blender (Z up, m)
C = Matrix(((1, 0, 0, 0), (0, 0, -1, 0), (0, 1, 0, 0), (0, 0, 0, 1)))
C_INV = C.inverted()


def classify(name, destructible):
    n = name.lower()
    if n.endswith('-hit') or 'cambox' in n or 'invisible' in n or n.startswith('pln-') or 'dummy' in n:
        return 'props'
    if destructible or '-brk' in n or 'brk-' in n or 'break' in n or 'destruct' in n:
        return 'breakables'
    if 'gadget' in n:
        return 'gadgets'
    return 'geometry'


def parse_areas(text, available):
    if not text.strip():
        return list(available)
    want = set()
    for part in re.split(r'[,\s]+', text.strip()):
        if not part:
            continue
        m = re.match(r'^(\d+)-(\d+)$', part)
        if m:
            want.update(range(int(m.group(1)), int(m.group(2)) + 1))
        elif part.isdigit():
            want.add(int(part))
    return [a for a in available if a in want]


def _group_collection(parent, stage_name, key, label):
    name = '%s - %s' % (stage_name, label)
    c = bpy.data.collections.new(name)
    c['mua3_group'] = key
    parent.children.link(c)
    return c


def _record_matrix(rec):
    q = Quaternion((rec.rot[3], rec.rot[0], rec.rot[1], rec.rot[2]))
    m = Matrix.Translation(Vector(rec.pos) * SCALE) @ q.to_matrix().to_4x4() @ \
        Matrix.Diagonal((rec.scale[0], rec.scale[1], rec.scale[2], 1.0))
    return C @ m @ C_INV


def _build_model_objects(name, g1m_bytes, bank, bank_name, coll, mat_cache):
    """One object per submesh of LOD 0 (no rig). Returns the created objects (at the origin)."""
    m = g1m.G1M(g1m_bytes)
    lod0 = [x for l in m.lods[:1] for g in l.groups for x in g.indices] if m.lods else list(range(len(m.submeshes)))
    objs = []
    for si in lod0:
        if si >= len(m.submeshes):
            continue
        sm = m.submeshes[si]
        key = (bank_name, name, sm.material)
        mat = mat_cache.get(key)
        if mat is None and sm.material < len(m.materials):
            mat = build_material('%s_m%d' % (name, sm.material), m.materials[sm.material], bank, bank_name)
            mat_cache[key] = mat
        o = build_submesh('%s.%02d' % (name, si), m, sm, [], None, mat, coll)
        if o is not None:
            objs.append(o)
    return objs


def _collision_objects(stage_dir, st, parent_coll):
    p = os.path.join(stage_dir, st + '.pg1co')
    if not os.path.isfile(p):
        p += '.ZL_'
        if not os.path.isfile(p):
            return 0
    d = zl.read_file(p)
    names = stage.respk_names(d)
    n = 0
    mat = bpy.data.materials.get('MUA3 collision') or bpy.data.materials.new('MUA3 collision')
    mat.diffuse_color = (0.1, 0.9, 0.3, 0.35)
    P = np.array([[1, 0, 0], [0, 0, -1], [0, 1, 0]], float)      # boxes are stored Z up
    for i, e in enumerate(stage.respk(d)):
        if not e:
            continue
        nm = names.get(i, 'collision_%d' % i)
        if not nm.endswith('-HIT'):
            continue                                 # per-object collision is local to its object
        for k, s in enumerate(g1co.parse_pack(stage.respk(e))):
            if isinstance(s, g1co.Mesh):
                v = to_blender_points(s.verts)
                me = bpy.data.meshes.new('%s.%d' % (nm, k))
                me.from_pydata(v.tolist(), [], s.tris.tolist())
            else:
                c = P @ s.center
                ext = np.abs(P @ s.extents)
                R = P @ s.rot @ P.T
                corners = np.array([[x, y, z] for x in (-1, 1) for y in (-1, 1) for z in (-1, 1)]) * ext
                w = corners @ R.T + c
                v = to_blender_points(w)
                faces = [(0, 1, 3, 2), (4, 6, 7, 5), (0, 4, 5, 1), (2, 3, 7, 6), (0, 2, 6, 4), (1, 5, 7, 3)]
                me = bpy.data.meshes.new('%s.%d' % (nm, k))
                me.from_pydata(v.tolist(), [], faces)
            me.materials.append(mat)
            o = bpy.data.objects.new(me.name, me)
            o.display_type = 'WIRE'
            o.hide_render = True
            parent_coll.objects.link(o)
            n += 1
    return n


def import_stage(context, entry, romfs, settings):
    st = entry.id
    sdir = entry.path
    areas = parse_areas(settings.map_areas, catalog.stage_areas(sdir))
    root = bpy.data.collections.new(entry.name.split('  (')[0] + ' (%s)' % st)
    context.scene.collection.children.link(root)
    root['mua3_stage'] = st
    labels = {'geometry': 'Geometry', 'collision': 'Collision', 'breakables': 'Breakables', 'gadgets': 'Gadgets',
              'props': 'Other objects'}
    groups = {k: _group_collection(root, st, k, l) for k, l in labels.items()}
    want = {k: getattr(settings, 'map_' + k) for k in labels}
    count = 0
    uncertain = []
    lib_coll = bpy.data.collections.new('%s library' % st)     # mesh data holders (not in the scene)
    mat_cache = {}
    for a in areas:
        base = os.path.join(sdir, '%s_%02d' % (st, a))
        lib_path = base + '.pg1m.ZL_'
        if not os.path.isfile(lib_path):
            lib_path = base + '.pg1m'
            if not os.path.isfile(lib_path):
                continue
        lib = zl.read_file(lib_path)
        names = stage.respk_names(lib)
        ents = stage.respk(lib)
        bank = load_bank(base + '.g1t.ZL_') if settings.map_textures else None
        bank_name = '%s_%02d' % (st, a)
        recs = []
        if os.path.isfile(base + '.pld'):
            with open(base + '.pld', 'rb') as f:
                recs = stage.placements(f.read())
        assign, exact = stage.assign_models(recs, len(ents))
        if not exact and assign:
            uncertain.append(a)
        by_model = {}
        for rec, mi in assign:
            by_model.setdefault(mi, []).append(rec)
        for mi, e in enumerate(ents):
            if not e:
                continue
            g, dest = stage.pack_g1m(e)
            if g is None:
                continue
            if assign and mi not in by_model:
                continue        # a library model this area never places (spawned by gadgets/events elsewhere)
            name = names.get(mi, 'object_%d' % mi)
            grp = classify(name, dest)
            if not want.get(grp):
                continue
            protos = _build_model_objects('%s_%02d_%s' % (st, a, name), g, bank, bank_name, lib_coll, mat_cache)
            if not protos:
                continue
            area_coll = None
            for c in groups[grp].children:
                if c.get('mua3_area') == a:
                    area_coll = c
            if area_coll is None:
                area_coll = bpy.data.collections.new('%s area %02d %s%s' % (st, a, labels[grp].lower(),
                                                                            '' if exact else ' (placement uncertain)'))
                area_coll['mua3_area'] = a
                groups[grp].children.link(area_coll)
            insts = by_model.get(mi) or [None]
            for rec in insts:
                for p in protos:
                    o = p.copy()          # linked duplicate: shares the mesh
                    o.matrix_world = _record_matrix(rec) if rec is not None else Matrix.Identity(4)
                    o['mua3_model'] = name
                    o['mua3_area'] = a
                    if rec is not None:
                        o['mua3_instance'] = rec.id
                    area_coll.objects.link(o)
                    count += 1
            for p in protos:
                lib_coll.objects.unlink(p)
                bpy.data.objects.remove(p)
    if want.get('collision'):
        count += _collision_objects(sdir, st, groups['collision'])
    for k, c in groups.items():
        if not c.objects and not c.children:
            bpy.data.collections.remove(c)
    bpy.data.collections.remove(lib_coll)
    root['mua3_uncertain_areas'] = uncertain
    return count
