#!/usr/bin/env python3
"""A scripted client for the server's first stage: WebSocket, PRUDP Lite, login, secure connection, RegisterEx.

    python tests/test_login.py [host] [port]      (start the server first: python server.py --access-key testkey0)

It plays the game's part with the documented formats; it is a check of the server against the documentation, not
proof that the game accepts the server.
"""
import asyncio
import base64
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from nexsrv import kerberos, prudp, rmc                      # noqa: E402
from nexsrv.streams import Reader, Writer, parse_station_url  # noqa: E402

ACCESS_KEY = os.environ.get("NEX_ACCESS_KEY", "testkey0").encode("ascii")   # a made-up key by default


class Ws:
    def __init__(self, reader, writer):
        self.reader, self.writer = reader, writer

    @staticmethod
    async def connect(host, port):
        reader, writer = await asyncio.open_connection(host, port)
        key = base64.b64encode(os.urandom(16)).decode()
        writer.write(("GET / HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: upgrade\r\n"
                      "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Protocol: NEX\r\n\r\n"
                      % (host, key)).encode())
        head = await reader.readuntil(b"\r\n\r\n")
        assert b" 101 " in head.split(b"\r\n")[0], head
        return Ws(reader, writer)

    def send(self, data):
        mask = os.urandom(4)
        n = len(data)
        head = struct.pack(">BB", 0x82, 0x80 | n) if n < 126 else struct.pack(">BBH", 0x82, 0x80 | 126, n)
        self.writer.write(head + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

    async def recv(self):
        h = await self.reader.readexactly(2)
        n = h[1] & 0x7F
        if n == 126:
            n = struct.unpack(">H", await self.reader.readexactly(2))[0]
        return await self.reader.readexactly(n)


class Peer:
    """The client end of one virtual connection."""

    def __init__(self, ws, server_port, client_port=0x1F):
        self.ws, self.server_port, self.client_port = ws, server_port, client_port
        self.seq = 1
        self.call = 0
        self.inbox = []
        self.pushed = []

    def _send(self, p):
        p.src_port, p.dst_port = self.client_port, self.server_port
        self.ws.send(p.encode())

    async def _recv(self, want_type, ack):
        while True:
            for p in prudp.split_packets(bytearray(await self.ws.recv())):
                if p.dst_port != self.client_port:
                    continue
                if p.type == prudp.DATA and not p.flags & prudp.FLAG_ACK:
                    self._send(prudp.Packet(prudp.DATA, prudp.FLAG_ACK, p.seq))
                    self.inbox.append(p)
                if p.type == want_type and bool(p.flags & prudp.FLAG_ACK) == ack:
                    return p

    async def open(self, payload=b""):
        self._send(prudp.Packet(prudp.SYN, prudp.FLAG_NEED_ACK, 0, b"", {0: struct.pack("<I", 5)}))
        syn = await self._recv(prudp.SYN, True)
        sig = prudp.lite_signature(ACCESS_KEY, syn.options[1])
        self._send(prudp.Packet(prudp.CONNECT, prudp.FLAG_RELIABLE | prudp.FLAG_NEED_ACK | prudp.FLAG_HAS_SIZE, 1,
                                payload, {0: syn.options[0], 0x80: sig}))
        self.seq = 2
        return (await self._recv(prudp.CONNECT, True)).payload

    async def call_rmc(self, protocol, method, body):
        self.call += 1
        self._send(prudp.Packet(prudp.DATA, prudp.FLAG_RELIABLE | prudp.FLAG_NEED_ACK | prudp.FLAG_HAS_SIZE, self.seq,
                                rmc.request(protocol, self.call, method, body)))
        self.seq += 1
        while True:
            while self.inbox:
                packet = self.inbox.pop(0)
                m = rmc.decode(packet.payload)
                if m.request:
                    self.pushed.append(packet)    # a call from the server (a notification): kept for the test
                if not m.request and m.call_id == self.call:
                    assert not m.error, "rmc error %#x" % m.error
                    return Reader(m.body)
            await self._recv(prudp.DATA, False)


def auth_info(token):
    info = Writer().string(token).u32(4).u8(2).u32(0)
    obj = Writer().struct(b"").struct(info).data()
    return Writer().string("AuthenticationInfo").u32(len(obj) + 4).buffer(obj).data()


async def login(host, port, token, method=6):
    ws = await Ws.connect(host, port)
    auth = Peer(ws, prudp.PORT_AUTH)
    assert await auth.open() == b""
    if method == 6:
        param = Writer().u32(3).string("123").write(auth_info(token)).bool(False).u32(40500).u32(0)
        _, res = (await auth.call_rmc(10, 6, Writer().struct(param).data())).struct()
        pid, ticket, url = res.pid(), res.buffer(), res.string()
        res.u64(), res.string()
        source_key = res.string()
    else:
        r = await auth.call_rmc(10, 2, Writer().string("123").write(auth_info(token)).data())
        assert r.u32() == rmc.SUCCESS
        pid, ticket = r.pid(), r.buffer()
        _, cd = r.struct()
        url = cd.string()
        r.string()
        source_key = r.string()
    plain = kerberos.decrypt(bytes.fromhex(source_key), ticket)
    assert plain is not None, "ticket does not decrypt with the source key"
    session_key = plain[:32]
    target = struct.unpack_from("<Q", plain, 32)[0]
    inner = Reader(plain, 40).buffer()
    scheme, params = parse_station_url(url)
    assert scheme == "prudps" and int(params["PID"]) == target and params["address"] == "0.0.0.1", url
    check = 0x12345678
    req = kerberos.encrypt(session_key, struct.pack("<QII", pid, int(params["CID"]), check))
    secure = Peer(ws, int(params["sid"]), 0x1E)
    reply = await secure.open(Writer().buffer(inner).buffer(req).data())
    assert reply == struct.pack("<II", 4, check + 1), reply
    r = await secure.call_rmc(11, 4, Writer().list(
        ["prudp:/address=192.168.1.20;port=50000;sid=15;natm=0;natf=0;type=3"], lambda w, u: w.string(u))
        .string("NintendoLoginData").u32(4 + 5 + 8).buffer(Writer().struct(Writer().string("t")).data()).data())
    assert r.u32() == rmc.SUCCESS
    cid, public = r.u32(), r.string()
    return ws, secure, pid, cid, public


async def main():
    host = sys.argv[1] if len(sys.argv) > 1 else "127.0.0.1"
    port = int(sys.argv[2]) if len(sys.argv) > 2 else 28443
    assert kerberos.encrypt(b"key", b"test message").hex() == \
        "7f09479904e21e393b2a6f1ed5b96acc69a869dce66679d0cedb242d", "kerberos test vector"
    token = "MUA3v1.%s.%s" % ("1" + os.urandom(7).hex() + "0", os.urandom(32).hex())
    token = "MUA3v1.%s.%s" % (os.urandom(8).hex(), os.urandom(32).hex())
    for method in (6, 2):
        ws, secure, pid, cid, public = await login(host, port, token, method)
        print("method %d: pid %d, connection id %d, public url %s" % (method, pid, cid, public))
        ws.writer.close()
        await asyncio.sleep(0.2)
    try:
        await login(host, port, token[:-1] + ("0" if token[-1] != "0" else "1"))
        print("FAIL: a wrong secret was accepted")
        sys.exit(1)
    except AssertionError as e:
        print("wrong secret refused (%s)" % e)
    print("OK")


if __name__ == "__main__":
    asyncio.run(main())
