"""Round-trip self-tests against a local game dump (no game data is stored anywhere).

    cd tools && python -m mua3_formats.selftest <romfs folder> [--all]

zl: compress(decompress(f)) == f byte for byte. pkg (model and motion packages): write(read(d)) == d.
g1t: write(read(d)) == d. g1m: every model in every package parses. g2a: every motion slot parses.
Without --all, the first 40 files of each kind are checked.
"""
import glob
import os
import sys

from . import g1m, g1t, g2a, pkg, zl


def main(romfs, every=False):
    act = os.path.join(romfs, 'ACTION')
    fails = 0
    for kind, pat in (('model', 'MODEL/*_mdl.bin.ZL_'), ('motion', 'MOTION/*_mot.bin.ZL_'),
                      ('texture', 'TEXTURE/*.g1t.ZL_')):
        files = sorted(glob.glob(os.path.join(act, pat)))
        if not every:
            files = files[:40]
        ok = 0
        for f in files:
            raw = open(f, 'rb').read()
            name = os.path.basename(f)
            try:
                d = zl.decompress(raw)
                assert zl.compress(d) == raw, 'zl recompression differs'
                if not d:
                    ok += 1          # (two motion packs are empty)
                    continue
                if kind == 'texture':
                    assert g1t.G1T(d).write() == d, 'g1t rewrite differs'
                else:
                    ents = pkg.read(d)
                    assert pkg.write(ents) == d, 'pkg rewrite differs'
                    for e in ents:
                        if e and e[:4] == b'_M1G':
                            g1m.G1M(e)
                        elif e and e[:4] == b'_A2G':
                            g2a.G2A(e)
                ok += 1
            except Exception as ex:  # report every failing file, keep going
                fails += 1
                print('FAIL %s %s: %s' % (kind, name, ex))
        print('%-8s %d/%d ok' % (kind, ok, len(files)))
    return fails


if __name__ == '__main__':
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(2)
    sys.exit(1 if main(sys.argv[1], '--all' in sys.argv) else 0)
