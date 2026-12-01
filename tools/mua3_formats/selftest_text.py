"""Round-trip self-tests for the Mod Maker's formats against a local game dump (no game data is stored).

    cd tools && python -m mua3_formats.selftest_text <romfs folder>

mes:        write(read(f)) == f for every UI\\string\\mes_*.bin, and each file fills its own language's section.
hash_table: write(read(f)) == f, one group id per file, count == the group's mes string count in every language.
kslt:       every UI\\screenlayout\\**\\*.kslt parses (texture list, sizes inside the file) and rewrites byte for byte.
"""
import glob
import os
import sys

from . import hash_table, kslt, mes


def main(romfs):
    sdir = os.path.join(romfs, 'UI', 'string')
    fails = 0
    files = sorted(glob.glob(os.path.join(sdir, 'mes_*.bin')))
    ok = 0
    counts = {}
    for f in files:
        name = os.path.basename(f)
        try:
            raw = open(f, 'rb').read()
            group, lang = name[4:-4].rsplit('_', 1)
            secs = mes.read_sections(raw)
            assert list(secs) == [lang], 'sections %s' % list(secs)
            assert mes.write(secs) == raw, 'rewrite differs'
            counts.setdefault(group, {})[lang] = len(secs[lang])
            ok += 1
        except Exception as ex:
            fails += 1
            print('FAIL mes %s: %s' % (name, ex))
    print('%-10s %d/%d ok' % ('mes', ok, len(files)))

    files = sorted(glob.glob(os.path.join(sdir, 'hash_table', 'hash_table_*.bin')))
    ok = 0
    gids = {}
    for f in files:
        name = os.path.basename(f)
        try:
            raw = open(f, 'rb').read()
            hs = hash_table.read_records(raw)
            assert hash_table.write(hs) == raw, 'rewrite differs'
            group = name[len('hash_table_'):-4]
            gid = hash_table.group_id(hs)
            gids.setdefault(gid, []).append(group)
            n = counts.get(group)  # hash_table_template has no text files
            assert not n or set(n.values()) == {len(hs)}, 'mes counts %s vs %d' % (n, len(hs))
            ok += 1
        except Exception as ex:
            fails += 1
            print('FAIL hash_table %s: %s' % (name, ex))
    print('%-10s %d/%d ok' % ('hash_table', ok, len(files)))

    files = sorted(glob.glob(os.path.join(romfs, 'UI', 'screenlayout', '**', '*.kslt'), recursive=True))
    ok = textures = 0
    for f in files:
        try:
            raw = open(f, 'rb').read()
            k = kslt.Kslt(raw)
            assert k.write() == raw, 'rewrite differs'
            textures += len(k.textures)
            ok += 1
        except Exception as ex:
            fails += 1
            print('FAIL kslt %s: %s' % (os.path.relpath(f, romfs), ex))
    print('%-10s %d/%d ok (%d textures)' % ('kslt', ok, len(files), textures))
    return fails


if __name__ == '__main__':
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(2)
    sys.exit(1 if main(sys.argv[1]) else 0)
