"""Map import: STAGE\\STnnn -> collections of area models (placed from the area .pld), collision and textures,
sorted into object groups the panel can show or hide (geometry, collision, breakables, gadgets, other objects)."""
import os
import re
import struct

import bpy
import numpy as np
from mathutils import Matrix, Quaternion, Vector

from . import catalog
from .formats import g1co, g1m, g1t, ktf, stage, zl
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


def _terrain_material(mat, terr, stage_dir, st):
    """Approximate the game's terrain shading: the first layer (albedo + normal) tiled over the ground, and a
    second layer where the stage's surface map (.trmd) marks paths. (The game blends its 8 layers with extra
    per-layer strips; that is not reproduced.)"""
    from .import_character import bank_image
    nt = mat.node_tree
    bsdf = nt.nodes['Principled BSDF']
    bsdf.inputs['Roughness'].default_value = 0.9
    layers = terr.texture_bank('layers')
    bank_name = '%s_terrain_layer' % st
    uv = nt.nodes.new('ShaderNodeUVMap')
    uv.location = (-1100, 0)
    tile = nt.nodes.new('ShaderNodeVectorMath')
    tile.operation = 'SCALE'
    tile.inputs['Scale'].default_value = terr.F[32] if terr.F[32] > 0 else 125.0   # repeats over the terrain
    tile.location = (-900, 0)
    nt.links.new(uv.outputs['UV'], tile.inputs[0])

    def tex(index, cs, y):
        n = nt.nodes.new('ShaderNodeTexImage')
        n.image = bank_image(layers, bank_name, index, cs)
        n.location = (-650, y)
        nt.links.new(tile.outputs['Vector'], n.inputs['Vector'])
        return n
    if len(layers.textures) < 2:
        return
    base_c, base_n = tex(0, 'sRGB', 300), tex(1, 'Non-Color', -300)
    colour, normal = base_c.outputs['Color'], base_n.outputs['Color']
    trmd_path = os.path.join(stage_dir, st + '.trmd')
    if len(layers.textures) >= 6 and os.path.isfile(trmd_path):
        with open(trmd_path, 'rb') as f:
            t = f.read()
        w, h = struct.unpack_from('<II', t, 4)
        ids = np.frombuffer(t[0x20:0x20 + w * h], 'u1').reshape(h, w)
        mask = (ids >= 2).astype(np.float32)[::-1]          # Blender images go bottom-up
        img = bpy.data.images.new('%s surface mask' % st, w, h)
        img.pixels.foreach_set(np.repeat(mask.ravel(), 4).astype(np.float32))
        img.pack()
        img.colorspace_settings.name = 'Non-Color'
        m = nt.nodes.new('ShaderNodeTexImage')
        m.image = img
        m.location = (-650, 0)
        nt.links.new(uv.outputs['UV'], m.inputs['Vector'])
        path_c, path_n = tex(4, 'sRGB', 600), tex(5, 'Non-Color', -600)
        mix = nt.nodes.new('ShaderNodeMix')
        mix.data_type = 'RGBA'
        mix.location = (-350, 300)
        nt.links.new(m.outputs['Color'], mix.inputs['Factor'])
        nt.links.new(colour, mix.inputs['A'])
        nt.links.new(path_c.outputs['Color'], mix.inputs['B'])
        colour = mix.outputs['Result']
        mixn = nt.nodes.new('ShaderNodeMix')
        mixn.data_type = 'RGBA'
        mixn.location = (-350, -300)
        nt.links.new(m.outputs['Color'], mixn.inputs['Factor'])
        nt.links.new(normal, mixn.inputs['A'])
        nt.links.new(path_n.outputs['Color'], mixn.inputs['B'])
        normal = mixn.outputs['Result']
    gain = nt.nodes.new('ShaderNodeMix')         # the layer albedos are dark; the game brightens them in shading
    gain.data_type = 'RGBA'
    gain.blend_type = 'MULTIPLY'
    gain.location = (-150, 300)
    gain.inputs['Factor'].default_value = 1.0
    gain.inputs['B'].default_value = (2.5, 2.5, 2.5, 1.0)
    nt.links.new(colour, gain.inputs['A'])
    nt.links.new(gain.outputs['Result'], bsdf.inputs['Base Color'])
    nt.nodes.active = base_c             # what Solid view's Texture colour mode shows
    nm = nt.nodes.new('ShaderNodeNormalMap')
    nm.location = (-150, -300)
    nt.links.new(normal, nm.inputs['Color'])
    nt.links.new(nm.outputs['Normal'], bsdf.inputs['Normal'])


def _terrain_objects(stage_dir, st, coll, textures=True):
    """The stage's KTFK terrain as one mesh (the finest LOD patches), coloured with its macro colour texture."""
    p = os.path.join(stage_dir, st + '.pktf.ZL_')
    if not os.path.isfile(p):
        p = os.path.join(stage_dir, st + '.pktf')
        if not os.path.isfile(p):
            return 0
    ents = stage.respk(zl.read_file(p))
    if not ents or not ents[0] or ents[0][:4] != b'KFTK':
        return 0
    terr = ktf.Terrain(ents[0])
    verts, faces = [], []
    base = 0
    for patch in terr.finest():
        pos = patch.positions()
        tris = patch.triangles()
        if not len(tris):
            continue
        verts.append(pos)
        faces.append(tris + base)
        base += len(pos)
    if not verts:
        return 0
    P = np.concatenate(verts)
    T = np.concatenate(faces)
    me = bpy.data.meshes.new('%s terrain' % st)
    me.vertices.add(len(P))
    me.vertices.foreach_set('co', to_blender_points(P).astype(np.float32).ravel())
    me.loops.add(len(T) * 3)
    me.loops.foreach_set('vertex_index', T.ravel().astype(np.int32))
    me.polygons.add(len(T))
    me.polygons.foreach_set('loop_start', (np.arange(len(T)) * 3).astype(np.int32))
    me.polygons.foreach_set('loop_total', np.full(len(T), 3, np.int32))
    uv = me.uv_layers.new(name='UVMap')
    lv = T.ravel()
    u = np.stack([P[lv, 0] / terr.size[0], 1.0 - P[lv, 2] / terr.size[1]], 1).astype(np.float32)
    uv.data.foreach_set('uv', u.ravel())
    me.update(calc_edges=True)
    me.validate()
    for poly in me.polygons:
        poly.use_smooth = True
    mat = bpy.data.materials.new('%s terrain' % st)
    mat.use_nodes = True
    if textures:
        _terrain_material(mat, terr, stage_dir, st)
    me.materials.append(mat)
    o = bpy.data.objects.new('%s terrain' % st, me)
    o['mua3_terrain'] = True
    coll.objects.link(o)
    return 1


def _quat_rotate(q, v):
    x, y, z, w = q
    u = np.array([x, y, z])
    v = np.array(v, float)
    return 2 * np.dot(u, v) * u + (w * w - np.dot(u, u)) * v + 2 * w * np.cross(u, v)


def read_light_sets(stage_dir, st):
    """{zone: (lights, ambient)} from STnnn.scene: after the pack's textures and models come one group per zone
    (u32 header [1, 6 entries per group, 4 sets, zone count]): a settings block (3460 bytes), 4 light sets
    (704 bytes; set 0 is the one in use) and an empty entry. A light set: 4 directional lights at 48-byte steps
    from byte 32 (f32 colour[3] (above 1 = brighter), pad, f32 quaternion xyzw (the light travels along the
    rotated +Z axis), u32 flags (2 = character rim light)), and the ambient colour at byte 224."""
    p = os.path.join(stage_dir, st + '.scene.ZL_')
    if not os.path.isfile(p):
        return {}
    ents = stage.respk(zl.read_file(p))
    try:
        g0 = next(i for i, e in enumerate(ents) if e and len(e) == 3460)
    except StopIteration:
        return {}
    out = {}
    for z in range((len(ents) - g0) // 6):
        e = ents[g0 + 6 * z + 1]
        if not e or len(e) < 240:
            continue
        lights = []
        for k in range(4):
            o = 32 + 48 * k
            col = struct.unpack_from('<3f', e, o)
            q = struct.unpack_from('<4f', e, o + 16)
            flags = struct.unpack_from('<I', e, o + 32)[0]
            if max(col) <= 0:
                continue
            lights.append((col, _quat_rotate(q, (0, 0, 1)), flags))
        out[z] = (lights, struct.unpack_from('<3f', e, 224))
    return out


def _lighting(stage_dir, st, parent, zones):
    """One light rig per zone (suns for the key and fill lights; the rim lights, which the game uses on
    characters, are made but switched off). Only one zone's rig is on at a time, like in the game."""
    sets = read_light_sets(stage_dir, st)
    if not sets:
        return 0
    coll = _group_collection(parent, st, 'lighting', 'Lighting')
    n = 0
    first = None
    for z in sorted(set(zones) | {0}):
        if z not in sets:
            continue
        lights, amb = sets[z]
        zc = bpy.data.collections.new('%s lights zone %d' % (st, z))
        zc['mua3_light_zone'] = z
        coll.children.link(zc)
        for k, (col, d, flags) in enumerate(lights):
            strength = max(col)
            ld = bpy.data.lights.new('%s zone %d light %d' % (st, z, k), 'SUN')
            ld.color = tuple(c / strength for c in col)
            ld.energy = strength * 3.0
            ld.angle = 0.05
            o = bpy.data.objects.new(ld.name, ld)
            db = Vector((d[0], -d[2], d[1]))                      # game -> Blender axes
            o.rotation_euler = (-db).to_track_quat('Z', 'Y').to_euler()   # a sun shines along its -Z
            o.location = (0, 0, 10)
            o['mua3_light_flags'] = flags
            if flags & 2:
                o.hide_viewport = o.hide_render = True        # character rim light
                o.name = ld.name + ' (rim, characters)'
            zc.objects.link(o)
            n += 1
        zc['mua3_ambient'] = list(amb)
        zc['mua3_fill'] = list(lights[1][0]) if len(lights) > 1 else list(amb)
        if first is None or z == 1:
            first = z
    if first is not None:
        set_light_zone(st, first)
    return n


def set_light_zone(st, zone):
    """Turn on the light rig of one zone (and its sky colour), turn the other zones' rigs off."""
    scene = bpy.context.scene
    for c in bpy.data.collections:
        z = c.get('mua3_light_zone')
        if z is None or not c.name.startswith(st):
            continue
        on = z == zone
        c.hide_viewport = not on
        c.hide_render = not on
        if on:
            fill = c.get('mua3_fill', [0.3, 0.3, 0.3])
            if scene.world is None:
                scene.world = bpy.data.worlds.new('World')
            w = scene.world
            w.use_nodes = True
            bg = w.node_tree.nodes.get('Background')
            col = tuple(min(1.0, 0.35 * x) for x in fill)
            if bg is not None:
                bg.inputs['Color'].default_value = col + (1.0,)
            w.color = col
    scene['mua3_light_zone'] = zone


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
    labels = {'terrain': 'Terrain', 'geometry': 'Geometry', 'collision': 'Collision', 'breakables': 'Breakables',
              'gadgets': 'Gadgets', 'props': 'Other objects'}
    want = {k: getattr(settings, 'map_' + k, True) for k in labels}
    count = 0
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
        assign = stage.assign_models(recs, names)
        by_model = {}
        for rec, mi in assign:
            by_model.setdefault(mi, []).append(rec)
        zone_names = _zone_names(st, [r for r, _ in assign])
        area_coll = None
        zone_colls = {}

        def zone_coll(zone):
            nonlocal area_coll
            if area_coll is None:
                area_coll = bpy.data.collections.new('%s area %02d' % (st, a))
                area_coll['mua3_area'] = a
                root.children.link(area_coll)
            c = zone_colls.get(zone)
            if c is None:
                c = bpy.data.collections.new('%s area %02d %s' % (st, a, zone_names.get(zone, 'zone %d' % zone)))
                c['mua3_area'] = a
                c['mua3_zone'] = zone
                area_coll.children.link(c)
                zone_colls[zone] = c
            return c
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
            if not zone_colls:
                for z in sorted(zone_names):        # zones in their game order
                    zone_coll(z)
            for rec in (by_model.get(mi) or [None]):
                zone = stage.zone_of(rec) if rec is not None else 0
                coll = zone_coll(zone)
                for p in protos:
                    o = p.copy()          # linked duplicate: shares the mesh
                    o.matrix_world = _record_matrix(rec) if rec is not None else Matrix.Identity(4)
                    o['mua3_model'] = name
                    o['mua3_area'] = a
                    o['mua3_zone'] = zone
                    o['mua3_group'] = grp
                    if rec is not None:
                        o['mua3_instance'] = rec.id
                    coll.objects.link(o)
                    count += 1
            for p in protos:
                lib_coll.objects.unlink(p)
                bpy.data.objects.remove(p)
    if want.get('terrain'):
        count += _terrain_objects(sdir, st, _group_collection(root, st, 'terrain', 'Terrain'), settings.map_textures)
    if want.get('collision'):
        count += _collision_objects(sdir, st, _group_collection(root, st, 'collision', 'Collision'))
    if getattr(settings, 'map_lights', True):
        zones = {o.get('mua3_zone', 0) for o in root.all_objects}
        count += _lighting(sdir, st, root, zones)
    for c in list(root.children):
        if not c.all_objects:
            bpy.data.collections.remove(c)
    bpy.data.collections.remove(lib_coll)
    return count


def _zone_names(st, recs):
    """{zone: label} - each zone named after the room most of its objects belong to (from the model names, e.g.
    st01-hangar-wall-01 -> hangar); zone 0 holds pieces shared by several rooms."""
    import collections
    words = collections.defaultdict(collections.Counter)
    for r in recs:
        parts = [p for p in r.name.split('-') if p]
        if len(parts) >= 2:
            words[stage.zone_of(r)][parts[1]] += 1
    seen_in = collections.Counter(w for c in words.values() for w in c)     # how many zones use a word
    out = {}
    for z, c in words.items():
        # the word most typical of this zone: frequent here, rare in the area's other zones
        top = max(c, key=lambda w: c[w] / seen_in[w] ** 2) if c else ''
        out[z] = ('zone %d (%s)' % (z, top)) if z else 'zone 0 (shared)'
    out.setdefault(0, 'zone 0 (shared)')
    return out
