#!/usr/bin/env python3
"""Online server for the MUA3 native port (docs/online.md): the game's original NEX protocol over a WebSocket.

    python server.py --game-main main.bin     listens on 127.0.0.1:28443 (this PC only); the game's access key
                                              is read from your own copy of the game, it is not included here
    python server.py --host 0.0.0.0       the local network too
    python server.py --cert c.pem --key k.pem     TLS (needed by anything but our own ports on a trusted network)

Python 3.8+, standard library only. Logs go to the console: no addresses, no tokens.
"""
import argparse
import asyncio
import logging
import os
import ssl
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from nexsrv import core, prudp, websocket

try:
    from nexsrv import matchmaking
except ImportError:  # (not written yet in the first stage)
    matchmaking = None
try:
    from nexsrv import nat
except ImportError:
    nat = None

log = logging.getLogger("server")

MAX_CONNECTIONS = 2000
MAX_PER_ADDRESS = 16
IDLE_TIMEOUT = 90.0           # the game pings every few seconds
RATE_PER_SECOND = 50          # packets a connection may send, on average
RATE_BURST = 200


class Listener:
    def __init__(self, server):
        self.server = server
        self.total = 0
        self.per_address = {}

    async def handle(self, reader, writer):
        peer = writer.get_extra_info("peername") or ("?", 0)
        ip = peer[0]
        if self.total >= MAX_CONNECTIONS or self.per_address.get(ip, 0) >= MAX_PER_ADDRESS:
            writer.close()
            return
        self.total += 1
        self.per_address[ip] = self.per_address.get(ip, 0) + 1
        conns = {}
        try:
            ws = await websocket.accept(reader, writer)
            if ws is None:
                log.info("a connection did not ask for a WebSocket properly: dropped")
                return
            log.info("websocket open: path %s", ws.path)
            buffer = bytearray()
            tokens, last = float(RATE_BURST), time.monotonic()
            while True:
                data = await asyncio.wait_for(ws.recv(), IDLE_TIMEOUT)
                if data is None:
                    break
                buffer += data
                for p in prudp.split_packets(buffer):
                    now = time.monotonic()
                    tokens = min(RATE_BURST, tokens + (now - last) * RATE_PER_SECOND) - 1
                    last = now
                    if tokens < 0:
                        raise prudp.PacketError("too many packets")
                    key = (p.src_port, p.src_type, p.dst_port)
                    conn = conns.get(key)
                    if conn is None:
                        if p.type != prudp.SYN or len(conns) >= 4:
                            continue
                        conn = self.server.make_connection(ws.send, peer, p.src_port, p.dst_port, p.src_type,
                                                           p.dst_type)
                        if conn is None:
                            continue
                        conns[key] = conn
                    conn.handle(p)
                    if conn.state == "closed":
                        del conns[key]
                await ws.drain()
        except (prudp.PacketError, websocket.ProtocolError) as e:
            log.info("connection dropped: %s", e)
        except (asyncio.TimeoutError, asyncio.IncompleteReadError, ConnectionError, OSError):
            pass
        except Exception:
            log.exception("connection handler")
        finally:
            for conn in list(conns.values()):
                try:
                    conn.close()
                except Exception:
                    log.exception("close")
            self.total -= 1
            self.per_address[ip] -= 1
            if not self.per_address[ip]:
                del self.per_address[ip]
            try:
                writer.close()
            except Exception:
                pass


ACCESS_KEY_OFFSET = 0x196BCE9   # in the decompressed main program of game version 4.0.1 (docs/online.md)


def read_access_key(path):
    """The access key from the player's own copy of the game's main program: 8 hex digits at a known place."""
    with open(path, "rb") as f:
        f.seek(ACCESS_KEY_OFFSET)
        raw = f.read(9)
    if len(raw) != 9 or raw[8] != 0 or any(c not in b"0123456789abcdef" for c in raw[:8]):
        sys.exit("No access key at the expected place in %s (is it the decompressed main of 4.0.1?)" % path)
    return raw[:8].decode("ascii")


async def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=28443)
    ap.add_argument("--host2", help="second address of this machine for the NAT check (the game needs two); "
                                    "default with --host 127.0.0.1: 127.0.0.101")
    ap.add_argument("--access-key", help="the game's NEX access key (or the environment variable NEX_ACCESS_KEY)")
    ap.add_argument("--game-main", help="your own copy of the game's decompressed main program (4.0.1), to read "
                                        "the access key from")
    ap.add_argument("--data", default="data", help="folder for the accounts file")
    ap.add_argument("--cert", help="TLS certificate (PEM)")
    ap.add_argument("--key", help="TLS private key (PEM)")
    ap.add_argument("--guests", action="store_true",
                    help="let clients without one of our tokens in (an emulator), with a pid for that login only")
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args()
    logging.basicConfig(level=logging.DEBUG if args.verbose else logging.INFO,
                        format="%(asctime)s %(name)s: %(message)s", datefmt="%H:%M:%S")
    os.makedirs(args.data, exist_ok=True)
    key = args.access_key or os.environ.get("NEX_ACCESS_KEY") or (read_access_key(args.game_main)
                                                                  if args.game_main else None)
    if not key:
        sys.exit("The game's access key is needed: --game-main <your main program>, --access-key or NEX_ACCESS_KEY. "
                 "It is not shipped with this server.")
    server = core.Server(key, args.data, guests=args.guests)
    if matchmaking:
        matchmaking.install(server)
    if nat:
        nat.install(server)
    ctx = None
    if args.cert:
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(args.cert, args.key)
    listener = Listener(server)
    srv = await asyncio.start_server(listener.handle, args.host, args.port, ssl=ctx, limit=65536)
    tasks = []
    if nat:
        host2 = args.host2 or ("127.0.0.101" if args.host == "127.0.0.1" else None)
        tasks = await nat.start_udp(server, args.host, args.port + 1, args.port + 2, host2)
    log.info("listening on %s:%d (%s)", args.host, args.port, "TLS" if ctx else "no TLS: local use only")
    async with srv:
        await srv.serve_forever()


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        pass
