"""Animation import: ACTION\\MOTION\\*_mot.bin.ZL_ slots (G2A) -> Blender actions on an imported character rig."""
import bpy
import numpy as np
from mathutils import Matrix, Quaternion, Vector

from .formats import g2a, pkg, zl
from .import_character import F, K, SCALE

# Slots whose use is known (the same slot holds the same move for every character).
SLOT_NAMES = {
    0: 'Idle',
    1: 'Idle (short)',
    10: 'Run',
    500: 'Attack 1',
    501: 'Attack 2',
    502: 'Attack 3',
    503: 'Attack 4',
}

_cache = {}


def read_pack(path):
    if path in _cache:
        return _cache[path]
    ents = pkg.read(zl.read_file(path))
    _cache.clear()
    _cache[path] = ents
    return ents


def list_slots(path):
    """[(slot, frames)] for the non-empty G2A slots of a motion pack."""
    out = []
    for i, e in enumerate(read_pack(path)):
        if e and e[:4] == b'_A2G':
            try:
                a = g2a.G2A(e)
            except (ValueError, IndexError):
                continue
            if a.motion_type == 0:
                out.append((i, a.frame_count))
    return out


def slot_label(slot, frames):
    nm = SLOT_NAMES.get(slot)
    return ('%s  (slot %d, %d frames)' % (nm, slot, frames)) if nm else 'Slot %d  (%d frames)' % (slot, frames)


def _np_local(t, q, s):
    m = np.identity(4)
    x, y, z, w = q
    r = np.array([
        [1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
        [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
        [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)]])
    m[:3, :3] = r * np.array(s)[None, :]
    m[:3, 3] = np.array(t[:3]) * SCALE
    return m


def _new_action(obj, name):
    act = bpy.data.actions.new(name)
    if obj.animation_data is None:
        obj.animation_data_create()
    fcurve_of = None
    if hasattr(act, 'layers') and not hasattr(act, 'fcurves'):
        # Blender 5 layered actions
        slot = act.slots.new('OBJECT', obj.name)
        layer = act.layers.new('Layer')
        strip = layer.strips.new(type='KEYFRAME')
        bag = strip.channelbag(slot, ensure=True)
        obj.animation_data.action = act
        obj.animation_data.action_slot = slot

        def fcurve_of(path, idx, group):
            return bag.fcurves.new(path, index=idx)
    else:
        obj.animation_data.action = act

        def fcurve_of(path, idx, group):
            return act.fcurves.new(path, index=idx, action_group=group)
    return act, fcurve_of


def apply_motion(arm_obj, data, name, loop=True):
    """Bake a G2A onto the armature as a new action. Returns the action."""
    a = g2a.G2A(data)
    arm = arm_obj.data
    act, fcurve_of = _new_action(arm_obj, name)
    nframes = a.frame_count
    frames = np.arange(nframes, dtype=np.float32)
    for pb in arm_obj.pose.bones:
        pb.rotation_mode = 'QUATERNION'
    for b in arm.bones:
        gid = b.get('mua3_gid')
        if gid is None or gid not in a.tracks or 'mua3_local' not in b:
            continue
        loc = list(b['mua3_local'])
        bt, bq, bs = loc[0:3], loc[3:7], loc[7:10]
        bind_inv = np.linalg.inv(_np_local(bt, bq, bs))
        kb = F @ K if b.get('mua3_flip') else K
        kb_inv = np.linalg.inv(kb)
        tr = a.tracks[gid]
        locs = np.zeros((nframes, 3))
        rots = np.zeros((nframes, 4))
        scls = np.zeros((nframes, 3))
        prev = None
        for f in range(nframes):
            t = a.sample(gid, g2a.TRANS, f) if g2a.TRANS in tr else bt
            r = a.sample(gid, g2a.ROT, f)
            q = g2a.expmap_quat(r) if r is not None else bq
            s = a.sample(gid, g2a.SCALE, f) if g2a.SCALE in tr else bs
            basis = kb_inv @ bind_inv @ _np_local(t, q, s) @ kb
            mb = Matrix(basis.tolist())
            lv, rq, sv = mb.decompose()
            if prev is not None and prev.dot(rq) < 0:
                rq.negate()
            prev = rq
            locs[f] = lv
            rots[f] = (rq.w, rq.x, rq.y, rq.z)
            scls[f] = sv
        base = 'pose.bones["%s"].' % b.name
        for prop, arr in (('location', locs), ('rotation_quaternion', rots), ('scale', scls)):
            for i in range(arr.shape[1]):
                fc = fcurve_of(base + prop, i, b.name)
                fc.keyframe_points.add(nframes)
                co = np.empty(nframes * 2, np.float32)
                co[0::2] = frames
                co[1::2] = arr[:, i]
                fc.keyframe_points.foreach_set('co', co)
                fc.keyframe_points.foreach_set('interpolation', np.full(nframes, 1, np.int32))  # LINEAR
                fc.update()
    act['mua3_fps'] = a.fps
    act['mua3_frames'] = nframes
    act.use_frame_range = True
    act.frame_range = (0, max(1, nframes - 1))
    act.use_cyclic = loop
    act.use_fake_user = True
    return act


def play_slot(context, arm_obj, pack_path, slot):
    ents = read_pack(pack_path)
    data = ents[slot]
    if not data or data[:4] != b'_A2G':
        raise ValueError('slot %d is empty' % slot)
    a = g2a.G2A(data)
    nm = '%s %s' % (arm_obj.get('mua3_id', arm_obj.name), SLOT_NAMES.get(slot, 'slot %d' % slot))
    act = apply_motion(arm_obj, data, nm)
    sc = context.scene
    sc.render.fps = int(round(a.fps))
    sc.frame_start = 0
    sc.frame_end = a.frame_count - 1
    sc.frame_set(0)
    return act
