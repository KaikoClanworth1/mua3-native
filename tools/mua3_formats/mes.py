"""Text files: UI\\string\\mes_<group>_<lang>.bin (MUA3, Switch 4.0.1).

Layout (little-endian, every block 0x10 aligned):
  u32 9, u32 section_offset[9]          one section per language slot, padded to 0x30
  section: u32 count, u32 string_offset[count] (from the section start), then the strings
  string:  UTF-16LE, u16 0 terminator, padded with zeros to 0x10
A file fills only its own language's section; the other eight are 0x10 zero bytes (count 0).
Strings are numbered 1..count; hash_table_<group>.bin gives each number its hash (see hash_table.py).
"""
import struct

LANGS = ('eng', 'jpn', 'fra', 'ita', 'ger', 'chn', 'smp', 'esp', 'kor')  # section index = position
LANG_NAMES = {
    'eng': 'English', 'fra': 'French', 'ger': 'German', 'ita': 'Italian', 'esp': 'Spanish',
    'jpn': 'Japanese', 'kor': 'Korean', 'chn': 'Chinese (Traditional)', 'smp': 'Chinese (Simplified)',
}


def _align(n, a=0x10):
    return (n + a - 1) & ~(a - 1)


def _read_section(d, o):
    n = struct.unpack_from('<I', d, o)[0]
    offs = struct.unpack_from('<%dI' % n, d, o + 4)
    out = []
    for so in offs:
        a = e = o + so
        while e + 1 < len(d) and d[e:e + 2] != b'\0\0':
            e += 2
        out.append(d[a:e].decode('utf-16-le', 'surrogatepass'))
    return out


def read(data):
    """The 9 sections as lists of strings, in section order (LANGS); empty ones are [].
    (The Blender add-on's catalog reads section 0, English.)"""
    n = struct.unpack_from('<I', data, 0)[0]
    offs = struct.unpack_from('<%dI' % n, data, 4)
    return [_read_section(data, o) if o else [] for o in offs]


def read_sections(data):
    """{lang: [strings]} for every non-empty section (normally just the file's own language)."""
    return {LANGS[i]: s for i, s in enumerate(read(data)) if s and i < len(LANGS)}


def read_lang(data, lang):
    """The strings of one language (the file's own)."""
    sec = read_sections(data)
    if lang in sec:
        return sec[lang]
    if len(sec) == 1:
        return next(iter(sec.values()))
    return []


def _write_section(strings):
    if not strings:
        return b'\0' * 0x10
    head = _align(4 + 4 * len(strings))
    body = bytearray()
    offs = []
    for s in strings:
        offs.append(head + len(body))
        body += s.encode('utf-16-le', 'surrogatepass') + b'\0\0'
        body += b'\0' * (_align(len(body)) - len(body))
    out = bytearray(struct.pack('<I', len(strings)) + struct.pack('<%dI' % len(offs), *offs))
    out += b'\0' * (head - len(out))
    return bytes(out + body)


def write(sections):
    """sections: {lang: [strings]} or a list of 9 lists in LANGS order. Returns the file bytes."""
    if not isinstance(sections, dict):
        sections = dict(zip(LANGS, sections))
    head = _align(4 + 4 * len(LANGS))
    blobs = [_write_section(sections.get(L, [])) for L in LANGS]
    offs = []
    pos = head
    for b in blobs:
        offs.append(pos)
        pos += len(b)
    out = bytearray(struct.pack('<I', len(LANGS)) + struct.pack('<%dI' % len(offs), *offs))
    out += b'\0' * (head - len(out))
    for b in blobs:
        out += b
    return bytes(out)


def write_lang(lang, strings):
    return write({lang: strings})
