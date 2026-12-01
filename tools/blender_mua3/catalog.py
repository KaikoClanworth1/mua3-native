"""Readable names for everything the import menus list.

Characters: ACTION\\MODEL\\NNNN_TOKEN[_NN|_COSNN]_mdl.bin.ZL_. Their display names come from the game's own text
(UI\\string\\mes_Character_<lang>.bin, group 0), which lists the base models in model-number order.
Maps: STAGE\\STnnn folders, named from the table below (the names the game shows for them).
"""
import os
import re

from .formats import mes

LANGS = [('eng', 'English', ''), ('fra', 'Français', ''), ('ger', 'Deutsch', ''), ('ita', 'Italiano', ''),
         ('esp', 'Español', ''), ('jpn', '日本語', ''), ('kor', '한국어', ''), ('chn', '繁體中文', ''),
         ('smp', '简体中文', '')]

STAGES = {
    'ST010': 'Kree Ship',
    'ST020': 'The Raft',
    'ST030': 'Shadowland',
    'ST040': 'Avengers Tower',
    'ST050': 'X-Mansion',
    'ST060': 'Dark Dimension',
    'ST070': 'Attilan',
    'ST080': 'Wakanda',
    'ST081': 'Wakanda: Necropolis',
    'ST082': 'Wakanda: Royal Palace',
    'ST090': 'Asgard',
    'ST091': 'Hel',
    'ST100': 'Knowhere',
    'ST101': 'Knowhere: Collector\'s Gallery',
    'ST110': 'Danger Room',
    'ST111': 'X-Men: Mansion Gates',
    'ST112': 'X-Men: Danger Room',
    'ST120': 'Doom: Doomstadt',
    'ST121': 'Doom: Castle Doom',
}

GROUP_LABELS = [
    ('HERO', 'Heroes'),
    ('VILLAIN', 'Bosses and villains'),
    ('ENEMY', 'Enemies'),
    ('DLC', 'DLC characters'),
    ('COSTUME', 'Costumes'),
    ('OTHER', 'Other models (props, event objects)'),
]

_MODEL_RE = re.compile(r'^(\d{4})_(.+)_mdl\.bin(\.ZL_)?$', re.I)


class Entry:
    __slots__ = ('id', 'path', 'token', 'name', 'group', 'number', 'variant', 'texture', 'motion')

    def __init__(self, **kw):
        for k in self.__slots__:
            setattr(self, k, kw.get(k))


def _title(s):
    s = s.strip()
    out = []
    for w in s.split(' '):
        if w.isupper() and len(w) > 1 and not any(c in w for c in '.'):
            w = w[0] + w[1:].lower()
            w = re.sub(r'-(\w)', lambda m: '-' + m.group(1).upper(), w)
        out.append(w)
    return ' '.join(out)


def character_names(romfs, lang='eng'):
    p = os.path.join(romfs, 'UI', 'string', 'mes_Character_%s.bin' % lang)
    if not os.path.isfile(p):
        p = os.path.join(romfs, 'UI', 'string', 'mes_Character_eng.bin')
    try:
        with open(p, 'rb') as f:
            return mes.read(f.read())[0]
    except (OSError, IndexError, ValueError):
        return []


def costume_names(romfs, lang='eng'):
    """{(character index, costume slot): name} from DATA\\DataCostumeName.bin (u16 character, u16 slot, u32 name
    hash, u32 alt colour flag, u32 hash) and UI\\string\\hash_table\\hash_table_Character.bin (u32 group, u32 count,
    then (u32 1-based string index, u32 hash, u32 short hash))."""
    import struct
    try:
        with open(os.path.join(romfs, 'DATA', 'DataCostumeName.bin'), 'rb') as f:
            d = f.read()
        with open(os.path.join(romfs, 'UI', 'string', 'hash_table', 'hash_table_Character.bin'), 'rb') as f:
            h = f.read()
    except OSError:
        return {}
    names = character_names(romfs, lang)
    grp, cnt = struct.unpack_from('<II', h, 0)
    hm = {}
    for i in range(cnt):
        idx, hh, sh = struct.unpack_from('<3I', h, 8 + 12 * i)
        hm.setdefault(hh, idx)
    out = {}
    for i in range(len(d) // 16):
        c, slot, h1, alt, h2 = struct.unpack_from('<HHIII', d, 16 * i)
        idx = hm.get(h1)
        if idx is None or not (1 <= idx <= len(names)):
            continue
        nm = _title(names[idx - 1])
        if alt and 'alt' not in nm.lower():
            nm += ' (alt. colour)'
        out[(c, slot)] = nm
    return out


def scan_characters(romfs, lang='eng'):
    mdir = os.path.join(romfs, 'ACTION', 'MODEL')
    tdir = os.path.join(romfs, 'ACTION', 'TEXTURE')
    adir = os.path.join(romfs, 'ACTION', 'MOTION')
    if not os.path.isdir(mdir):
        return []
    files = sorted(f for f in os.listdir(mdir) if _MODEL_RE.match(f))
    names = character_names(romfs, lang)
    # base models (no costume, no event/other) in file order map 1:1 onto the name list
    base = [f for f in files if not re.search(r'_COS\d+_|EV_OBJ|EV_ITEM|OTHER|^Others|^item', f, re.I)
            and int(f[:4]) < 1000]
    name_of = {}
    for i, f in enumerate(base):
        if i < len(names) and names[i].strip() and not names[i].startswith('DLC_'):
            name_of[f[:4] + '_' + _MODEL_RE.match(f).group(2)] = _title(names[i])
    # the name of a character token (for costumes)
    token_name = {}
    token_index = {}
    for key, nm in name_of.items():
        tok = re.sub(r'_\d\d$', '', key[5:])
        token_name.setdefault(tok, nm)
    for i, f in enumerate(base):
        token_index.setdefault(_MODEL_RE.match(f).group(2), i)
    costumes = costume_names(romfs, lang)
    out = []
    for f in files:
        m = _MODEL_RE.match(f)
        num, rest = m.group(1), m.group(2)
        key = num + '_' + rest
        n = int(num)
        variant = ''
        cm = re.match(r'(.+)_COS(\d+)$', rest)
        if cm:
            group = 'COSTUME'
            base_name = token_name.get(cm.group(1), _title(cm.group(1).replace('_', ' ')))
            cos = costumes.get((token_index.get(cm.group(1), -1), int(cm.group(2)) - 1))
            name = '%s - %s' % (base_name, cos) if cos else '%s (costume %d)' % (base_name, int(cm.group(2)))
            variant = 'COS' + cm.group(2)
        elif key in name_of:
            name = name_of[key]
            group = 'HERO' if n < 200 else 'VILLAIN' if n < 300 else 'ENEMY' if n < 400 else 'DLC' if n < 500 else 'OTHER'
        else:
            name = _title(rest.replace('_', ' '))
            group = 'OTHER'
        if group == 'DLC' and key not in name_of:
            group = 'OTHER'
        tex = os.path.join(tdir, '%s_%s_000.g1t.ZL_' % (num, rest))
        mot = os.path.join(adir, '%s_%s_mot.bin.ZL_' % (num, re.sub(r'_COS\d+$', '', rest)))
        out.append(Entry(id=key, path=os.path.join(mdir, f), token=rest, name=name, group=group, number=n,
                         variant=variant, texture=tex if os.path.isfile(tex) else '',
                         motion=mot if os.path.isfile(mot) else ''))
    # names shared by several models: enemy variants get a number, the rest their file token
    seen = {}
    for e in out:
        seen.setdefault(e.name, []).append(e)
    for nm, es in seen.items():
        if len(es) < 2 or es[0].group == 'COSTUME':
            continue
        for i, e in enumerate(es):
            if e.group == 'ENEMY':
                e.name = '%s %d' % (nm, i + 1)
            elif i:
                e.name = '%s (%s)' % (nm, _title(e.token.replace('_', ' ')))
    return out


def find_motion(romfs, entry):
    """The motion pack for a character entry: its own, or for a costume the base character's."""
    if entry.motion:
        return entry.motion
    adir = os.path.join(romfs, 'ACTION', 'MOTION')
    tok = re.sub(r'_COS\d+$', '', entry.token)
    if os.path.isdir(adir):
        for f in sorted(os.listdir(adir)):
            if re.match(r'^\d{4}_%s_mot\.bin' % re.escape(tok), f, re.I):
                return os.path.join(adir, f)
    return ''


def scan_stages(romfs):
    sdir = os.path.join(romfs, 'STAGE')
    out = []
    if not os.path.isdir(sdir):
        return out
    for d in sorted(os.listdir(sdir)):
        full = os.path.join(sdir, d)
        if not re.match(r'^ST\d{3}$', d) or not os.path.isdir(full):
            continue
        out.append(Entry(id=d, path=full, token=d, name='%s  (%s)' % (STAGES.get(d, d), d), group='STAGE',
                         number=int(d[2:]), variant='', texture='', motion=''))
    return out


def stage_areas(stage_dir):
    """Area numbers (STnnn_NN) that have geometry."""
    out = []
    for f in sorted(os.listdir(stage_dir)):
        m = re.match(r'^(ST\d{3})_(\d\d)\.pg1m(\.ZL_)?$', f, re.I)
        if m and os.path.getsize(os.path.join(stage_dir, f)) > 200:
            out.append(int(m.group(2)))
    return out
