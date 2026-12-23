"""PRUDP "Lite", the form NEX uses inside a WebSocket on the Switch: one packet per WebSocket message.

Header (little endian, 12 bytes): magic 0x80, options length, payload size (u16), stream types (source << 4 |
destination), source port, destination port, fragment id, type | flags << 4 (u16), sequence id (u16); then the
options (id, length, bytes) and the payload. The WebSocket (TLS in real use) carries it reliably and in order, so
there is no resend logic here: every packet that asks for one gets its acknowledgement, and reliable data is
handed up in arrival order.
"""
import hashlib
import hmac
import os
import struct

SYN, CONNECT, DATA, DISCONNECT, PING = 0, 1, 2, 3, 4
FLAG_ACK, FLAG_RELIABLE, FLAG_NEED_ACK, FLAG_HAS_SIZE, FLAG_MULTI_ACK = 0x001, 0x002, 0x004, 0x008, 0x200
OPT_SUPPORT, OPT_CONNECTION_SIG, OPT_LITE_SIG = 0, 1, 0x80

PORT_AUTH, PORT_SECURE = 1, 2
MAX_PAYLOAD = 8 * 1024
MAX_MESSAGE = 64 * 1024   # a reassembled RMC message
MAX_FRAGMENTS = 64


class PacketError(Exception):
    pass


class Packet:
    __slots__ = ("src_type", "dst_type", "src_port", "dst_port", "fragment", "type", "flags", "seq", "options",
                 "payload")

    def __init__(self, type=DATA, flags=0, seq=0, payload=b"", options=None, fragment=0):
        self.src_type = self.dst_type = 10
        self.src_port = self.dst_port = 1
        self.fragment = fragment
        self.type = type
        self.flags = flags
        self.seq = seq
        self.options = options or {}
        self.payload = payload

    @staticmethod
    def decode(data):
        if len(data) < 12 or data[0] != 0x80:
            raise PacketError("not a Lite packet")
        opt_len = data[1]
        size, types, sport, dport, frag, tf, seq = struct.unpack_from("<HBBBBHH", data, 2)
        if 12 + opt_len + size != len(data) or size > MAX_PAYLOAD:
            raise PacketError("bad lengths")
        p = Packet(tf & 0xF, tf >> 4, seq, bytes(data[12 + opt_len:]), {}, frag)
        p.src_type, p.dst_type = types >> 4, types & 0xF
        p.src_port, p.dst_port = sport, dport
        pos, end = 12, 12 + opt_len
        while pos < end:
            if pos + 2 > end:
                raise PacketError("bad option")
            oid, n = data[pos], data[pos + 1]
            pos += 2
            if pos + n > end:
                raise PacketError("bad option length")
            p.options[oid] = bytes(data[pos:pos + n])
            pos += n
        return p

    def encode(self):
        opts = b"".join(struct.pack("<BB", k, len(v)) + v for k, v in self.options.items())
        return (struct.pack("<BBHBBBBHH", 0x80, len(opts), len(self.payload), (self.src_type << 4) | self.dst_type,
                            self.src_port, self.dst_port, self.fragment, self.type | (self.flags << 4), self.seq)
                + opts + self.payload)


def split_packets(buffer):
    """Takes whole packets off the front of a bytearray (several may share a WebSocket message, one may span two)."""
    out = []
    while len(buffer) >= 12:
        if buffer[0] != 0x80:
            raise PacketError("not a Lite packet")
        total = 12 + buffer[1] + struct.unpack_from("<H", buffer, 2)[0]
        if total > 12 + 255 + MAX_PAYLOAD:
            raise PacketError("packet too large")
        if len(buffer) < total:
            break
        out.append(Packet.decode(bytes(buffer[:total])))
        del buffer[:total]
    return out


def lite_signature(access_key, connection_signature):
    """What the client puts in its CONNECT: HMAC-MD5 keyed with MD5(access key) over that key + the server's
    connection signature."""
    key = hashlib.md5(access_key).digest()
    return hmac.new(key, key + connection_signature, hashlib.md5).digest()


class Connection:
    """One virtual connection (the client's port to our auth or secure port) inside a WebSocket.

    send(bytes): callable that puts one packet on the WebSocket.
    on_connect(conn, payload) -> reply payload or None to refuse;  on_message(conn, message);  on_close(conn).
    """

    def __init__(self, send, access_key, client_port, server_port, client_type, server_type, on_connect, on_message,
                 on_close):
        self._send = send
        self.access_key = access_key
        self.client_port, self.server_port = client_port, server_port
        self.client_type, self.server_type = client_type, server_type
        self.on_connect, self.on_message, self.on_close = on_connect, on_message, on_close
        self.signature = os.urandom(16)
        self.state = "new"
        self.seq_out = 1    # our first DATA
        self.seq_in = 2     # the client's CONNECT used 1
        self.support = bytes(4)
        self._reply = b""
        self.fragments = []
        self.fragment_size = 0
        self.user = None       # set by the secure CONNECT

    def _out(self, p):
        p.src_type, p.dst_type = self.server_type, self.client_type
        p.src_port, p.dst_port = self.server_port, self.client_port
        self._send(p.encode())

    def _ack(self, p, times=1):
        for _ in range(times):
            self._out(Packet(p.type, FLAG_ACK, p.seq, b"", None, p.fragment))

    def handle(self, p):
        if p.flags & (FLAG_ACK | FLAG_MULTI_ACK):
            return  # acknowledgements of our packets: the stream is reliable, nothing to do
        if p.type == SYN:
            if self.state == "new":
                self.state = "syn"
            self.support = p.options.get(OPT_SUPPORT, bytes(4))[:4].ljust(4, b"\0")
            self._out(Packet(SYN, FLAG_ACK, p.seq, b"", {OPT_SUPPORT: self.support,
                                                         OPT_CONNECTION_SIG: self.signature}))
        elif p.type == CONNECT:
            if self.state not in ("syn", "open"):
                return
            want = lite_signature(self.access_key, self.signature)
            if not hmac.compare_digest(p.options.get(OPT_LITE_SIG, b""), want):
                raise PacketError("wrong access key signature")
            if self.state == "syn":
                reply = self.on_connect(self, p.payload)
                if reply is None:
                    raise PacketError("connection refused")
                self._reply = reply
                self.state = "open"
            self._out(Packet(CONNECT, FLAG_ACK | FLAG_HAS_SIZE, p.seq, self._reply,
                             {OPT_SUPPORT: p.options.get(OPT_SUPPORT, self.support)[:4].ljust(4, b"\0")}))
        elif p.type == DATA:
            if self.state != "open":
                return
            if p.flags & FLAG_NEED_ACK:
                self._ack(p)
            if not p.flags & FLAG_RELIABLE:
                return
            if p.seq != self.seq_in:
                return  # a repeat (already acknowledged above)
            self.seq_in = (self.seq_in + 1) & 0xFFFF
            self.fragments.append(p.payload)
            self.fragment_size += len(p.payload)
            if self.fragment_size > MAX_MESSAGE or len(self.fragments) > MAX_FRAGMENTS:
                raise PacketError("message too large")
            if p.fragment == 0:
                message = b"".join(self.fragments)
                self.fragments, self.fragment_size = [], 0
                self.on_message(self, message)
        elif p.type == PING:
            if p.flags & FLAG_NEED_ACK:
                self._ack(p)
        elif p.type == DISCONNECT:
            self._ack(p, 3)
            self.close()

    def send_message(self, message):
        """One RMC message, split into fragments if needed."""
        if self.state != "open":
            return
        chunk = 1300
        parts = [message[i:i + chunk] for i in range(0, len(message), chunk)] or [b""]
        for i, part in enumerate(parts):
            frag = 0 if i == len(parts) - 1 else i + 1
            self._out(Packet(DATA, FLAG_RELIABLE | FLAG_NEED_ACK | FLAG_HAS_SIZE, self.seq_out, part, None, frag))
            self.seq_out = (self.seq_out + 1) & 0xFFFF

    def close(self):
        if self.state != "closed":
            self.state = "closed"
            self.on_close(self)
