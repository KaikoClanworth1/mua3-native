"""The server's shared state and the two login protocols (Authentication on virtual port 1, Secure Connection on
port 2). Matchmaking and NAT traversal register themselves in Server.protocols (matchmaking.py, nat.py).

Privacy: addresses are kept in memory only (limits, and the players' own station addresses, which the protocol
hands to the peers they are about to play with). Logs name players by pid and never contain addresses or tokens.
"""
import hashlib
import hmac
import json
import logging
import os
import re
import struct
import time

from . import kerberos, prudp, rmc
from .streams import Reader, StreamError, Writer, datetime_now, make_station_url, parse_station_url

log = logging.getLogger("nex")

PROTO_AUTH, PROTO_SECURE, PROTO_NOTIFICATION = 10, 11, 14
BUILD_NAME = "branch:mua3-native/online build:4_0_0_0_0"
TOKEN_RE = re.compile(r"^MUA3v1\.([0-9a-f]{16})\.([0-9a-f]{64})$")
FIRST_PID = 1000


class Accounts:
    """The server's own accounts: account id -> pid and a hash of the account's secret. Made at first login."""

    def __init__(self, path):
        self.path = path
        self.by_id = {}
        self.next_pid = FIRST_PID
        if path and os.path.exists(path):
            with open(path, "r", encoding="utf-8") as f:
                d = json.load(f)
            self.by_id = d.get("accounts", {})
            self.next_pid = int(d.get("next_pid", FIRST_PID))

    def _save(self):
        if not self.path:
            return
        tmp = self.path + ".tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump({"accounts": self.by_id, "next_pid": self.next_pid}, f)
        os.replace(tmp, self.path)

    def login(self, token, max_accounts):
        """The pid for a token, or None when it is refused."""
        m = TOKEN_RE.match(token)
        if not m:
            return None
        acc, secret = m.group(1), m.group(2)
        digest = hashlib.sha256(bytes.fromhex(secret)).hexdigest()
        have = self.by_id.get(acc)
        if have:
            return have["pid"] if hmac.compare_digest(have["key"], digest) else None
        if len(self.by_id) >= max_accounts:
            return None
        pid = self.next_pid
        self.next_pid += 1
        self.by_id[acc] = {"pid": pid, "key": digest}
        self._save()
        return pid


def _private(text):
    """An IPv4 address of this machine or a private network (where a client's own claim about its address is fine)."""
    try:
        b = [int(x) for x in text.split(".")]
    except ValueError:
        return False
    return len(b) == 4 and (b[0] in (10, 127) or (b[0] == 172 and 16 <= b[1] <= 31) or (b[0] == 192 and b[1] == 168))


class Client:
    """A logged-in player: the secure connection and what it registered."""

    def __init__(self, server, conn, pid, session_key, address):
        self.server = server
        self.conn = conn
        self.pid = pid
        self.session_key = session_key
        self.address = address        # (ip text, tcp port): memory only
        self.cid = 0
        self.urls = []                # the station urls it registered (text)
        self.public_url = ""
        self.local_address = ""
        self.call_id = 0
        self.gatherings = set()

    def visible_address(self, claimed):
        """The address other players are given for this one: the one we see, except between private or loopback
        addresses (a LAN, or several games on one PC), where the game's own claim is the useful one."""
        seen = self.address[0]
        return claimed if claimed != seen and _private(seen) and _private(claimed) else seen

    def replace_url(self, old, new):
        """The game's ReplaceURL after its NAT check: its public URL gets its real UDP port and connection id.
        The address in it is the client's claim: from a public address only the address we see is accepted."""
        scheme, params = parse_station_url(new)
        if not scheme or not params.get("port", "").isdigit() or not 0 < int(params["port"]) < 65536:
            raise rmc.RmcError(rmc.ERR_INVALID_ARGUMENT)
        params["address"] = self.visible_address(params.get("address", ""))
        params["type"] = 2 if params["address"] == self.local_address else 3
        params["PID"] = self.pid
        if self.cid:
            params["RVCID"] = self.cid
        new = make_station_url(scheme, params)
        o = parse_station_url(old)[1]
        key = lambda q: (q.get("port"), q.get("sid"))
        self.urls = [u for u in self.urls if key(parse_station_url(u)[1]) != key(o)]
        self.public_url = new

    def notify(self, source_pid, type_, param1=0, param2=0, text="", param3=0):
        """An unsolicited NotificationEvent (protocol 14, method 1)."""
        body = (Writer().pid(source_pid).u32(type_).u64(param1).u64(param2).string(text).u64(param3)
                .u32(0))  # (an empty map: the structure's revision 1)
        self.request(PROTO_NOTIFICATION, 1, Writer().struct(body, 1).data())

    def request(self, protocol, method, body):
        self.call_id += 1
        self.conn.send_message(rmc.request(protocol, self.call_id, method, body))


class Server:
    def __init__(self, access_key, data_dir=None, max_accounts=100000, guests=False):
        self.access_key = access_key.encode("ascii")
        self.tickets = kerberos.TicketMaker()
        self.accounts = Accounts(os.path.join(data_dir, "accounts.json") if data_dir else None)
        self.max_accounts = max_accounts
        self.guests = guests
        self.guest_pid = 0x4000000000000000
        self.clients = {}            # pid -> Client
        self.by_cid = {}             # connection id -> Client
        self.next_cid = 1
        self.protocols = {PROTO_AUTH: self._auth, PROTO_SECURE: self._secure}
        self.on_logout = []          # callbacks(client)
        self.started = time.time()

    # ------------------------------------------------------------ connections
    def make_connection(self, send, address, client_port, server_port, client_type, server_type):
        if server_port == prudp.PORT_AUTH:
            return prudp.Connection(send, self.access_key, client_port, server_port, client_type, server_type,
                                    lambda c, payload: b"", self._auth_message, lambda c: None)
        if server_port == prudp.PORT_SECURE:
            conn = prudp.Connection(send, self.access_key, client_port, server_port, client_type, server_type,
                                    self._secure_connect, self._secure_message, self._secure_close)
            conn.address = address
            return conn
        return None

    def _secure_connect(self, conn, payload):
        try:
            r = Reader(payload)
            inner = r.buffer()
            request = r.buffer()
        except StreamError:
            return None
        opened = self.tickets.open(inner)
        if not opened:
            log.info("secure connect refused: bad or old ticket")
            return None
        pid, session_key = opened
        data = kerberos.decrypt(session_key, request)
        if data is None or len(data) != 16:
            return None
        user, cid, check = struct.unpack("<QII", data)
        if user != pid:
            return None
        old = self.clients.get(pid)
        if old:  # a second login of the same account replaces the first
            old.conn.close()
        client = Client(self, conn, pid, session_key, conn.address)
        conn.user = client
        self.clients[pid] = client
        log.info("pid %d connected (%d online)", pid, len(self.clients))
        return Writer().buffer(struct.pack("<I", (check + 1) & 0xFFFFFFFF)).data()

    def _secure_close(self, conn):
        client = conn.user
        if not client or self.clients.get(client.pid) is not client:
            return
        for cb in self.on_logout:
            try:
                cb(client)
            except Exception:
                log.exception("logout handler")
        del self.clients[client.pid]
        self.by_cid.pop(client.cid, None)
        log.info("pid %d left (%d online)", client.pid, len(self.clients))

    # ------------------------------------------------------------ rmc
    def _auth_message(self, conn, data):
        self._dispatch(conn, None, data, auth=True)

    def _secure_message(self, conn, data):
        self._dispatch(conn, conn.user, data, auth=False)

    def _dispatch(self, conn, client, data, auth):
        try:
            m = rmc.decode(data)
        except StreamError:
            raise prudp.PacketError("bad rmc message")
        if not m.request:
            log.debug("answer to our call %d: %s", m.call_id, "error %#x" % m.error if m.error else "ok")
            return
        handler = self.protocols.get(m.protocol)
        if auth != (m.protocol == PROTO_AUTH):
            handler = None
        if handler is None:
            log.info("unknown protocol %d method %d (%d bytes)%s", m.protocol, m.method, len(m.body),
                     "" if auth else " body " + m.body[:256].hex())
            code = rmc.ERR_NOT_IMPLEMENTED
            body = None
        else:
            try:
                body = handler(conn if auth else client, m.method, Reader(m.body))
                code = 0
            except rmc.RmcError as e:
                body, code = None, e.code
            except StreamError:
                log.info("protocol %d method %d: malformed request", m.protocol, m.method)
                body, code = None, rmc.ERR_INVALID_ARGUMENT
        if not auth:
            # development trace (--verbose): which call, sizes, outcome; bodies may hold addresses, so never at info
            log.debug("pid %s: protocol %d method %d (%d bytes) -> %s%s", getattr(client, "pid", "?"), m.protocol,
                      m.method, len(m.body), "%d bytes" % len(body) if body is not None else "error %#x" % code,
                      "  request " + m.body[:400].hex() if log.isEnabledFor(logging.DEBUG) else "")
        if m.protocol in rmc.NO_RESPONSE:
            return
        if body is None:
            conn.send_message(rmc.error(m.protocol, m.call_id, code or rmc.ERR_NOT_IMPLEMENTED))
        else:
            conn.send_message(rmc.success(m.protocol, m.call_id, m.method, body))

    # ------------------------------------------------------------ Authentication (10)
    def _pid_for(self, token):
        pid = self.accounts.login(token, self.max_accounts)
        if pid is None and self.guests:
            # a client without one of our tokens (an emulator): a pid for this login only
            self.guest_pid += 1
            pid = self.guest_pid
        return pid

    def _read_auth_info(self, r):
        """The token inside an AnyDataHolder('AuthenticationInfo'), or ''."""
        name = r.string()
        holder = Reader(r.read(r.u32()))
        if name != "AuthenticationInfo":
            return ""
        inner = Reader(holder.buffer())
        inner.struct()                 # Data
        _, info = inner.struct()
        token = info.string()
        ngs = info.u32()
        log.info("login: ngs version %d, token type %d", ngs, info.u8())
        return token

    def _secure_url(self):
        return make_station_url("prudps", {"PID": kerberos.RENDEZVOUS_PID, "sid": prudp.PORT_SECURE, "stream": 10,
                                           "type": 2, "address": "0.0.0.1", "port": 1, "CID": 1})

    def _auth(self, conn, method, r):
        if method == 2:    # ValidateAndRequestTicketWithCustomData (NEX 4.0 - 4.3)
            r.string()     # the user name the client claims: not trusted, the token decides
            pid = self._pid_for(self._read_auth_info(r))
            log.info("login method 2: %s", "pid %d" % pid if pid else "refused")
            if pid is None:
                raise rmc.RmcError(rmc.ERR_INVALID_PASSWORD)
            ticket, source_key = self.tickets.make(pid)
            data = (Writer().string(self._secure_url()).u32(0).string("prudp:/").u64(datetime_now()))
            return (Writer().u32(rmc.SUCCESS).pid(pid).buffer(ticket).struct(data, 1).string(BUILD_NAME)
                    .string(source_key).data())
        if method == 6:    # ValidateAndRequestTicketWithParam (NEX 4.4+)
            _, p = r.struct()
            platform = p.u32()
            p.string()
            token = self._read_auth_info(p)
            p.bool()
            general, custom = p.u32(), p.u32()
            pid = self._pid_for(token)
            log.info("login method 6: platform %d, NEX version %d, client version %d: %s", platform, general, custom,
                     "pid %d" % pid if pid else "refused")
            if pid is None:
                raise rmc.RmcError(rmc.ERR_INVALID_PASSWORD)
            ticket, source_key = self.tickets.make(pid)
            body = (Writer().pid(pid).buffer(ticket).string(self._secure_url()).u64(datetime_now())
                    .string(BUILD_NAME).string(source_key))
            return Writer().struct(body).data()
        if method == 3:    # RequestTicket: only for a ticket to another server, which we do not have
            raise rmc.RmcError(rmc.ERR_ACCESS_DENIED)
        log.info("authentication method %d not handled", method)
        raise rmc.RmcError(rmc.ERR_NOT_IMPLEMENTED)

    # ------------------------------------------------------------ Secure Connection (11)
    def _read_urls(self, r):
        urls = r.list(lambda x: x.string())
        if len(urls) > 8:
            raise StreamError("too many urls")
        return urls

    def _register(self, client, urls):
        if not client.cid:
            client.cid = self.next_cid
            self.next_cid = self.next_cid % 0xFFFFFFF0 + 1
            self.by_cid[client.cid] = client
        client.urls = urls
        scheme, params = parse_station_url(urls[0]) if urls else ("prudp", {})
        local = client.local_address = params.get("address", "")
        params["address"] = client.visible_address(local)
        params["PID"] = client.pid
        params["RVCID"] = client.cid
        params["type"] = 3 if local and local != params["address"] else 2
        client.public_url = make_station_url(scheme or "prudp", params)
        log.info("pid %d registered %d station url(s), connection id %d; keys %s", client.pid, len(urls), client.cid,
                 sorted(k for k in params if k not in ("address", "port")))
        return Writer().u32(rmc.SUCCESS).u32(client.cid).string(client.public_url).data()

    def _secure(self, client, method, r):
        if client is None:
            raise rmc.RmcError(rmc.ERR_NOT_AUTHENTICATED)
        if method in (1, 4):       # Register, RegisterEx (the extra login data is not needed)
            return self._register(client, self._read_urls(r))
        if method in (2, 3):       # RequestConnectionData, RequestUrls
            cid = r.u32()
            pid = r.u64() if r.left() >= 8 else r.u32()
            target = self.by_cid.get(cid)
            urls = target.urls if target and target.pid == pid else []
            w = Writer().bool(bool(urls))
            if method == 3:
                return w.list(urls, lambda x, u: x.string(u)).data()
            return w.list(urls, lambda x, u: x.struct(Writer().string(u).u32(cid))).data()
        if method == 5:            # TestConnectivity
            return b""
        if method == 6:            # UpdateURLs
            client.urls = self._read_urls(r)
            return b""
        if method == 7:            # ReplaceURL
            old, new = r.string(), r.string()
            client.replace_url(old, new)
            return b""
        if method == 8:            # SendReport
            return b""
        raise rmc.RmcError(rmc.ERR_NOT_IMPLEMENTED)
