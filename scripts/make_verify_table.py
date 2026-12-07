"""Makes src/loader/verify_table.inc: the dump checks' table (hashes of a few RomFS files of a good install).

    python scripts/make_verify_table.py <origin.tsv> <game dir> [out.inc]

origin.tsv comes from `nxextract <isos> <keys> <tmp out> --no-romfs --origin-list origin.tsv --file <base> --file <update>`
(path, size, sources: 1 = base game, 2 = update, 3 = both). The table holds paths, sizes, SHA-256 hashes and the
origin of each file only: no game bytes.
"""
import hashlib
import os
import sys

origin_tsv, game_dir = sys.argv[1], sys.argv[2]
out = sys.argv[3] if len(sys.argv) > 3 else os.path.join(os.path.dirname(__file__), '..', 'src', 'loader', 'verify_table.inc')

files = []
for line in open(origin_tsv, encoding='utf-8'):
    p, size, src = line.rstrip('\n').split('\t')
    files.append((p, int(size), int(src)))
files.sort()
by_path = {p: (s, src) for p, s, src in files}

# The files the game reads first (checked at every launch too): SHADERLIB/2DShader.spkg is the first, and a damaged
# copy crashed the game 1.6 s in (#29). A few early small files from each origin join it.
boot = ['SHADER/SHADERLIB/2DShader.spkg', 'FONT/FontColorRGB.bin',
        'UI/string/hash_table/hash_table_system.bin', 'UI/string/hash_table/hash_table_Character.bin']


installed = os.path.getmtime(os.path.join(game_dir, 'install.json'))


def untouched(p):  # (a file rewritten after the install, by a test or a tool, may not be the game's own any more)
    return os.path.getmtime(os.path.join(game_dir, 'romfs', *p.split('/'))) <= installed


def pick(src, n, lo=4096, hi=4 << 20):
    c = [f for f in files if f[2] == src and lo <= f[1] <= hi and f[0] not in boot and untouched(f[0])]
    step = max(1, len(c) // n)
    return [f[0] for f in c[step // 2::step][:n]]


assert all(untouched(p) for p in boot)
chosen = [(p, True) for p in boot]
for src, n in ((1, 14), (2, 14), (3, 4)):
    chosen += [(p, False) for p in pick(src, n)]
# a few more small base / update files for the launch check (cheap: under 64 KB each)
for src in (1, 2):
    chosen += [(p, True) for p in pick(src, 3, 1024, 65536)]

part = {1: 'b', 2: 'u', 3: 'm'}
rows, total = [], 0
for p, at_boot in chosen:
    size, src = by_path[p]
    data = open(os.path.join(game_dir, 'romfs', *p.split('/')), 'rb').read()
    assert len(data) == size, p
    total += size
    rows.append(f'    {{"{p}", {size}, "{hashlib.sha256(data).hexdigest()}", \'{part[src]}\', {"true" if at_boot else "false"}}},')

nso = open(os.path.join(game_dir, 'exefs', 'main'), 'rb').read(0x60)
assert nso[:4] == b'NSO0'
build_id = nso[0x40:0x60].hex()

with open(out, 'w', encoding='utf-8', newline='\n') as f:
    f.write('// Made by scripts/make_verify_table.py from a good install of MUA3 4.0.1 (base game + update). Paths, sizes,\n')
    f.write('// SHA-256 hashes and origins only (b = base game, u = update, m = both): no game bytes.\n')
    f.write(f'// {len(rows)} files, {total / 1048576:.1f} MB read by the full check.\n')
    f.write(f'static const char kMainBuildId[] = "{build_id}"; // exefs/main (NSO build id), version 4.0.1\n')
    f.write('static const RomfsCheck kRomfsChecks[] = {\n' + '\n'.join(rows) + '\n};\n')
print(f'{len(rows)} files, {total / 1048576:.1f} MB, build id {build_id} -> {out}')
