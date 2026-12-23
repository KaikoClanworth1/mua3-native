#!/usr/bin/env python3
"""Two scripted clients: one makes a lobby, the other finds and joins it; notifications, the host's addresses,
probe forwarding, leaving. Checks the server against the documented formats (start server.py first)."""
import asyncio
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_login import login                   # noqa: E402
from nexsrv import rmc                         # noqa: E402
from nexsrv.streams import Reader, Writer      # noqa: E402


def session(mode, attribs, max_players):
    g = Writer().u32(0).pid(0).pid(0).u16(1).u16(max_players).u32(1).u32(0).u32(0x200 | 0x10).u32(0).string("")
    m = (Writer().u32(mode).list(attribs, lambda w, v: w.u32(v)).bool(True).u32(1).buffer(b"game data").u32(0)
         .u8(100).buffer(b"").u32(0).struct(Writer().u32(0)).u64(0).string("").u32(0).bool(False).bool(False)
         .string(""))
    return Writer().struct(g).struct(m)


def read_session(r):
    _, g = r.struct()
    gid, owner, host = g.u32(), g.pid(), g.pid()
    _, m = r.struct()
    mode = m.u32()
    attribs = m.list(lambda x: x.u32())
    m.bool(), m.u32()
    app = m.buffer()
    count = m.u32()
    m.u8()
    key = m.buffer()
    return dict(gid=gid, owner=owner, host=host, mode=mode, attribs=attribs, app=app, count=count, key=key)


def criteria(attribs, mode):
    c = (Writer().list(attribs, lambda w, v: w.string(v)).string(mode).string("").string("").string("")
         .bool(True).bool(True).bool(False).u32(0).u16(1).struct(Writer().u32(0)).bool(False).bool(False).u32(0)
         .string("").struct(Writer().u32(0).u32(20)))
    return Writer().struct(c)


async def notifications(peer, wait=0.5):
    """Requests the server sent to this client (protocol, method, body reader)."""
    try:
        await asyncio.wait_for(peer._recv(99, False), wait)
    except asyncio.TimeoutError:
        pass
    out = []
    for p in peer.pushed + peer.inbox:
        m = rmc.decode(p.payload)
        if m.request:
            out.append((m.protocol, m.method, Reader(m.body)))
    peer.inbox.clear()
    peer.pushed.clear()
    return out


async def main():
    host = sys.argv[1] if len(sys.argv) > 1 else "127.0.0.1"
    port = int(sys.argv[2]) if len(sys.argv) > 2 else 28443
    tok = lambda: "MUA3v1.%s.%s" % (os.urandom(8).hex(), os.urandom(32).hex())
    ws1, a, pid_a, cid_a, url_a = await login(host, port, tok())
    ws2, b, pid_b, cid_b, url_b = await login(host, port, tok())

    param = Writer().write(session(7, [1, 2, 3, 4, 5, 6], 4).data()).u32(0).u32(0).u32(0).string("hi").u16(1)
    made = read_session(await a.call_rmc(109, 38, Writer().struct(param).data()))
    assert made["owner"] == pid_a and made["host"] == pid_a and len(made["key"]) == 32 and made["count"] == 1, made
    n = await notifications(a)
    assert len(n) == 1 and n[0][:2] == (14, 1), n     # the creator's own "new participant" notice
    print("created lobby", made["gid"])

    found = (await b.call_rmc(109, 52, criteria(["1", "", "", "", "", ""], "7").data())).list(read_session)
    assert [s["gid"] for s in found] == [made["gid"]] and found[0]["key"] == b"", found
    none = (await b.call_rmc(109, 52, criteria(["9", "", "", "", "", ""], "7").data())).list(read_session)
    assert none == []
    print("browse: found by attribute, not found with another; no key for outsiders")

    try:
        await b.call_rmc(21, 41, Writer().u32(made["gid"]).data())
        raise SystemExit("FAIL: an outsider read the host's addresses")
    except AssertionError as e:
        print("outsider refused the host's addresses (%s)" % e)

    jp = (Writer().u32(made["gid"]).u32(0).u32(0).u32(0).u8(0).string("").string("").string("hello").u16(1).u16(0)
          .struct(Writer().u32(0)))
    joined = read_session(await b.call_rmc(109, 39, Writer().struct(jp).data()))
    assert joined["key"] == made["key"] and joined["count"] == 2
    n = await notifications(a)
    assert len(n) == 1 and n[0][:2] == (14, 1), n
    _, ev = n[0][2].struct()
    src, typ, p1, p2 = ev.pid(), ev.u32(), ev.u64(), ev.u64()
    assert (src, typ, p1, p2) == (pid_b, 3001, made["gid"], pid_b), (src, typ, p1, p2)
    print("join: same key for both, owner notified (3001)")

    urls = (await b.call_rmc(21, 41, Writer().u32(made["gid"]).data())).list(lambda x: x.string())
    assert urls and urls[0] == url_a, urls
    await b.call_rmc(3, 3, Writer().list([url_a], lambda w, u: w.string(u)).string(url_b).data())
    n = await notifications(a)
    assert len(n) == 1 and n[0][:2] == (3, 2) and n[0][2].string() == url_b, n
    print("probe request forwarded to the host")

    ws1.writer.close()          # the owner vanishes: the lobby passes to the other player
    n = await notifications(b, 1.0)
    types = []
    for proto, method, body in n:
        _, ev = body.struct()
        ev.pid()
        types.append(ev.u32())
    assert 4000 in types, types
    now = read_session(await b.call_rmc(109, 41, Writer().u32(made["gid"]).data()))
    assert now["owner"] == pid_b and now["count"] == 1, now
    print("owner left: ownership moved (4000)")
    await b.call_rmc(50, 1, Writer().u32(made["gid"]).string("").data())
    try:
        await b.call_rmc(109, 41, Writer().u32(made["gid"]).data())
        raise SystemExit("FAIL: empty lobby still there")
    except AssertionError:
        pass
    print("OK")


if __name__ == "__main__":
    asyncio.run(main())
