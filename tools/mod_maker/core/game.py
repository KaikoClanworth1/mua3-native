"""The game install the Mod Maker works with: mua3.exe, its game\\romfs (read only) and its mods folder."""
import os
import sys

ROMFS_REL = os.path.join('game', 'romfs')


def is_install(folder):
    return bool(folder) and os.path.isdir(os.path.join(folder, ROMFS_REL)) and \
        os.path.isdir(os.path.join(folder, ROMFS_REL, 'UI', 'string'))


def guess_install(remembered=None):
    """The install to open without asking: the one remembered, the folder the tool runs from, or its parents
    (the released exe sits next to mua3.exe)."""
    cands = [remembered]
    here = os.path.dirname(os.path.abspath(sys.executable if getattr(sys, 'frozen', False) else __file__))
    for _ in range(6):
        cands.append(here)
        cands.append(os.path.join(here, 'GameFiles'))
        here = os.path.dirname(here)
    for c in cands:
        if is_install(c):
            return os.path.abspath(c)
    return None


class Game:
    def __init__(self, folder):
        if not is_install(folder):
            raise ValueError('%s has no game\\romfs folder' % folder)
        self.folder = os.path.abspath(folder)
        self.romfs = os.path.join(self.folder, ROMFS_REL)
        self.mods = os.path.join(self.folder, 'mods')
        self.exe = os.path.join(self.folder, 'mua3.exe')

    def path(self, rel):
        return os.path.join(self.romfs, rel.replace('/', os.sep))

    def read(self, rel):
        with open(self.path(rel), 'rb') as f:
            return f.read()

    def exists(self, rel):
        return os.path.isfile(self.path(rel))
