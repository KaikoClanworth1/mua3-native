"""Operators: refresh the catalog, import characters/maps, play motions, export mods."""
import os
import time

import bpy

from . import catalog, prefs

_char_entries = {}
_stage_entries = {}


# ---------------------------------------------------------------------------------------------------------------
# catalog state (window manager collections drive the UI lists)

class MUA3_CatalogItem(bpy.types.PropertyGroup):
    ident: bpy.props.StringProperty()
    group: bpy.props.StringProperty()
    label: bpy.props.StringProperty()


class MUA3_SlotItem(bpy.types.PropertyGroup):
    slot: bpy.props.IntProperty()
    frames: bpy.props.IntProperty()
    label: bpy.props.StringProperty()


def refresh_catalog(context):
    wm = context.window_manager
    root = prefs.romfs()
    wm.mua3_chars.clear()
    wm.mua3_stages.clear()
    _char_entries.clear()
    _stage_entries.clear()
    if not root:
        return 'Set the game RomFS folder first (MUA3 tab > Setup, or the add-on preferences)'
    order = {g: i for i, (g, _) in enumerate(catalog.GROUP_LABELS)}
    ents = catalog.scan_characters(root, prefs.language())
    ents.sort(key=lambda e: (order.get(e.group, 99), e.name.lower()))
    for e in ents:
        it = wm.mua3_chars.add()
        it.name = e.name
        it.ident = e.id
        it.group = e.group
        it.label = '%s   [%s]' % (e.name, e.id)
        _char_entries[e.id] = e
    for s in catalog.scan_stages(root):
        it = wm.mua3_stages.add()
        it.name = s.name
        it.ident = s.id
        it.group = 'STAGE'
        it.label = s.name
        _stage_entries[s.id] = s
    return None


def char_entry(context, ident):
    if not _char_entries:
        refresh_catalog(context)
    return _char_entries.get(ident)


def stage_entry(context, ident):
    if not _stage_entries:
        refresh_catalog(context)
    return _stage_entries.get(ident)


def active_rig(context):
    o = context.active_object
    if o is None:
        return None
    if o.type != 'ARMATURE' and o.parent is not None and o.parent.type == 'ARMATURE':
        o = o.parent
    if o.type == 'ARMATURE' and o.get('mua3_kind') == 'character':
        return o
    return None


def refresh_slots(context, rig):
    from . import import_anim
    wm = context.window_manager
    wm.mua3_slots.clear()
    e = char_entry(context, rig.get('mua3_id', ''))
    if e is None:
        return 'This rig\'s character is not in the catalog'
    pack = catalog.find_motion(prefs.romfs(), e)
    if not pack:
        return 'No motion pack for %s' % e.name
    for slot, frames in import_anim.list_slots(pack):
        it = wm.mua3_slots.add()
        it.slot = slot
        it.frames = frames
        it.label = import_anim.slot_label(slot, frames)
        it.name = it.label
    wm.mua3_slots_for = rig.name
    return None


# ---------------------------------------------------------------------------------------------------------------

class MUA3_OT_refresh(bpy.types.Operator):
    bl_idname = 'mua3.refresh'
    bl_label = 'Refresh lists'
    bl_description = 'Read the character and map lists from the game folder'

    def execute(self, context):
        err = refresh_catalog(context)
        if err:
            self.report({'ERROR'}, err)
            return {'CANCELLED'}
        wm = context.window_manager
        self.report({'INFO'}, '%d models, %d maps' % (len(wm.mua3_chars), len(wm.mua3_stages)))
        return {'FINISHED'}


class MUA3_OT_import_character(bpy.types.Operator):
    bl_idname = 'mua3.import_character'
    bl_label = 'Import character'
    bl_description = 'Import the selected character with its rig, skin weights, materials and textures'
    bl_options = {'REGISTER', 'UNDO'}

    ident: bpy.props.StringProperty(options={'HIDDEN'})

    def execute(self, context):
        from . import import_character
        wm = context.window_manager
        ident = self.ident
        if not ident:
            if not (0 <= wm.mua3_chars_index < len(wm.mua3_chars)):
                self.report({'ERROR'}, 'Pick a character in the list')
                return {'CANCELLED'}
            ident = wm.mua3_chars[wm.mua3_chars_index].ident
        e = char_entry(context, ident)
        if e is None:
            self.report({'ERROR'}, 'Unknown model %s' % ident)
            return {'CANCELLED'}
        if context.object and context.object.mode != 'OBJECT':
            bpy.ops.object.mode_set(mode='OBJECT')
        t = time.time()
        s = context.scene.mua3
        try:
            arm = import_character.import_character(context, e, prefs.romfs(), lod=s.lod,
                                                    parts='ALL' if s.all_parts else 'MAIN',
                                                    with_textures=s.textures)
        except Exception as ex:  # report file problems to the user instead of a traceback
            self.report({'ERROR'}, 'Import failed: %s' % ex)
            raise
        if arm:
            for o in context.selected_objects:
                o.select_set(False)
            arm.select_set(True)
            context.view_layer.objects.active = arm
            refresh_slots(context, arm)
        self.report({'INFO'}, 'Imported %s in %.1f s' % (e.name, time.time() - t))
        return {'FINISHED'}


class MUA3_OT_refresh_slots(bpy.types.Operator):
    bl_idname = 'mua3.refresh_slots'
    bl_label = 'List motions'
    bl_description = 'List the motions of the active character'

    def execute(self, context):
        rig = active_rig(context)
        if rig is None:
            self.report({'ERROR'}, 'Select an imported MUA3 character')
            return {'CANCELLED'}
        err = refresh_slots(context, rig)
        if err:
            self.report({'ERROR'}, err)
            return {'CANCELLED'}
        return {'FINISHED'}


class MUA3_OT_play_motion(bpy.types.Operator):
    bl_idname = 'mua3.play_motion'
    bl_label = 'Play motion'
    bl_description = 'Load a motion from the game onto the active character and play it'
    bl_options = {'REGISTER', 'UNDO'}

    slot: bpy.props.IntProperty(default=-1, options={'HIDDEN'})
    play: bpy.props.BoolProperty(default=True, options={'HIDDEN'})

    def execute(self, context):
        from . import import_anim
        rig = active_rig(context)
        if rig is None:
            self.report({'ERROR'}, 'Select an imported MUA3 character')
            return {'CANCELLED'}
        wm = context.window_manager
        slot = self.slot
        if slot < 0:
            if wm.mua3_slots_for != rig.name or not len(wm.mua3_slots):
                refresh_slots(context, rig)
            if not (0 <= wm.mua3_slots_index < len(wm.mua3_slots)):
                self.report({'ERROR'}, 'Pick a motion in the list')
                return {'CANCELLED'}
            slot = wm.mua3_slots[wm.mua3_slots_index].slot
        e = char_entry(context, rig.get('mua3_id', ''))
        pack = catalog.find_motion(prefs.romfs(), e) if e else ''
        if not pack:
            self.report({'ERROR'}, 'No motion pack for this character')
            return {'CANCELLED'}
        try:
            import_anim.play_slot(context, rig, pack, slot)
        except ValueError as ex:
            self.report({'ERROR'}, str(ex))
            return {'CANCELLED'}
        if self.play and context.screen and not context.screen.is_animation_playing:
            bpy.ops.screen.animation_play()
        return {'FINISHED'}


class MUA3_OT_stop_motion(bpy.types.Operator):
    bl_idname = 'mua3.stop_motion'
    bl_label = 'Rest pose'
    bl_description = 'Stop playback and put the character back in its bind pose'
    bl_options = {'REGISTER', 'UNDO'}

    def execute(self, context):
        rig = active_rig(context)
        if context.screen and context.screen.is_animation_playing:
            bpy.ops.screen.animation_cancel(restore_frame=False)
        if rig is not None:
            if rig.animation_data:
                rig.animation_data.action = None
            for pb in rig.pose.bones:
                pb.matrix_basis.identity()
        return {'FINISHED'}


class MUA3_OT_import_map(bpy.types.Operator):
    bl_idname = 'mua3.import_map'
    bl_label = 'Import map'
    bl_description = 'Import the selected map with the chosen object groups'
    bl_options = {'REGISTER', 'UNDO'}

    def execute(self, context):
        from . import import_map
        wm = context.window_manager
        if not (0 <= wm.mua3_stages_index < len(wm.mua3_stages)):
            self.report({'ERROR'}, 'Pick a map in the list')
            return {'CANCELLED'}
        e = stage_entry(context, wm.mua3_stages[wm.mua3_stages_index].ident)
        if context.object and context.object.mode != 'OBJECT':
            bpy.ops.object.mode_set(mode='OBJECT')
        t = time.time()
        try:
            n = import_map.import_stage(context, e, prefs.romfs(), context.scene.mua3)
        except Exception as ex:
            self.report({'ERROR'}, 'Import failed: %s' % ex)
            raise
        self.report({'INFO'}, 'Imported %s: %d objects in %.1f s' % (e.name, n, time.time() - t))
        return {'FINISHED'}


class MUA3_OT_toggle_group(bpy.types.Operator):
    bl_idname = 'mua3.toggle_group'
    bl_label = 'Show/hide'
    bl_description = 'Show or hide this object group of the imported maps'

    group: bpy.props.StringProperty()

    def execute(self, context):
        hide = None
        for c in bpy.data.collections:          # terrain, collision: whole collections
            if c.get('mua3_group') == self.group:
                lc = _layer_coll(context.view_layer.layer_collection, c)
                if lc is not None:
                    if hide is None:
                        hide = not lc.hide_viewport
                    lc.hide_viewport = hide
        for o in bpy.data.objects:              # map objects: their own flag (the collections are the zones)
            if o.get('mua3_group') == self.group:
                if hide is None:
                    hide = not o.hide_viewport
                o.hide_viewport = hide
                o.hide_render = hide
        return {'FINISHED'}


def _layer_coll(lc, coll):
    if lc.collection == coll:
        return lc
    for ch in lc.children:
        r = _layer_coll(ch, coll)
        if r is not None:
            return r
    return None


class MUA3_OT_export_mod(bpy.types.Operator):
    bl_idname = 'mua3.export_mod'
    bl_label = 'Export mod'
    bl_description = ('Write the active character as game files (model, and edited textures) into '
                      'mods\\<Mod name>\\romfs\\ACTION\\...')

    def execute(self, context):
        from . import export_character
        rig = active_rig(context)
        if rig is None:
            self.report({'ERROR'}, 'Select an imported MUA3 character (its rig or one of its meshes)')
            return {'CANCELLED'}
        s = context.scene.mua3
        if not s.mod_folder:
            self.report({'ERROR'}, 'Pick the game\'s mods folder')
            return {'CANCELLED'}
        try:
            files, warnings = export_character.export_mod(context, rig, bpy.path.abspath(s.mod_folder),
                                                          s.mod_name or 'My MUA3 mod', s.export_textures,
                                                          target=s.export_target)
        except export_character.ExportError as ex:
            self.report({'ERROR'}, str(ex))
            return {'CANCELLED'}
        for w in warnings[:8]:
            self.report({'WARNING'}, w)
        self.report({'INFO'}, 'Wrote %d file(s): %s' % (len(files), ', '.join(os.path.basename(f) for f in files)))
        return {'FINISHED'}


classes = (MUA3_CatalogItem, MUA3_SlotItem, MUA3_OT_refresh, MUA3_OT_import_character, MUA3_OT_refresh_slots,
           MUA3_OT_play_motion, MUA3_OT_stop_motion, MUA3_OT_import_map, MUA3_OT_toggle_group, MUA3_OT_export_mod)
