"""A Mod Maker project (.mua3proj, JSON): the mod's details and its edits to the game, never copies of game files.

    {
      "format": 1, "made_with": "...",
      "id": "my-mod", "name": "My Mod", "author": "", "version": "1.0", "description": "",
      "target": "switch" | "port",
      "base": {"UI/string/mes_Skill_eng.bin": "<sha1 of the base file the edits were made on>", ...},
      "text": {
        "<group>": {
          "edit": {"<string number, 1-based>": {"<lang>": "new text", ...}, ...},
          "add":  [{"hash": 532807729, "note": "...", "text": {"<lang>": "...", ...}}, ...]
        }
      },
      "icons": {
        "<romfs path of a .kslt>": {"<texture name>": {"png": "<base64 PNG at the texture's size>",
                                                       "source": "<file name the image came from>"}, ...}
      }
    }
"""
import base64
import hashlib
import json
import re

from . import textdb

FORMAT = 1
VERSION = '0.1'
MADE_WITH = 'MUA3 Mod Maker %s' % VERSION


def sha1(data):
    return hashlib.sha1(data).hexdigest()


def safe_id(name):
    s = re.sub(r'[^a-z0-9]+', '-', name.lower()).strip('-')
    return s[:60] or 'mod'


def safe_folder(name):
    s = re.sub(r'[<>:"/\\|?*\x00-\x1f]', '', name).strip().rstrip('.')
    return s[:80] or 'Mod'


class Project:
    def __init__(self):
        self.path = None
        self.id = 'new-mod'
        self.name = 'New Mod'
        self.author = ''
        self.version = '1.0'
        self.description = ''
        self.target = 'switch'
        self.base = {}
        self.text = {}
        self.icons = {}
        self.dirty = False

    # --- file
    @classmethod
    def load(cls, path):
        with open(path, encoding='utf-8') as f:
            d = json.load(f)
        if d.get('format', 0) > FORMAT:
            raise ValueError('made with a newer Mod Maker (format %s)' % d.get('format'))
        p = cls()
        p.path = path
        for k in ('id', 'name', 'author', 'version', 'description', 'target'):
            if k in d:
                setattr(p, k, d[k])
        p.base = dict(d.get('base', {}))
        p.text = d.get('text', {})
        p.icons = d.get('icons', {})
        return p

    def to_json(self):
        return {
            'format': FORMAT, 'made_with': MADE_WITH,
            'id': self.id, 'name': self.name, 'author': self.author, 'version': self.version,
            'description': self.description, 'target': self.target,
            'base': dict(sorted(self.base.items())), 'text': self.text,
            'icons': {k: self.icons[k] for k in sorted(self.icons)},
        }

    def save(self, path=None):
        path = path or self.path
        with open(path, 'w', encoding='utf-8', newline='\n') as f:
            json.dump(self.to_json(), f, ensure_ascii=False, indent=1)
            f.write('\n')
        self.path = path
        self.dirty = False

    # --- text edits
    def _group(self, group):
        return self.text.setdefault(group, {'edit': {}, 'add': []})

    def _note_base(self, db, group):
        for L in textdb.LANGS:
            rel = textdb.mes_rel(group, L)
            if rel not in self.base and db.game.exists(rel):
                self.base[rel] = sha1(db.game.read(rel))
        rel = textdb.hash_rel(group)
        if rel not in self.base and db.game.exists(rel):
            self.base[rel] = sha1(db.game.read(rel))

    def edited(self, group, index, lang):
        """The project's text for base string `index` (0-based), or None when unchanged."""
        return self.text.get(group, {}).get('edit', {}).get(str(index + 1), {}).get(lang)

    def set_text(self, db, group, index, lang, value):
        """Change base string `index` in `lang`; setting it back to the base text removes the edit."""
        g = db.group(group)
        base = g.text(index, lang)
        e = self._group(group)['edit']
        key = str(index + 1)
        if value == base:
            if key in e and lang in e[key]:
                del e[key][lang]
                if not e[key]:
                    del e[key]
                self.dirty = True
        else:
            self._note_base(db, group)
            e.setdefault(key, {})[lang] = value
            self.dirty = True
        self._prune(group)

    def add_string(self, db, group, text, note=''):
        """A new string in `group` (text: {lang: str}); returns its hash."""
        self._note_base(db, group)
        g = db.group(group)
        taken = set(db.all_hashes())
        for gr in self.text.values():
            taken.update(a['hash'] for a in gr.get('add', []))
        from mua3_formats import hash_table
        h = hash_table.new_hash(hash_table.group_id(g.records) if g.records else 0, taken)
        self._group(group)['add'].append({'hash': h, 'note': note, 'text': dict(text)})
        self.dirty = True
        return h

    def remove_added(self, group, h):
        g = self.text.get(group)
        if g:
            g['add'] = [a for a in g['add'] if a['hash'] != h]
            self._prune(group)
            self.dirty = True

    def _prune(self, group):
        g = self.text.get(group)
        if g is not None and not g.get('edit') and not g.get('add'):
            del self.text[group]

    # --- icon edits
    def icon(self, rel, name):
        return self.icons.get(rel, {}).get(name)

    def set_icon(self, game, rel, name, png_bytes, source=''):
        """Replace texture `name` of the .kslt at romfs path `rel` with a PNG already at the texture's size."""
        if rel not in self.base and game.exists(rel):
            self.base[rel] = sha1(game.read(rel))
        self.icons.setdefault(rel, {})[name] = {'png': base64.b64encode(png_bytes).decode('ascii'),
                                                'source': source}
        self.dirty = True

    def reset_icon(self, rel, name):
        f = self.icons.get(rel)
        if f and name in f:
            del f[name]
            if not f:
                del self.icons[rel]
            self.dirty = True

    def icon_png(self, rel, name):
        e = self.icon(rel, name)
        return base64.b64decode(e['png']) if e else None

    def change_count(self):
        n = 0
        for g in self.text.values():
            n += sum(len(v) for v in g.get('edit', {}).values()) + len(g.get('add', []))
        n += sum(len(v) for v in self.icons.values())
        return n
