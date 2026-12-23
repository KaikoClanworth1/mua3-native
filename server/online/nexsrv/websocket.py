"""A small WebSocket server (RFC 6455) on asyncio streams: binary messages only, which is all NEX uses.

Everything from the peer is treated as hostile: the handshake and every frame have size limits, and a peer that
breaks the protocol is dropped.
"""
import asyncio
import base64
import hashlib
import struct

GUID = b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
MAX_HANDSHAKE = 4096
MAX_MESSAGE = 64 * 1024  # one PRUDP packet per message; NEX packets are far smaller

OP_CONT, OP_TEXT, OP_BINARY, OP_CLOSE, OP_PING, OP_PONG = 0, 1, 2, 8, 9, 10


class ProtocolError(Exception):
    pass


class WebSocket:
    def __init__(self, reader, writer, path, headers):
        self.reader = reader
        self.writer = writer
        self.path = path
        self.headers = headers
        self.closed = False

    async def recv(self):
        """The next binary message, or None when the peer closed."""
        parts = []
        size = 0
        while True:
            head = await self.reader.readexactly(2)
            fin = head[0] & 0x80
            if head[0] & 0x70:
                raise ProtocolError("reserved bits")
            op = head[0] & 0x0F
            if not head[1] & 0x80:
                raise ProtocolError("client frame without mask")
            n = head[1] & 0x7F
            if n == 126:
                n = struct.unpack(">H", await self.reader.readexactly(2))[0]
            elif n == 127:
                n = struct.unpack(">Q", await self.reader.readexactly(8))[0]
            if n > MAX_MESSAGE or size + n > MAX_MESSAGE:
                raise ProtocolError("message too large")
            mask = await self.reader.readexactly(4)
            data = await self.reader.readexactly(n)
            if n:
                key = (mask * (n // 4 + 1))[:n]
                data = (int.from_bytes(data, "big") ^ int.from_bytes(key, "big")).to_bytes(n, "big")
            if op >= 8:  # control frames: never fragmented, at most 125 bytes
                if not fin or n > 125:
                    raise ProtocolError("bad control frame")
                if op == OP_CLOSE:
                    await self.close()
                    return None
                if op == OP_PING:
                    self._send_frame(OP_PONG, data)
                continue
            if op == OP_CONT:
                if not parts:
                    raise ProtocolError("continuation without a start")
            elif op in (OP_BINARY, OP_TEXT):
                if parts:
                    raise ProtocolError("new message inside a fragmented one")
            else:
                raise ProtocolError("unknown opcode")
            parts.append(data)
            size += n
            if fin:
                return b"".join(parts)

    def _send_frame(self, op, data):
        if self.closed:
            return
        n = len(data)
        if n < 126:
            head = struct.pack(">BB", 0x80 | op, n)
        elif n < 65536:
            head = struct.pack(">BBH", 0x80 | op, 126, n)
        else:
            head = struct.pack(">BBQ", 0x80 | op, 127, n)
        self.writer.write(head + data)

    def send(self, data):
        self._send_frame(OP_BINARY, data)

    async def drain(self):
        if not self.closed:
            await self.writer.drain()

    async def close(self):
        if self.closed:
            return
        try:
            self._send_frame(OP_CLOSE, b"")
            self.closed = True
            self.writer.close()
        except Exception:
            self.closed = True


async def accept(reader, writer, subprotocols=("NEX",), timeout=10.0):
    """Reads the HTTP upgrade request and answers it. Returns a WebSocket, or None if the request was refused."""
    try:
        raw = await asyncio.wait_for(reader.readuntil(b"\r\n\r\n"), timeout)
    except (asyncio.IncompleteReadError, asyncio.LimitOverrunError, asyncio.TimeoutError, ConnectionError):
        writer.close()
        return None
    if len(raw) > MAX_HANDSHAKE:
        writer.close()
        return None
    lines = raw.decode("latin-1").split("\r\n")
    request = lines[0].split(" ")
    headers = {}
    for line in lines[1:]:
        if ":" in line:
            k, v = line.split(":", 1)
            headers[k.strip().lower()] = v.strip()
    key = headers.get("sec-websocket-key", "")
    ok = (len(request) == 3 and request[0] == "GET" and headers.get("upgrade", "").lower() == "websocket"
          and 1 <= len(key) <= 64)   # (the game's key is short: 3 characters, not the usual 24)
    if not ok:
        import logging
        logging.getLogger("ws").info("refused upgrade request: line %r, headers %s, key length %d", lines[0][:120],
                                     sorted(headers), len(key))
        writer.write(b"HTTP/1.1 400 Bad Request\r\nConnection: close\r\nContent-Length: 0\r\n\r\n")
        try:
            await writer.drain()
        except ConnectionError:
            pass
        writer.close()
        return None
    accept_key = base64.b64encode(hashlib.sha1(key.encode("latin-1") + GUID).digest()).decode()
    reply = ["HTTP/1.1 101 Switching Protocols", "Upgrade: websocket", "Connection: Upgrade",
             "Sec-WebSocket-Accept: " + accept_key]
    offered = [p.strip() for p in headers.get("sec-websocket-protocol", "").split(",") if p.strip()]
    for p in offered:
        if p in subprotocols:
            reply.append("Sec-WebSocket-Protocol: " + p)
            break
    writer.write(("\r\n".join(reply) + "\r\n\r\n").encode("latin-1"))
    await writer.drain()
    return WebSocket(reader, writer, request[1][:256], headers)
