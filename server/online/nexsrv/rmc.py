"""RMC, NEX's remote method calls: one message per reassembled PRUDP message.

request:   u32 size, u8 protocol | 0x80 [, u16 extended protocol when the id is 0x7F], u32 call id, u32 method, body
success:   u32 size, u8 protocol, u8 1, u32 call id, u32 method | 0x8000, body
error:     u32 size, u8 protocol, u8 0, u32 error code (bit 31 set), u32 call id
"""
import struct

from .streams import Reader, StreamError

# Result codes (facility << 16 | number); errors go out with bit 31 set
SUCCESS = 0x00010001
ERR_UNKNOWN = 0x00010001
ERR_NOT_IMPLEMENTED = 0x00010002
ERR_ACCESS_DENIED = 0x00010006
ERR_INVALID_ARGUMENT = 0x0001000A
ERR_NOT_AUTHENTICATED = 0x00030002
ERR_INVALID_USERNAME = 0x00030064
ERR_INVALID_PASSWORD = 0x00030065
ERR_INVALID_PID = 0x0003006B
ERR_INVALID_GID = 0x0003006D
ERR_SESSION_VOID = 0x00030073
ERR_SESSION_FULL = 0x000300C8
ERR_INVALID_GATHERING_PASSWORD = 0x000300C9
ERR_NOT_PARTICIPATED = 0x000300D4
ERR_USER_PASSWORD_UNMATCH = 0x000300D5
ERR_SYSTEM_PASSWORD_UNMATCH = 0x000300D6
ERR_ALREADY_PARTICIPATED = 0x000300D8
ERR_PERMISSION_DENIED = 0x000300D9
ERR_SESSION_CLOSED = 0x000300DB
ERR_LIMIT_EXCEEDED = 0x000300DF

NO_RESPONSE = {14, 27, 100}   # protocols whose requests are never answered


class RmcError(Exception):
    def __init__(self, code):
        Exception.__init__(self, "rmc error %#x" % code)
        self.code = code


class Message:
    __slots__ = ("request", "protocol", "call_id", "method", "body", "error")


def decode(data):
    """A Message, or raises StreamError."""
    r = Reader(data)
    size = r.u32()
    if size != r.left():
        raise StreamError("rmc size")
    m = Message()
    proto = r.u8()
    m.request = bool(proto & 0x80)
    m.protocol = proto & 0x7F
    if m.protocol == 0x7F:
        m.protocol = r.u16()
    m.error = 0
    if m.request:
        m.call_id = r.u32()
        m.method = r.u32()
        m.body = r.read(r.left())
    else:
        if r.u8():
            m.call_id = r.u32()
            m.method = r.u32() & 0x7FFF
            m.body = r.read(r.left())
        else:
            m.error = r.u32()
            m.call_id = r.u32()
            m.method = 0
            m.body = b""
    return m


def _proto(protocol, flag):
    if protocol < 0x7F:
        return struct.pack("<B", protocol | flag)
    return struct.pack("<BH", 0x7F | flag, protocol)


def _wrap(body):
    return struct.pack("<I", len(body)) + body


def request(protocol, call_id, method, body):
    return _wrap(_proto(protocol, 0x80) + struct.pack("<II", call_id, method) + body)


def success(protocol, call_id, method, body):
    return _wrap(_proto(protocol, 0) + struct.pack("<BII", 1, call_id, method | 0x8000) + body)


def error(protocol, call_id, code):
    return _wrap(_proto(protocol, 0) + struct.pack("<BII", 0, code | 0x80000000, call_id))
