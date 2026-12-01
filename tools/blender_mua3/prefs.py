"""Add-on preferences: where the game's RomFS is, where decoded textures are cached, text language."""
import os
import tempfile

import bpy

from . import catalog

PKG = __package__


def _prefs():
    try:
        return bpy.context.preferences.addons[PKG].preferences
    except (KeyError, AttributeError):
        return None


def romfs():
    env = os.environ.get('MUA3_ROMFS')
    if env:
        return env
    p = _prefs()
    return bpy.path.abspath(p.romfs) if p and p.romfs else ''


def cache_dir():
    env = os.environ.get('MUA3_BLENDER_CACHE')
    if env:
        return env
    p = _prefs()
    if p and p.cache:
        return bpy.path.abspath(p.cache)
    try:
        return bpy.utils.extension_path_user(PKG, path='texture_cache', create=True)
    except (AttributeError, ValueError, RuntimeError):
        return os.path.join(tempfile.gettempdir(), 'mua3_blender_cache')


def language():
    p = _prefs()
    return p.language if p else 'eng'


def _romfs_ok(path):
    return bool(path) and os.path.isdir(os.path.join(path, 'ACTION', 'MODEL'))


class MUA3_Preferences(bpy.types.AddonPreferences):
    bl_idname = PKG

    romfs: bpy.props.StringProperty(
        name='Game RomFS folder', subtype='DIR_PATH',
        description='The extracted game RomFS: the folder that holds ACTION, DATA, STAGE, UI ...')
    cache: bpy.props.StringProperty(
        name='Texture cache', subtype='DIR_PATH',
        description='Where decoded textures (DDS) are written. Empty: the add-on\'s own user folder')
    language: bpy.props.EnumProperty(name='Name language', items=catalog.LANGS, default='eng')

    def draw(self, context):
        col = self.layout.column()
        col.prop(self, 'romfs')
        if self.romfs and not _romfs_ok(bpy.path.abspath(self.romfs)):
            col.label(text='No ACTION\\MODEL folder there: pick the folder that holds ACTION, DATA, STAGE',
                      icon='ERROR')
        col.prop(self, 'cache')
        col.prop(self, 'language')


classes = (MUA3_Preferences,)
