"""The N-panel: View3D sidebar > MUA3, with tabs Characters / Animation / Maps / Export."""
import bpy

from . import catalog, prefs

CHAR_GROUPS = [('ALL', 'All', 'Every model')] + [(g, l, '') for g, l in catalog.GROUP_LABELS]

MAP_GROUPS = [
    ('terrain', 'Terrain', "The ground (the stage's terrain mesh)", 'MESH_GRID'),
    ('geometry', 'Geometry', 'The map\'s static meshes', 'MESH_CUBE'),
    ('collision', 'Collision', 'Collision meshes (shown as wireframe)', 'MOD_PHYSICS'),
    ('breakables', 'Breakables', 'Objects the player can break', 'MOD_EXPLODE'),
    ('gadgets', 'Gadgets', 'Interactive stage objects (doors, switches, turrets ...)', 'TOOL_SETTINGS'),
    ('props', 'Other objects', 'Placed props and decorations', 'OBJECT_DATA'),
]


def _light_zone_changed(self, context):
    from .import_map import set_light_zone
    for c in bpy.data.collections:
        st = c.get('mua3_stage')
        if st:
            set_light_zone(st, self.light_zone)


class MUA3_Settings(bpy.types.PropertyGroup):
    tab: bpy.props.EnumProperty(items=[
        ('CHAR', 'Characters', 'Import characters', 'ARMATURE_DATA', 0),
        ('ANIM', 'Animation', 'Play the game\'s motions', 'PLAY', 1),
        ('MAP', 'Maps', 'Import maps', 'WORLD', 2),
        ('EXPORT', 'Export', 'Export a mod', 'EXPORT', 3),
    ], default='CHAR')
    char_group: bpy.props.EnumProperty(name='Show', items=CHAR_GROUPS, default='HERO')
    lod: bpy.props.IntProperty(name='Level of detail', min=0, max=4, default=0,
                               description='0 = full detail')
    all_parts: bpy.props.BoolProperty(name='Extra parts', default=True,
                                      description='Also import the model\'s alternate parts (hands, faces, eyes ...)')
    textures: bpy.props.BoolProperty(name='Textures', default=True)
    # maps
    map_geometry: bpy.props.BoolProperty(name='Geometry', default=True)
    map_terrain: bpy.props.BoolProperty(name='Terrain', default=True)
    map_lights: bpy.props.BoolProperty(name='Lights', default=True,
                                       description="The game's light set for each zone (sun, fill, rim lights)")
    light_zone: bpy.props.IntProperty(name='Lighting zone', min=0, max=63, default=1, update=_light_zone_changed,
                                      description='Use the lights of this zone (the game lights each zone its own way)')
    map_collision: bpy.props.BoolProperty(name='Collision', default=False)
    map_breakables: bpy.props.BoolProperty(name='Breakables', default=True)
    map_gadgets: bpy.props.BoolProperty(name='Gadgets', default=True)
    map_props: bpy.props.BoolProperty(name='Other objects', default=True)
    map_textures: bpy.props.BoolProperty(name='Textures', default=True)
    map_areas: bpy.props.StringProperty(name='Areas', default='',
                                        description='Area numbers to import, e.g. "0,2-5". Empty: all areas')
    # export
    mod_folder: bpy.props.StringProperty(name='Mods folder', subtype='DIR_PATH',
                                         description='The game\'s mods folder (next to mua3.exe)')
    mod_name: bpy.props.StringProperty(name='Mod name', default='My MUA3 mod')
    export_textures: bpy.props.BoolProperty(name='Edited textures', default=True,
                                            description='Also write the textures whose images you changed')
    export_target: bpy.props.StringProperty(name='Replace', default='',
                                            description='Model to replace (file id, e.g. 0001_IRON_MAN). '
                                                        'Empty: the model the rig was imported from')


class MUA3_UL_catalog(bpy.types.UIList):
    def draw_item(self, context, layout, data, item, icon, active_data, active_propname, index):
        ic = {'HERO': 'USER', 'VILLAIN': 'GHOST_ENABLED', 'ENEMY': 'COMMUNITY', 'DLC': 'FUND',
              'COSTUME': 'MOD_CLOTH', 'STAGE': 'WORLD'}.get(item.group, 'OBJECT_DATA')
        row = layout.row(align=True)
        row.label(text=item.name, icon=ic)
        sub = row.row()
        sub.alignment = 'RIGHT'
        sub.enabled = False
        sub.label(text=item.ident)

    def filter_items(self, context, data, propname):
        items = getattr(data, propname)
        grp = context.scene.mua3.char_group if propname == 'mua3_chars' else 'ALL'
        flt = self.filter_name.lower()
        flags = []
        for it in items:
            ok = (grp == 'ALL' or it.group == grp) and (not flt or flt in it.name.lower() or flt in it.ident.lower())
            flags.append(self.bitflag_filter_item if ok else 0)
        return flags, []


class MUA3_UL_slots(bpy.types.UIList):
    def draw_item(self, context, layout, data, item, icon, active_data, active_propname, index):
        from .import_anim import SLOT_NAMES
        layout.label(text=item.label, icon='ACTION' if item.slot in SLOT_NAMES else 'DOT')

    def filter_items(self, context, data, propname):
        items = getattr(data, propname)
        flt = self.filter_name.lower()
        return [self.bitflag_filter_item if (not flt or flt in it.label.lower()) else 0 for it in items], []


class MUA3_PT_main(bpy.types.Panel):
    bl_space_type = 'VIEW_3D'
    bl_region_type = 'UI'
    bl_category = 'MUA3'
    bl_label = 'Marvel Ultimate Alliance 3'

    def draw(self, context):
        lay = self.layout
        s = context.scene.mua3
        wm = context.window_manager
        root = prefs.romfs()
        if not prefs._romfs_ok(root):
            box = lay.box()
            box.label(text='Set the game RomFS folder:', icon='ERROR')
            p = prefs._prefs()
            if p is not None:
                box.prop(p, 'romfs', text='')
            box.label(text='(the folder with ACTION, DATA, STAGE, UI)')
            return
        row = lay.row()
        row.prop(s, 'tab', expand=True)
        if not len(wm.mua3_chars):
            lay.operator('mua3.refresh', icon='FILE_REFRESH', text='Load the game\'s lists')
            return
        getattr(self, 'draw_' + s.tab.lower())(context, lay, s, wm)

    def draw_char(self, context, lay, s, wm):
        row = lay.row(align=True)
        row.prop(s, 'char_group', text='')
        row.operator('mua3.refresh', icon='FILE_REFRESH', text='')
        lay.template_list('MUA3_UL_catalog', 'chars', wm, 'mua3_chars', wm, 'mua3_chars_index', rows=10)
        col = lay.column(align=True)
        row = col.row(align=True)
        row.prop(s, 'textures', toggle=True, icon='TEXTURE')
        row.prop(s, 'all_parts', toggle=True, icon='GROUP')
        col.prop(s, 'lod')
        sel = wm.mua3_chars[wm.mua3_chars_index].name if 0 <= wm.mua3_chars_index < len(wm.mua3_chars) else '-'
        lay.operator('mua3.import_character', icon='IMPORT', text='Import  %s' % sel)

    def draw_anim(self, context, lay, s, wm):
        from .ops import active_rig
        rig = active_rig(context)
        if rig is None:
            lay.label(text='Select an imported character', icon='INFO')
            return
        lay.label(text=rig.name, icon='ARMATURE_DATA')
        row = lay.row(align=True)
        op = row.operator('mua3.play_motion', text='Idle', icon='PLAY')
        op.slot = 0
        op = row.operator('mua3.play_motion', text='Attack 1', icon='PLAY')
        op.slot = 500
        row.operator('mua3.stop_motion', text='', icon='ARMATURE_DATA')
        if wm.mua3_slots_for != rig.name:
            lay.operator('mua3.refresh_slots', icon='FILE_REFRESH', text='List all motions')
            return
        lay.template_list('MUA3_UL_slots', 'slots', wm, 'mua3_slots', wm, 'mua3_slots_index', rows=8)
        lay.operator('mua3.play_motion', icon='PLAY', text='Play selected motion')
        if rig.animation_data and rig.animation_data.action:
            lay.label(text='Playing: %s' % rig.animation_data.action.name, icon='ACTION')

    def draw_map(self, context, lay, s, wm):
        lay.template_list('MUA3_UL_catalog', 'stages', wm, 'mua3_stages', wm, 'mua3_stages_index', rows=8)
        box = lay.box()
        box.label(text='Load:')
        grid = box.grid_flow(columns=2, align=True)
        for key, label, desc, icon in MAP_GROUPS:
            grid.prop(s, 'map_' + key, toggle=True, icon=icon)
        grid.prop(s, 'map_textures', toggle=True, icon='TEXTURE')
        grid.prop(s, 'map_lights', toggle=True, icon='LIGHT_SUN')
        box.prop(s, 'map_areas')
        sel = wm.mua3_stages[wm.mua3_stages_index].name if 0 <= wm.mua3_stages_index < len(wm.mua3_stages) else '-'
        lay.operator('mua3.import_map', icon='IMPORT', text='Import  %s' % sel)
        if any(c.get('mua3_stage') for c in bpy.data.collections):
            box = lay.box()
            box.label(text='Show / hide in the scene:')
            row = box.row(align=True)
            for key, label, desc, icon in MAP_GROUPS:
                op = row.operator('mua3.toggle_group', text='', icon=icon)
                op.group = key
            if any(c.get('mua3_light_zone') is not None for c in bpy.data.collections):
                box.prop(s, 'light_zone', icon='LIGHT_SUN')

    def draw_export(self, context, lay, s, wm):
        from .ops import active_rig
        rig = active_rig(context)
        if rig is None:
            lay.label(text='Select an imported character', icon='INFO')
        else:
            lay.label(text='%s  (%s)' % (rig.name, rig.get('mua3_id', '?')), icon='ARMATURE_DATA')
        lay.prop(s, 'mod_folder')
        lay.prop(s, 'mod_name')
        lay.prop(s, 'export_target')
        lay.prop(s, 'export_textures')
        col = lay.column()
        col.enabled = rig is not None
        col.operator('mua3.export_mod', icon='EXPORT')
        box = lay.box()
        box.label(text='Writes mods\\<Mod name>\\romfs\\ACTION\\MODEL\\...', icon='INFO')
        box.label(text='Keep each mesh\'s material; new meshes take a material')
        box.label(text='from an imported mesh. Restart the game to load it.')


classes = (MUA3_Settings, MUA3_UL_catalog, MUA3_UL_slots, MUA3_PT_main)
