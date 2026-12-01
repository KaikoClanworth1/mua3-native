"""The game's text, by group (UI\\string\\mes_<group>_<lang>.bin + hash_table\\hash_table_<group>.bin)."""
import os
import re

from mua3_formats import hash_table, mes

LANGS = ('eng', 'fra', 'ger', 'ita', 'esp', 'jpn', 'kor', 'chn', 'smp')  # display order
STRING_DIR = 'UI/string'

# printf-style codes and the game's tags (button icons such as ^00~A_BTN~), which translations must keep
CODE_RE = re.compile(r'%%|%[-+ #0]*\d*(?:\.\d+)?[sdifxXcu]|\^[0-9A-Fa-f]{2}~[^~\n]{0,40}~|#arg\d+#'
                     r'|<[^<>\n]{1,40}>|\{[^{}\n]{1,40}\}')


def mes_rel(group, lang):
    return '%s/mes_%s_%s.bin' % (STRING_DIR, group, lang)


def hash_rel(group):
    return '%s/hash_table/hash_table_%s.bin' % (STRING_DIR, group)


def group_category(g):
    if g.startswith('CV_'):
        return 'Voice lines'
    if re.match(r'ST\d{3}_', g):
        return 'Stages'
    if 'Mission' in g or g in ('Danger_Room',):
        return 'Missions'
    if g.startswith('Movie'):
        return 'Movies'
    return 'Game'


def codes(s):
    return sorted(CODE_RE.findall(s))


class Group:
    """One group's base text: strings[lang][i] and hashes[i] for string number i + 1."""

    def __init__(self, game, name):
        self.name = name
        self.strings = {}
        for L in LANGS:
            rel = mes_rel(name, L)
            self.strings[L] = mes.read_lang(game.read(rel), L) if game.exists(rel) else []
        self.records = hash_table.read_records(game.read(hash_rel(name))) if game.exists(hash_rel(name)) else []
        self.count = max(len(s) for s in self.strings.values())

    @property
    def hashes(self):
        return [h for h, _ in self.records]

    def text(self, i, lang):
        s = self.strings.get(lang, [])
        return s[i] if i < len(s) else ''


class TextDB:
    def __init__(self, game):
        self.game = game
        sdir = game.path(STRING_DIR)
        names = set()
        for f in os.listdir(sdir):
            m = re.match(r'mes_(.+)_(\w{3})\.bin$', f)
            if m and m.group(2) in LANGS:
                names.add(m.group(1))
        self.names = sorted(names, key=lambda g: (group_category(g) != 'Game', group_category(g), g.lower()))
        self._groups = {}
        self._taken = None

    def group(self, name):
        g = self._groups.get(name)
        if g is None:
            g = self._groups[name] = Group(self.game, name)
        return g

    def all_hashes(self):
        """Every string hash in use, in every group (for picking new ones)."""
        if self._taken is None:
            taken = set()
            hdir = self.game.path(STRING_DIR + '/hash_table')
            for f in os.listdir(hdir):
                if f.endswith('.bin'):
                    with open(os.path.join(hdir, f), 'rb') as fh:
                        taken.update(hash_table.read(fh.read()))
            self._taken = taken
        return self._taken

    def find_hash(self, h):
        """(group, index) of a hash, or None."""
        for name in self.names:
            g = self.group(name)
            if h in g.hashes:
                return name, g.hashes.index(h)
        return None
