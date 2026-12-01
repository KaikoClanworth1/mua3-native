"""Turning a project into game files (base + edits), and the mod doctor's checks."""
from mua3_formats import hash_table, mes

from . import project as projmod
from . import textdb


def build_files(proj, db):
    """{romfs relative path: bytes} for every file the project changes."""
    out = {}
    for group, ed in sorted(proj.text.items()):
        g = db.group(group)
        edits = ed.get('edit', {})
        adds = ed.get('add', [])
        for L in textdb.LANGS:
            rel = textdb.mes_rel(group, L)
            if not db.game.exists(rel):
                continue
            strings = list(g.strings[L])
            changed = False
            for key, langs in edits.items():
                i = int(key) - 1
                if L in langs and 0 <= i < len(strings) and strings[i] != langs[L]:
                    strings[i] = langs[L]
                    changed = True
            for a in adds:
                t = a['text']
                strings.append(t.get(L) or t.get('eng') or next(iter(t.values()), ''))
                changed = True
            if changed:
                out[rel] = mes.write_lang(L, strings)
        if adds:
            out[textdb.hash_rel(group)] = hash_table.write(list(g.records) + [a['hash'] for a in adds])
    if proj.icons:
        out.update(build_icons(proj, db.game))
    return out


def build_icons(proj, game):
    import io
    from PIL import Image
    from mua3_formats import kslt
    from . import texcodec
    out = {}
    for rel, texs in sorted(proj.icons.items()):
        k = kslt.Kslt(game.read(rel))
        for name in texs:
            t = k.find(name)
            if t is None or t.kind is None:
                raise ValueError('%s has no editable texture %s' % (rel, name))
            img = Image.open(io.BytesIO(proj.icon_png(rel, name)))
            if img.size != (t.width, t.height):
                img = texcodec.fit(img, t.width, t.height)
            k.replace(t, texcodec.encode(t.kind, img, t.width, t.height))
        out[rel] = k.write()
    return out


# --- mod doctor ---------------------------------------------------------------------------------------------
RED, YELLOW = 'red', 'yellow'


class Problem:
    def __init__(self, level, text, where=None):
        self.level, self.text, self.where = level, text, where  # where: (group, index) or None

    def __repr__(self):
        return '%s: %s' % (self.level, self.text)


def check(proj, db):
    probs = []
    if not proj.name.strip():
        probs.append(Problem(RED, 'The mod has no name.'))
    for rel, digest in proj.base.items():
        if db.game.exists(rel) and projmod.sha1(db.game.read(rel)) != digest:
            probs.append(Problem(YELLOW, '%s is not the file this project was made on (another game version, or '
                                         'the game files changed). Check the edits still fit.' % rel))
    for group, ed in sorted(proj.text.items()):
        if group not in db.names:
            probs.append(Problem(RED, 'Text group "%s" is not in this game.' % group))
            continue
        g = db.group(group)
        for key, langs in ed.get('edit', {}).items():
            i = int(key) - 1
            if not 0 <= i < g.count:
                probs.append(Problem(RED, '%s #%s: the game has no such string.' % (group, key), (group, i)))
                continue
            for L, s in langs.items():
                base = g.text(i, L)
                if codes(base) != codes(s):
                    probs.append(Problem(YELLOW, '%s #%s (%s): the codes changed (%s -> %s). The game fills these in; '
                                                 'a missing or extra one can show garbage or crash.'
                                         % (group, key, L, ' '.join(codes(base)) or 'none',
                                            ' '.join(codes(s)) or 'none'), (group, i)))
                if base and not s.strip():
                    probs.append(Problem(YELLOW, '%s #%s (%s) is now empty.' % (group, key, L), (group, i)))
        for a in ed.get('add', []):
            missing = [L for L in textdb.LANGS if not a['text'].get(L)]
            if 'eng' in missing:
                probs.append(Problem(RED, '%s: a new string has no English text.' % group))
            elif missing:
                probs.append(Problem(YELLOW, '%s: a new string has no %s text; English is used there.'
                                     % (group, ', '.join(missing))))
    for rel, texs in sorted(proj.icons.items()):
        if not db.game.exists(rel):
            probs.append(Problem(RED, '%s is not in this game.' % rel))
            continue
        from mua3_formats import kslt
        try:
            k = kslt.Kslt(db.game.read(rel))
        except ValueError as ex:
            probs.append(Problem(RED, '%s: %s' % (rel, ex)))
            continue
        for name in texs:
            t = k.find(name)
            if t is None or t.kind is None:
                probs.append(Problem(RED, '%s has no editable texture "%s".' % (rel, name)))
    return probs


codes = textdb.codes
