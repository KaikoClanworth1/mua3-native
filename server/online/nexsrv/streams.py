"""NEX's data encoding (little endian), for Switch-era NEX: 64-bit principal ids, structures with a version
byte and a length. Readers raise StreamError on any short or oversized input; callers drop the request."""
import struct

MAX_LIST = 256          # no request of this game needs longer lists
MAX_STRING = 4096
MAX_BUFFER = 16 * 1024


class StreamError(Exception):
    pass


class Reader:
    def __init__(self, data, pos=0, end=None):
        self.data = data
        self.pos = pos
        self.end = len(data) if end is None else end

    def left(self):
        return self.end - self.pos

    def read(self, n):
        if n < 0 or self.pos + n > self.end:
            raise StreamError("short read")
        b = self.data[self.pos:self.pos + n]
        self.pos += n
        return b

    def _u(self, fmt, n):
        return struct.unpack(fmt, self.read(n))[0]

    def u8(self): return self._u("<B", 1)
    def u16(self): return self._u("<H", 2)
    def u32(self): return self._u("<I", 4)
    def u64(self): return self._u("<Q", 8)
    def s32(self): return self._u("<i", 4)
    def bool(self): return self.u8() != 0
    def pid(self): return self.u64()
    def double(self): return self._u("<d", 8)

    def string(self):
        n = self.u16()
        if n > MAX_STRING:
            raise StreamError("string too long")
        raw = self.read(n)
        return raw.rstrip(b"\0").decode("utf-8", "replace")

    def buffer(self):
        n = self.u32()
        if n > MAX_BUFFER:
            raise StreamError("buffer too long")
        return self.read(n)

    def qbuffer(self):
        return self.read(self.u16())

    def list(self, item):
        n = self.u32()
        if n > MAX_LIST:
            raise StreamError("list too long")
        return [item(self) for _ in range(n)]

    def struct(self):
        """Enters a structure: returns (version, reader limited to its body) and skips past it here."""
        version = self.u8()
        n = self.u32()
        if n > self.left():
            raise StreamError("structure longer than the data")
        sub = Reader(self.data, self.pos, self.pos + n)
        self.pos += n
        return version, sub

    def variant(self):
        t = self.u8()
        if t == 0: return None
        if t == 1: return self._u("<q", 8)
        if t == 2: return self.double()
        if t == 3: return self.bool()
        if t == 4: return self.string()
        if t == 5: return self.u64()   # DateTime
        if t == 6: return self.u64()
        raise StreamError("unknown variant type")


class Writer:
    def __init__(self):
        self.parts = []

    def data(self):
        return b"".join(self.parts)

    def write(self, b):
        self.parts.append(bytes(b))
        return self

    def u8(self, v): return self.write(struct.pack("<B", v & 0xFF))
    def u16(self, v): return self.write(struct.pack("<H", v & 0xFFFF))
    def u32(self, v): return self.write(struct.pack("<I", v & 0xFFFFFFFF))
    def u64(self, v): return self.write(struct.pack("<Q", v & 0xFFFFFFFFFFFFFFFF))
    def s32(self, v): return self.write(struct.pack("<i", v))
    def bool(self, v): return self.u8(1 if v else 0)
    def pid(self, v): return self.u64(v)

    def string(self, s):
        raw = s.encode("utf-8") + b"\0"
        return self.u16(len(raw)).write(raw)

    def buffer(self, b):
        return self.u32(len(b)).write(b)

    def qbuffer(self, b):
        return self.u16(len(b)).write(b)

    def list(self, items, put):
        self.u32(len(items))
        for it in items:
            put(self, it)
        return self

    def struct(self, body, version=0):
        """A structure with its header; body is a Writer or bytes."""
        raw = body.data() if isinstance(body, Writer) else body
        return self.u8(version).u32(len(raw)).write(raw)

    def variant(self, v):
        if v is None: return self.u8(0)
        if isinstance(v, bool): return self.u8(3).bool(v)
        if isinstance(v, int): return self.u8(1).write(struct.pack("<q", v))
        if isinstance(v, float): return self.u8(2).write(struct.pack("<d", v))
        if isinstance(v, str): return self.u8(4).string(v)
        raise ValueError("variant")


def datetime_now():
    """NEX DateTime: second | minute << 6 | hour << 12 | day << 17 | month << 22 | year << 26 (UTC)."""
    import time
    t = time.gmtime()
    return t.tm_sec | t.tm_min << 6 | t.tm_hour << 12 | t.tm_mday << 17 | t.tm_mon << 22 | t.tm_year << 26


def parse_station_url(text):
    """'prudps:/address=1.2.3.4;port=5' -> (scheme, {key: value}); only short, plain input is accepted."""
    if len(text) > 512 or ":/" not in text:
        return "", {}
    scheme, rest = text.split(":/", 1)
    params = {}
    for part in rest.split(";"):
        if "=" in part:
            k, v = part.split("=", 1)
            if len(params) < 32:
                params[k] = v
    return scheme, params


def make_station_url(scheme, params):
    return scheme + ":/" + ";".join("%s=%s" % (k, v) for k, v in params.items())
