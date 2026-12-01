"""Mod folders in the game's mods\\ folder, mods\\order.txt, and .mua3mod files.

A Mod Maker mod is an ordinary mod folder (docs/mods.md):
    mods\\<Mod name>\\romfs\\...         the changed game files
    mods\\<Mod name>\\modmaker.txt       manifest, key=value lines (id, name, version, author, ...)
A .mua3mod file is a zip of that folder ("<Mod name>/modmaker.txt", "<Mod name>/romfs/..."), so it also works when
unzipped into mods\\ by hand.
"""
import os
import shutil
import zipfile

from . import build
from . import project as projmod

MANIFEST = 'modmaker.txt'
SUFFIX = '.mua3mod'


def manifest_text(proj):
    lines = ['# Made with the MUA3 Mod Maker. Edit the project (.mua3proj), not these files.']
    for k, v in (('id', proj.id), ('name', proj.name), ('version', proj.version), ('author', proj.author),
                 ('made_with', projmod.MADE_WITH), ('base', '4.0.1'), ('target', proj.target),
                 ('description', proj.description.replace('\n', ' '))):
        lines.append('%s=%s' % (k, v))
    return '\n'.join(lines) + '\n'


def read_manifest(folder):
    p = os.path.join(folder, MANIFEST)
    d = {}
    if os.path.isfile(p):
        with open(p, encoding='utf-8') as f:
            for line in f:
                if '=' in line and not line.startswith('#'):
                    k, v = line.rstrip('\n').split('=', 1)
                    d[k.strip()] = v
    return d


def mod_folder(game, proj):
    return os.path.join(game.mods, projmod.safe_folder(proj.name))


class InstallError(Exception):
    pass


def _check_ours(folder, mod_id):
    if os.path.exists(folder):
        m = read_manifest(folder)
        if m.get('id') != mod_id:
            raise InstallError('mods\\%s already exists and is not this mod. Rename the mod or remove that folder.'
                               % os.path.basename(folder))


def write_mod(files, manifest, folder):
    """Writes a mod folder: removes what an earlier build of the same mod left, then writes `files`."""
    romfs = os.path.join(folder, 'romfs')
    if os.path.isdir(romfs):
        shutil.rmtree(romfs)
    for rel, data in files.items():
        p = os.path.join(romfs, rel.replace('/', os.sep))
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, 'wb') as f:
            f.write(data)
    with open(os.path.join(folder, MANIFEST), 'w', encoding='utf-8', newline='\n') as f:
        f.write(manifest)


def add_to_order(game, folder_name, enabled=True):
    """Lists the mod in mods\\order.txt (at the bottom) or turns it on there. The game adds new folders itself,
    so a missing order.txt is left for the game to make."""
    p = os.path.join(game.mods, 'order.txt')
    if not os.path.isfile(p):
        return
    with open(p, encoding='utf-8-sig') as f:
        lines = f.read().splitlines()
    want = ('' if enabled else '-') + folder_name
    for i, line in enumerate(lines):
        name = line.strip()
        if name.lstrip('-').strip().lower() == folder_name.lower():
            if name != want:
                lines[i] = want
                break
            return
    else:
        lines.append(want)
    with open(p, 'w', encoding='utf-8', newline='\r\n') as f:
        f.write('\n'.join(lines) + '\n')


def install(proj, db):
    """Builds the project into mods\\<name>; returns (folder, files written)."""
    game = db.game
    folder = mod_folder(game, proj)
    _check_ours(folder, proj.id)
    files = build.build_files(proj, db)
    os.makedirs(folder, exist_ok=True)
    write_mod(files, manifest_text(proj), folder)
    add_to_order(game, os.path.basename(folder))
    return folder, files


def export(proj, db, path):
    """Writes a .mua3mod file."""
    files = build.build_files(proj, db)
    top = projmod.safe_folder(proj.name)
    with zipfile.ZipFile(path, 'w', zipfile.ZIP_DEFLATED) as z:
        z.writestr(top + '/' + MANIFEST, manifest_text(proj))
        for rel, data in sorted(files.items()):
            z.writestr(top + '/romfs/' + rel, data)
    return files


def install_file(game, path):
    """Installs a .mua3mod file into mods\\. Returns the folder."""
    with zipfile.ZipFile(path) as z:
        names = [i for i in z.infolist() if not i.is_dir()]
        tops = set()
        for i in names:
            n = i.filename.replace('\\', '/')
            parts = n.split('/')
            if n.startswith('/') or ':' in parts[0] or '..' in parts or i.flag_bits & 0x1:
                raise InstallError('unsafe or encrypted entry in the mod file: %s' % i.filename)
            tops.add(parts[0])
        if len(tops) != 1:
            raise InstallError('a .mua3mod holds exactly one mod folder')
        top = tops.pop()
        if projmod.safe_folder(top) != top:
            raise InstallError('bad mod folder name in the file: %s' % top)
        man = {}
        if top + '/' + MANIFEST in z.namelist():
            for line in z.read(top + '/' + MANIFEST).decode('utf-8').splitlines():
                if '=' in line and not line.startswith('#'):
                    k, v = line.split('=', 1)
                    man[k.strip()] = v
        folder = os.path.join(game.mods, top)
        _check_ours(folder, man.get('id'))
        if os.path.isdir(folder):
            shutil.rmtree(folder)
        for i in names:
            dest = os.path.join(game.mods, *i.filename.replace('\\', '/').split('/'))
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            with z.open(i) as src, open(dest, 'wb') as dst:
                shutil.copyfileobj(src, dst)
    add_to_order(game, top)
    return folder
