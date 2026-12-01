"""String hashes: UI\\string\\hash_table\\hash_table_<group>.bin (MUA3, Switch 4.0.1).

Layout (little-endian): u32 0, u32 count, then count records of
  u32 number (1..count, the string's position in mes_<group>_<lang>.bin)
  u32 hash   (group_id << 22 | key, the value data tables store, e.g. DataCharacter's name field)
  u32 key    (low 22 bits of the hash)
group_id is the same for every string of a group (Character 0x1, BGM 0x7b, Skill 0x7e, ...).
The function that makes the 22-bit key from a label is unknown; new strings get an unused key.
"""
import random
import struct

KEY_BITS = 22
KEY_MASK = (1 << KEY_BITS) - 1


def read_records(data):
    """[(hash, key), ...] in string order (index 0 = string number 1). key is normally hash & KEY_MASK; a few
    records differ (Danger_Room #1195), so it is kept as stored."""
    zero, n = struct.unpack_from('<II', data, 0)
    if zero != 0 or len(data) != 8 + 12 * n:
        raise ValueError('not a hash_table file')
    out = []
    for i in range(n):
        num, h, key = struct.unpack_from('<III', data, 8 + 12 * i)
        if num != i + 1:
            raise ValueError('hash_table record %d numbered %d' % (i, num))
        out.append((h, key))
    return out


def read(data):
    """[hash, ...] in string order."""
    return [h for h, _ in read_records(data)]


def write(records):
    """records: hashes or (hash, key) pairs, in string order."""
    out = bytearray(struct.pack('<II', 0, len(records)))
    for i, r in enumerate(records):
        h, key = r if isinstance(r, tuple) else (r, r & KEY_MASK)
        out += struct.pack('<III', i + 1, h, key)
    return bytes(out)


def group_id(hashes):
    """The group id most of the hashes share (a group's odd records may differ)."""
    ids = {}
    for h in hashes:
        h = h[0] if isinstance(h, tuple) else h
        ids[h >> KEY_BITS] = ids.get(h >> KEY_BITS, 0) + 1
    return max(ids, key=ids.get)


def new_hash(gid, taken, seed=None):
    """An unused hash for a new string of group gid. `taken`: every hash in use (all groups)."""
    rng = random.Random(seed)
    while True:
        h = (gid << KEY_BITS) | rng.randrange(1, KEY_MASK + 1)
        if h not in taken:
            return h
