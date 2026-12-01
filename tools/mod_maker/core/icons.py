"""The game's UI textures (.kslt files under UI\\screenlayout), grouped for the icon editor."""
import os
import re

from mua3_formats import kslt

from .textdb import LANGS

SCREENLAYOUT = 'UI/screenlayout'

# folder -> category, first match wins
CATEGORIES = [
    ('Hero icons', r'^80_chara_icon$'),
    ('Ability icons', r'^80_skill_icon$|^80_abilities_icon$'),
    ('Dialogue portraits', r'^80_chara_msg_icon$'),
    ('Hero art', r'^81_.*chara_still|^81_Important_msg_still$'),
    ('Gallery', r'^81_gallery'),
    ('Other icons', r'^80_'),
    ('Menus and HUD', r'.'),
]
LANG_RE = re.compile(r'^(.*)_(%s)(\.ext)?\.kslt$' % '|'.join(LANGS))


def category(folder):
    for cat, pat in CATEGORIES:
        if re.search(pat, folder):
            return cat
    return 'Menus and HUD'


class TexRef:
    """One texture: the .kslt file (romfs path) and the texture's name in it."""
    __slots__ = ('rel', 'name', 'kind', 'width', 'height', 'lang')

    def __init__(self, rel, t, lang):
        self.rel, self.name, self.kind, self.width, self.height, self.lang = \
            rel, t.name, t.kind, t.width, t.height, lang


class IconDB:
    def __init__(self, game):
        self.game = game
        root = game.path(SCREENLAYOUT)
        self.folders = sorted(d for d in os.listdir(root) if os.path.isdir(os.path.join(root, d)))
        self._cache = {}

    def categories(self):
        out = {}
        for f in self.folders:
            out.setdefault(category(f), []).append(f)
        return [(c, out[c]) for c, _ in CATEGORIES if c in out]

    def files(self, folder):
        d = self.game.path(SCREENLAYOUT + '/' + folder)
        return sorted('%s/%s/%s' % (SCREENLAYOUT, folder, f) for f in os.listdir(d) if f.endswith('.kslt'))

    def kslt(self, rel):
        k = self._cache.get(rel)
        if k is None:
            k = self._cache[rel] = kslt.Kslt(self.game.read(rel))
        return k

    def textures(self, folder, all_langs=False):
        """TexRefs of a folder. Without all_langs, language copies (x_fra.kslt, ...) are left out when an
        English copy exists: an edit is offered for every language at once."""
        out = []
        files = self.files(folder)
        names = set(files)
        for rel in files:
            m = LANG_RE.match(os.path.basename(rel))
            lang = m.group(2) if m else None
            if lang and lang != 'eng' and not all_langs:
                eng = rel[:rel.rfind('/') + 1] + '%s_eng%s.kslt' % (m.group(1), m.group(3) or '')
                if eng in names:
                    continue
            for t in self.kslt(rel).textures:
                out.append(TexRef(rel, t, lang))
        return out

    def language_copies(self, ref):
        """The same texture in the other languages' files (same name and size), for 'all languages'."""
        m = LANG_RE.match(os.path.basename(ref.rel))
        if not m:
            return []
        folder = ref.rel[:ref.rel.rfind('/') + 1]
        out = []
        for L in LANGS:
            rel = folder + '%s_%s%s.kslt' % (m.group(1), L, m.group(3) or '')
            if rel == ref.rel or not self.game.exists(rel):
                continue
            t = self.kslt(rel).find(ref.name)
            if t is not None and (t.width, t.height, t.kind) == (ref.width, ref.height, ref.kind):
                out.append(TexRef(rel, t, L))
        return out

    def pixels(self, ref):
        k = self.kslt(ref.rel)
        return k.pixels(k.find(ref.name))
