"""NAT traversal: the NEX protocol (3) that asks another player's console to start probing, and the two UDP
"NAT check" ports the game uses to learn its own outside address.

The NAT check takes a 16-byte big-endian message (type, outside port, outside address, one more address) and
answers with the sender's address as seen here. Types 2 and 3 ask for an answer from another address / another
port, to find out how strict the player's router is. With one address we can answer type 3 (other port) but not
type 2: the game then takes the router for the stricter kind, which is the safe reading.
"""
import asyncio
import logging
import socket
import struct

from . import rmc
from .streams import Writer, datetime_now, parse_station_url

log = logging.getLogger("nat")

P_NAT = 3
MAX_TARGETS = 16


class NatTraversal:
    def __init__(self, server):
        self.server = server

    def _target(self, url):
        _, params = parse_station_url(url)
        try:
            c = self.server.by_cid.get(int(params.get("RVCID", "0")))
            if c is None:
                c = self.server.clients.get(int(params.get("PID", "0")))
        except ValueError:
            return None
        return c

    def handle(self, client, method, r):
        if client is None:
            raise rmc.RmcError(rmc.ERR_NOT_AUTHENTICATED)
        if method in (1, 3):       # RequestProbeInitiation(Ext)
            targets = r.list(lambda x: x.string())
            probe = r.string() if method == 3 else (client.public_url or (client.urls[0] if client.urls else ""))
            mine = self.server.matchmaking.sessions if hasattr(self.server, "matchmaking") else {}
            sent = 0
            for url in targets[:MAX_TARGETS]:
                t = self._target(url)
                # only towards players sharing a lobby with the caller
                if t and t is not client and any(g in t.gatherings for g in client.gatherings):
                    t.request(P_NAT, 2, Writer().string(probe).data())
                    sent += 1
            log.info("pid %d asked for %d probe(s), %d forwarded", client.pid, len(targets), sent)
            return b""
        if method == 4:            # ReportNATTraversalResult
            cid, ok = r.u32(), r.bool()
            log.info("pid %d: traversal to connection %d %s", client.pid, cid, "worked" if ok else "FAILED")
            return b""
        if method == 5:            # ReportNATProperties
            natm, natf, rtt = r.u32(), r.u32(), r.u32()
            log.info("pid %d: NAT mapping %d, filtering %d", client.pid, natm, natf)
            return b""
        if method == 6:            # GetRelaySignatureKey: no relay here
            return (Writer().s32(0).u64(datetime_now()).string("").u16(0).s32(0).u32(0)).data()
        if method == 7:            # ReportNATTraversalResultDetail
            cid, ok, detail = r.u32(), r.bool(), r.s32()
            log.info("pid %d: traversal to connection %d %s (detail %d)", client.pid, cid,
                     "worked" if ok else "FAILED", detail)
            return b""
        raise rmc.RmcError(rmc.ERR_NOT_IMPLEMENTED)


class NatCheck(asyncio.DatagramProtocol):
    def __init__(self, local_ip):
        self.local_ip = local_ip
        self.other = None        # same address, other port
        self.far = None          # other address, other port
        self.transport = None
        self.count = 0

    def connection_made(self, transport):
        self.transport = transport

    def datagram_received(self, data, addr):
        if len(data) != 16:
            return
        kind = struct.unpack_from(">I", data)[0]
        try:
            ip = struct.unpack(">I", socket.inet_aton(addr[0]))[0]
        except OSError:
            return
        reply = struct.pack(">IIII", kind, addr[1], ip, self.local_ip)
        self.count += 1
        if kind in (1, 4, 5, 101, 103):
            self.transport.sendto(reply, addr)
        elif kind in (3, 102) and self.other and self.other.transport:
            self.other.transport.sendto(reply, addr)
        elif kind == 2 and self.far and self.far.transport:
            self.far.transport.sendto(reply, addr)
        # type 2 (answer from another address) cannot be served with one address: no answer


def install(server):
    nt = NatTraversal(server)
    server.protocols[P_NAT] = nt.handle


async def start_udp(server, host, port1, port2, host2=None):
    loop = asyncio.get_running_loop()
    try:
        local = struct.unpack(">I", socket.inet_aton(host))[0]
    except OSError:
        local = 0
    a, b = NatCheck(local), NatCheck(local)
    a.other, b.other = b, a
    await loop.create_datagram_endpoint(lambda: a, local_addr=(host, port1))
    await loop.create_datagram_endpoint(lambda: b, local_addr=(host, port2))
    out = [a, b]
    if host2 and host2 != host:
        local2 = struct.unpack(">I", socket.inet_aton(host2))[0]
        c, d = NatCheck(local2), NatCheck(local2)
        c.other, d.other = d, c
        a.far, b.far, c.far, d.far = d, c, b, a
        await loop.create_datagram_endpoint(lambda: c, local_addr=(host2, port1))
        await loop.create_datagram_endpoint(lambda: d, local_addr=(host2, port2))
        out += [c, d]
    log.info("NAT check on UDP ports %d and %d, %s", port1, port2,
             "two addresses" if len(out) == 4 else "ONE address: the game will not start its check")
    return out
