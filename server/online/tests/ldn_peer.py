#!/usr/bin/env python3
"""A stand-in for another device on the LAN speaking the ldn_mitm protocol (UDP/TCP 11452), to check the port's
LAN mode without a console or an emulator. Written from the protocol's description, independent of the port's code.

    python ldn_peer.py scan  [--bind 127.0.0.9] [--to 127.0.0.2]     ask for rooms, print what answers
    python ldn_peer.py join  --bind 127.0.0.9 --to 127.0.0.2         join the room hosted at --to, print its updates
    python ldn_peer.py host  --bind 127.0.0.9 --id 0x0100...         offer a room, print who joins

--bind is this peer's own address (one of the PC's, or 127.0.0.x beside games started with MUA3_LAN_IP=127.0.0.y).
"""
import argparse
import os
import select
import socket
import struct
import time

PORT, MAGIC = 11452, 0x11451400
SCAN, SCAN_RESPONSE, CONNECT, SYNC = 0, 1, 2, 3
NETWORK_INFO, NODE_INFO = 0x480, 0x40


def compress(data):
    out = bytearray()
    i = 0
    while i < len(data):
        if data[i]:
            out.append(data[i])
            i += 1
            continue
        run = 1
        while i + run < len(data) and not data[i + run] and run < 256:
            run += 1
        out += bytes((0, run - 1))
        i += run
    return bytes(out)


def decompress(data):
    out = bytearray()
    i = 0
    while i < len(data):
        if data[i]:
            out.append(data[i])
        else:
            i += 1
            out += bytes(data[i] + 1)
        i += 1
    return bytes(out)


def pack(kind, body=b""):
    c = compress(body) if body else b""
    if body and len(c) < len(body):
        return struct.pack("<IBBHHH", MAGIC, kind, 1, len(c), len(body), 0) + c
    return struct.pack("<IBBHHH", MAGIC, kind, 0, len(body), 0, 0) + body


def unpack(buf):
    """(type, body, rest) or None when more bytes are needed."""
    if len(buf) < 12:
        return None
    magic, kind, comp, length, full, _ = struct.unpack_from("<IBBHHH", buf)
    assert magic == MAGIC, "bad magic"
    if len(buf) < 12 + length:
        return None
    body = buf[12:12 + length]
    if comp:
        body = decompress(body)
        assert len(body) == full, "bad decompressed length"
    return kind, body, buf[12 + length:]


def ip_num(text):
    return struct.unpack(">I", socket.inet_aton(text))[0]


def ip_text(num):
    return socket.inet_ntoa(struct.pack(">I", num))


def node(ip, name, node_id=0, connected=1, version=0):
    n = struct.pack("<I", ip_num(ip)) + bytes((2, 0)) + socket.inet_aton(ip) + struct.pack("<bB", node_id, connected)
    n += name.encode()[:32].ljust(33, b"\0") + b"\0" + struct.pack("<h", version)
    return n.ljust(NODE_INFO, b"\0")


def describe(info):
    cid, scene = struct.unpack_from("<Q2xH", info)
    count_max, count = info[0x66], info[0x67]
    lines = ["room: id %#x scene %d, %d of %d players, %d bytes of game data" % (
        cid, scene, count, count_max, struct.unpack_from("<H", info, 0x26A)[0])]
    for i in range(8):
        n = info[0x68 + i * 0x40:0x68 + (i + 1) * 0x40]
        if n[0x0B]:
            lines.append("  node %d: %s  %s  version %d" % (
                i, ip_text(struct.unpack_from("<I", n)[0]), n[0x0C:0x2D].split(b"\0")[0].decode("utf-8", "replace"),
                struct.unpack_from("<h", n, 0x2E)[0]))
    return "\n".join(lines)


def scan(args):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    s.bind((args.bind, 0))
    s.sendto(pack(SCAN), (args.to, PORT))
    end = time.time() + 1.5
    rooms = {}
    while time.time() < end:
        if select.select([s], [], [], 0.1)[0]:
            data, src = s.recvfrom(2048)
            kind, body, _ = unpack(data)
            if kind == SCAN_RESPONSE and len(body) == NETWORK_INFO:
                rooms[src[0]] = body
    for src, info in rooms.items():
        print("answer from", src)
        print(describe(info))
    print("%d room(s)" % len(rooms))
    return rooms


def join(args):
    s = socket.create_connection((args.to, PORT), 3, source_address=(args.bind, 0))
    s.sendall(pack(CONNECT, node(args.bind, args.name, 0, 1, args.version)))
    buf = b""
    end = time.time() + args.seconds
    s.settimeout(0.5)
    updates = 0
    while time.time() < end:
        try:
            data = s.recv(4096)
        except socket.timeout:
            continue
        if not data:
            print("the host closed the connection")
            break
        buf += data
        while True:
            m = unpack(buf)
            if not m:
                break
            kind, body, buf = m
            if kind == SYNC and len(body) == NETWORK_INFO:
                updates += 1
                print("update %d" % updates)
                print(describe(body))
    s.close()
    print("%d update(s)" % updates)


def host(args):
    info = bytearray(NETWORK_INFO)
    struct.pack_into("<Q2xH", info, 0, int(args.id, 0), args.scene)
    info[0x10:0x20] = os.urandom(16)
    info[0x20:0x26] = bytes((2, 0)) + socket.inet_aton(args.bind)
    info[0x26] = 32
    info[0x27:0x47] = b"12345678" * 4
    struct.pack_into("<hbB", info, 0x48, 6, 3, 2)
    info[0x66], info[0x67] = 4, 1
    info[0x68:0xA8] = node(args.bind, args.name, 0, 1, args.version)
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp.bind((args.bind, PORT))
    tcp = socket.socket()
    tcp.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    tcp.bind((args.bind, PORT))
    tcp.listen(8)
    seats = {}   # socket -> [node index, buffer]
    print("hosting on %s; waiting %d s" % (args.bind, args.seconds))
    end = time.time() + args.seconds

    def sync():
        info[0x67] = 1 + len([1 for v in seats.values() if v[0]])
        for c in list(seats):
            if seats[c][0]:
                c.sendall(pack(SYNC, bytes(info)))

    while time.time() < end:
        ready = select.select([udp, tcp] + list(seats), [], [], 0.2)[0]
        for r in ready:
            if r is udp:
                data, src = udp.recvfrom(2048)
                if unpack(data)[0] == SCAN:
                    udp.sendto(pack(SCAN_RESPONSE, bytes(info)), src)
                    print("scan from", src[0])
            elif r is tcp:
                c, src = tcp.accept()
                seats[c] = [0, b""]
            else:
                data = r.recv(4096)
                if not data:
                    i = seats.pop(r)[0]
                    if i:
                        info[0x68 + i * 0x40 + 0x0B] = 0
                        print("node %d left" % i)
                        sync()
                    continue
                seats[r][1] += data
                m = unpack(seats[r][1])
                if m and m[0] == CONNECT and len(m[1]) == NODE_INFO:
                    used = {v[0] for v in seats.values()}
                    i = next(k for k in range(1, 8) if k not in used)
                    seats[r] = [i, m[2]]
                    n = bytearray(m[1])
                    n[0x0A], n[0x0B] = i, 1
                    info[0x68 + i * 0x40:0x68 + (i + 1) * 0x40] = n
                    print("joined as node %d:" % i)
                    sync()
                    print(describe(bytes(info)))


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("mode", choices=["scan", "join", "host"])
    ap.add_argument("--bind", default="127.0.0.9")
    ap.add_argument("--to", default="127.0.0.2")
    ap.add_argument("--name", default="Peer")
    ap.add_argument("--version", type=int, default=0)
    ap.add_argument("--id", default="0", help="host: the game's local communication id")
    ap.add_argument("--scene", type=int, default=0)
    ap.add_argument("--seconds", type=int, default=20)
    a = ap.parse_args()
    {"scan": scan, "join": join, "host": host}[a.mode](a)
