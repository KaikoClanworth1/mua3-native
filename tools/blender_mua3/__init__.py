"""Marvel Ultimate Alliance 3 tools for Blender: import characters (rig, skin, materials, textures) and maps,
play the game's motions, and export characters as mod files for the game's mods folder."""

bl_info = {
    'name': 'MUA3 Tools (Marvel Ultimate Alliance 3)',
    'author': 'MUA3 native port contributors',
    'version': (1, 0, 0),
    'blender': (4, 2, 0),
    'location': 'View3D > Sidebar (N) > MUA3',
    'description': 'Import MUA3 characters and maps, play their motions, export character mods',
    'category': 'Import-Export',
}

import bpy

from . import ops, prefs, ui

_classes = prefs.classes + ops.classes + ui.classes


def register():
    for c in _classes:
        bpy.utils.register_class(c)
    bpy.types.Scene.mua3 = bpy.props.PointerProperty(type=ui.MUA3_Settings)
    wm = bpy.types.WindowManager
    wm.mua3_chars = bpy.props.CollectionProperty(type=ops.MUA3_CatalogItem)
    wm.mua3_chars_index = bpy.props.IntProperty()
    wm.mua3_stages = bpy.props.CollectionProperty(type=ops.MUA3_CatalogItem)
    wm.mua3_stages_index = bpy.props.IntProperty()
    wm.mua3_slots = bpy.props.CollectionProperty(type=ops.MUA3_SlotItem)
    wm.mua3_slots_index = bpy.props.IntProperty()
    wm.mua3_slots_for = bpy.props.StringProperty()


def unregister():
    wm = bpy.types.WindowManager
    for p in ('mua3_chars', 'mua3_chars_index', 'mua3_stages', 'mua3_stages_index', 'mua3_slots',
              'mua3_slots_index', 'mua3_slots_for'):
        if hasattr(wm, p):
            delattr(wm, p)
    del bpy.types.Scene.mua3
    for c in reversed(_classes):
        bpy.utils.unregister_class(c)
