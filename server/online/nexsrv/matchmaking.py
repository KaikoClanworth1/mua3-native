"""Lobbies: NEX's MatchMaking (21), MatchMakingExt (50) and MatchmakeExtension (109) protocols.

A lobby is a "matchmake session" (a gathering): owner, host, participants, the game's own attributes and
application data (which the server stores and filters on but does not interpret), and a session key the server
makes, with which the players' consoles encrypt their peer-to-peer traffic.

Rules against misuse: only the owner changes or closes a lobby, only participants read its key and addresses,
sizes and counts are bounded, and a player's lobbies end when its connection does.
"""
import logging
import os
import secrets

from . import rmc
from .streams import Reader, StreamError, Writer, datetime_now

log = logging.getLogger("match")

P_MATCHMAKING, P_MATCHMAKING_EXT, P_MATCHMAKE_EXTENSION = 21, 50, 109

MAX_SESSIONS = 5000
MAX_SESSIONS_PER_CLIENT = 4
MAX_PARTICIPANTS = 32
MAX_ATTRIBS = 16
MAX_APP_BUFFER = 4096
MAX_RESULTS = 100

N_NEW_PARTICIPANT, N_CANCELLED, N_DISCONNECTED, N_ENDED = 3001, 3002, 3007, 3008
N_OWNER_CHANGED, N_UNREGISTERED, N_HOST_CHANGED = 4000, 109000, 110000
N_SYSTEM_PASSWORD_SET, N_SYSTEM_PASSWORD_CLEARED = 120000, 121000

FLAG_MIGRATE_OWNER = 0x10
SYSTEM_GLOBAL, SYSTEM_FRIENDS = 1, 2


class Session:
    def __init__(self):
        self.gid = 0
        self.owner = 0
        self.host = 0
        self.min_participants = 0
        self.max_participants = 0
        self.policy = 1
        self.policy_arg = 0
        self.flags = 0
        self.state = 0
        self.description = ""
        self.game_mode = 0
        self.attribs = [0] * 6
        self.open = True
        self.system_type = 0
        self.app_buffer = b""
        self.progress = 100
        self.key = b""
        self.option0 = 0
        self.param = b"\0\0\0\0"       # the MatchmakeParam map, kept as sent
        self.started = 0
        self.user_password = ""
        self.refer_gid = 0
        self.user_password_enabled = False
        self.system_password = ""
        self.codeword = ""
        self.participants = {}          # pid -> how many players it brought (itself and local guests)

    def count(self):
        return sum(self.participants.values())

    # ---- wire form
    def read(self, r):
        """Fills in what a client may set, from Gathering + MatchmakeSession structures."""
        _, g = r.struct()
        self.claimed_gid = g.u32()
        g.pid(), g.pid()
        self.min_participants, self.max_participants = g.u16(), g.u16()
        self.policy, self.policy_arg, self.flags, self.state = g.u32(), g.u32(), g.u32(), g.u32()
        self.description = g.string()[:256]
        _, m = r.struct()
        self.game_mode = m.u32()
        self.attribs = m.list(lambda x: x.u32())
        self.open = m.bool()
        self.system_type = m.u32()
        self.app_buffer = m.buffer()
        m.u32()                          # participation count: ours to say
        self.progress = m.u8()
        m.buffer()                       # session key: ours to make
        self.option0 = m.u32()
        _, p = m.struct()
        self.param = p.read(p.left())
        self.started = m.u64()
        self.user_password = m.string()[:64]
        self.refer_gid = m.u32()
        self.user_password_enabled = m.bool()
        m.bool()                         # system password: set by its own call
        self.codeword = m.string()[:64] if m.left() else ""
        if (len(self.attribs) > MAX_ATTRIBS or len(self.app_buffer) > MAX_APP_BUFFER or len(self.param) > 1024
                or not 0 < self.max_participants <= MAX_PARTICIPANTS):
            raise StreamError("session out of bounds")
        return self

    def write(self, w, with_key):
        g = (Writer().u32(self.gid).pid(self.owner).pid(self.host).u16(self.min_participants)
             .u16(self.max_participants).u32(self.policy).u32(self.policy_arg).u32(self.flags).u32(self.state)
             .string(self.description))
        m = (Writer().u32(self.game_mode).list(self.attribs, lambda x, v: x.u32(v)).bool(self.open)
             .u32(self.system_type).buffer(self.app_buffer).u32(self.count()).u8(self.progress)
             .buffer(self.key if with_key else b"").u32(self.option0).struct(self.param).u64(self.started)
             .string(self.user_password if with_key else "").u32(self.refer_gid).bool(self.user_password_enabled)
             .bool(bool(self.system_password)).string(self.codeword))
        return w.struct(g).struct(m)

    def holder(self, w, with_key):
        body = self.write(Writer(), with_key).data()
        return w.string("MatchmakeSession").u32(len(body) + 4).buffer(body)


def _in_range(text, value):
    """A search criterion: '' anything, 'n' exactly n, 'a,b' from a to b."""
    if text == "":
        return True
    try:
        if "," in text:
            lo, hi = text.split(",", 1)
            return int(lo) <= value <= int(hi)
        return int(text) == value
    except ValueError:
        return False


class Criteria:
    def read(self, r):
        _, c = r.struct()
        self.attribs = c.list(lambda x: x.string())
        self.game_mode = c.string()
        self.min_participants, self.max_participants = c.string(), c.string()
        self.system_type = c.string()
        self.vacant_only, self.exclude_locked, self.exclude_non_host = c.bool(), c.bool(), c.bool()
        self.selection = c.u32()
        self.vacant = c.u16()
        c.struct()
        self.exclude_user_password, self.exclude_system_password = c.bool(), c.bool()
        self.refer_gid = c.u32()
        self.codeword = c.string()
        self.offset, self.size = 0, 10
        if c.left():
            _, rr = c.struct()
            self.offset, self.size = rr.u32(), rr.u32()
            if self.offset == 0xFFFFFFFF:      # what the game sends: no offset
                self.offset = 0
        if len(self.attribs) > MAX_ATTRIBS:
            raise StreamError("criteria out of bounds")
        return self

    def matches(self, s):
        for i, a in enumerate(self.attribs):
            if not _in_range(a, s.attribs[i] if i < len(s.attribs) else 0):
                return False
        if not (_in_range(self.game_mode, s.game_mode) and _in_range(self.system_type, s.system_type)
                and _in_range(self.min_participants, s.min_participants)
                and _in_range(self.max_participants, s.max_participants)):
            return False
        if self.vacant_only and s.count() + max(self.vacant, 1) > s.max_participants:
            return False
        if self.exclude_locked and not s.open:
            return False
        if self.exclude_user_password and s.user_password_enabled:
            return False
        if self.exclude_system_password and s.system_password:
            return False
        if self.codeword and self.codeword != s.codeword:
            return False
        if self.refer_gid and self.refer_gid != s.refer_gid:
            return False
        return True


class Matchmaking:
    def __init__(self, server):
        self.server = server
        self.sessions = {}
        self.next_gid = secrets.randbelow(1 << 20) + 1

    # ------------------------------------------------------------ helpers
    def _get(self, gid):
        s = self.sessions.get(gid)
        if s is None:
            raise rmc.RmcError(rmc.ERR_SESSION_VOID)
        return s

    def _member(self, client, gid):
        s = self._get(gid)
        if client.pid not in s.participants:
            raise rmc.RmcError(rmc.ERR_NOT_PARTICIPATED)
        return s

    def _owned(self, client, gid):
        s = self._get(gid)
        if s.owner != client.pid:
            raise rmc.RmcError(rmc.ERR_PERMISSION_DENIED)
        return s

    def _notify(self, s, type_, source, param2=0, text="", param3=0, only=None, skip=None):
        for pid in ([only] if only else list(s.participants)):
            if pid == skip:
                continue
            c = self.server.clients.get(pid)
            if c:
                c.notify(source, type_, s.gid, param2, text, param3)

    def _create(self, client, s, count):
        if len(self.sessions) >= MAX_SESSIONS or len(client.gatherings) >= MAX_SESSIONS_PER_CLIENT:
            raise rmc.RmcError(rmc.ERR_LIMIT_EXCEEDED)
        while self.next_gid in self.sessions:
            self.next_gid = self.next_gid % 0x7FFFFFF0 + 1
        s.gid = self.next_gid
        self.next_gid = self.next_gid % 0x7FFFFFF0 + 1
        s.owner = s.host = client.pid
        s.key = os.urandom(32)
        s.started = datetime_now()
        s.participants = {client.pid: max(1, min(count, s.max_participants))}
        self.sessions[s.gid] = s
        client.gatherings.add(s.gid)
        log.info("pid %d created lobby %d: mode %d, attributes %s, max %d, system type %d, flags %#x, "
                 "%d bytes of game data", client.pid, s.gid, s.game_mode, s.attribs, s.max_participants,
                 s.system_type, s.flags, len(s.app_buffer))
        # the creator's own "new participant" notice: the game waits for it before it sets up its side of the
        # peer-to-peer session (its create job's "WaitNotification" step; without it the game gives up after 10 s)
        self._notify(s, N_NEW_PARTICIPANT, client.pid, client.pid, "", s.count(), only=client.pid)
        return s

    def _join(self, client, s, count=1, message="", user_password=None, system_password=None):
        if client.pid in s.participants:
            raise rmc.RmcError(rmc.ERR_ALREADY_PARTICIPATED)
        if len(client.gatherings) >= MAX_SESSIONS_PER_CLIENT:
            raise rmc.RmcError(rmc.ERR_LIMIT_EXCEEDED)
        if not s.open:
            raise rmc.RmcError(rmc.ERR_SESSION_CLOSED)
        count = max(1, count)
        if s.count() + count > s.max_participants:
            raise rmc.RmcError(rmc.ERR_SESSION_FULL)
        if s.user_password_enabled and user_password is not None and user_password != s.user_password:
            raise rmc.RmcError(rmc.ERR_USER_PASSWORD_UNMATCH)
        if s.system_password and system_password is not None and system_password != s.system_password:
            raise rmc.RmcError(rmc.ERR_SYSTEM_PASSWORD_UNMATCH)
        s.participants[client.pid] = count
        client.gatherings.add(s.gid)
        log.info("pid %d joined lobby %d (%d of %d)", client.pid, s.gid, s.count(), s.max_participants)
        # Everyone in the lobby hears of the new player (the joiner too: its join job waits for its own notice),
        # and the joiner hears of everyone who was already there: the game keeps its own list of the lobby's
        # players from these notices, and refuses to connect to a player (the host) who is not on it.
        self._notify(s, N_NEW_PARTICIPANT, client.pid, client.pid, message[:256], s.count())
        for pid, n in list(s.participants.items()):
            if pid != client.pid:
                self._notify(s, N_NEW_PARTICIPANT, pid, pid, "" if n == 1 else str(n), s.count(), only=client.pid)
        return s

    def _delete(self, s, source):
        self._notify(s, N_UNREGISTERED, source, skip=source)
        for pid in s.participants:
            c = self.server.clients.get(pid)
            if c:
                c.gatherings.discard(s.gid)
        self.sessions.pop(s.gid, None)
        log.info("lobby %d closed", s.gid)

    def _leave(self, client, s, type_, message=""):
        if client.pid not in s.participants:
            return
        del s.participants[client.pid]
        client.gatherings.discard(s.gid)
        log.info("pid %d left lobby %d (%d remain)", client.pid, s.gid, len(s.participants))
        if not s.participants:
            self.sessions.pop(s.gid, None)
            return
        if s.owner == client.pid:
            if not s.flags & FLAG_MIGRATE_OWNER:
                self._delete(s, client.pid)
                return
            new = s.host if s.host in s.participants else next(iter(s.participants))
            s.owner = new
            self._notify(s, N_OWNER_CHANGED, client.pid, new)
        if s.host == client.pid:
            s.host = s.owner
        self._notify(s, type_, client.pid, client.pid, message[:256], only=s.owner)

    def logout(self, client):
        for gid in list(client.gatherings):
            s = self.sessions.get(gid)
            if s:
                self._leave(client, s, N_DISCONNECTED)

    def _urls(self, pid):
        c = self.server.clients.get(pid)
        if not c:
            return []
        return ([c.public_url] if c.public_url else []) + [u for u in c.urls if u != c.public_url]

    def _browse(self, client, crit, friends_ok=False):
        out = []
        for s in self.sessions.values():
            if s.system_type == SYSTEM_FRIENDS and not friends_ok:
                continue
            if crit.matches(s):
                out.append(s)
        return out[crit.offset:crit.offset + min(crit.size, MAX_RESULTS)]

    def _auto(self, client, template, criteria, count, message):
        for crit in criteria:
            for s in self._browse(client, crit):
                if client.pid not in s.participants and s.open and s.count() + count <= s.max_participants \
                        and not s.user_password_enabled and not s.system_password:
                    return self._join(client, s, count, message)
        return self._create(client, template, count)

    @staticmethod
    def _template_criteria(t):
        c = Criteria()
        c.attribs = [str(a) for a in t.attribs]
        c.game_mode, c.system_type = str(t.game_mode), str(t.system_type)
        c.min_participants = c.max_participants = ""
        c.vacant_only, c.exclude_locked, c.exclude_non_host = True, True, False
        c.selection, c.vacant = 0, 1
        c.exclude_user_password = c.exclude_system_password = True
        c.refer_gid, c.codeword, c.offset, c.size = 0, t.codeword, 0, MAX_RESULTS
        return c

    @staticmethod
    def _read_holder(r):
        name = r.string()
        body = Reader(Reader(r.read(r.u32())).buffer())
        if name != "MatchmakeSession":
            raise rmc.RmcError(rmc.ERR_INVALID_ARGUMENT)
        return Session().read(body)

    # ------------------------------------------------------------ MatchMaking (21)
    def matchmaking(self, client, method, r):
        if client is None:
            raise rmc.RmcError(rmc.ERR_NOT_AUTHENTICATED)
        if method in (2, 33):      # UnregisterGathering, DeleteGathering
            self._delete(self._owned(client, r.u32()), client.pid)
            return Writer().bool(True).data()
        if method == 12:           # CancelParticipation
            gid, msg = r.u32(), r.string()
            self._leave(client, self._member(client, gid), N_CANCELLED, msg)
            return Writer().bool(True).data()
        if method == 13:           # GetParticipants
            s = self._member(client, r.u32())
            return Writer().list(list(s.participants), lambda w, p: w.pid(p)).data()
        if method == 16:           # GetParticipantsURLs
            s = self._member(client, r.u32())
            urls = [u for pid in s.participants for u in self._urls(pid)]
            return Writer().list(urls, lambda w, u: w.string(u)).data()
        if method == 21:           # FindBySingleID
            s = self.sessions.get(r.u32())
            if not s:
                raise rmc.RmcError(rmc.ERR_SESSION_VOID)
            return s.holder(Writer().bool(True), client.pid in s.participants).data()
        if method in (38, 39):     # RegisterLocalURL(s): the urls are already ours from the secure protocol
            return b""
        if method in (40, 42):     # UpdateSessionHostV1, UpdateSessionHost
            gid = r.u32()
            migrate_owner = r.bool() if method == 42 and r.left() else False
            s = self._member(client, gid)
            s.host = client.pid
            if migrate_owner and s.owner != client.pid:
                old, s.owner = s.owner, client.pid
                self._notify(s, N_OWNER_CHANGED, old, client.pid)
            self._notify(s, N_HOST_CHANGED, client.pid, client.pid, skip=client.pid)
            log.info("pid %d is now host of lobby %d", client.pid, gid)
            return b""
        if method == 41:           # GetSessionURLs: the host's addresses, for a participant
            s = self._member(client, r.u32())
            return Writer().list(self._urls(s.host), lambda w, u: w.string(u)).data()
        if method in (43, 44):     # UpdateGatheringOwnership, MigrateGatheringOwnership
            gid = r.u32()
            s = self._member(client, gid)
            candidates = r.list(lambda x: x.pid()) if method == 44 else [client.pid]
            new = next((p for p in candidates if p in s.participants), None)
            if new is None or (s.owner != client.pid and s.owner in s.participants
                               and self.server.clients.get(s.owner)):
                # only the owner hands a lobby on, unless the owner is gone
                if method == 43:
                    return Writer().bool(False).data()
                raise rmc.RmcError(rmc.ERR_PERMISSION_DENIED)
            old, s.owner = s.owner, new
            self._notify(s, N_OWNER_CHANGED, old, new)
            return Writer().bool(True).data() if method == 43 else b""
        log.info("MatchMaking method %d not handled, body %s", method, r.data[:128].hex())
        raise rmc.RmcError(rmc.ERR_NOT_IMPLEMENTED)

    # ------------------------------------------------------------ MatchMakingExt (50)
    def matchmaking_ext(self, client, method, r):
        if client is None:
            raise rmc.RmcError(rmc.ERR_NOT_AUTHENTICATED)
        if method == 1:            # EndParticipation
            gid, msg = r.u32(), r.string()
            s = self.sessions.get(gid)
            if s:
                self._leave(client, s, N_ENDED, msg)
            return Writer().bool(True).data()
        if method == 2:            # GetParticipants
            s = self._member(client, r.u32())
            return Writer().list(list(s.participants), lambda w, p: w.pid(p)).data()
        if method == 4:            # GetParticipantsURLs
            gids = r.list(lambda x: x.u32())
            out = []
            for gid in gids[:8]:
                s = self.sessions.get(gid)
                if s and client.pid in s.participants:
                    out.append((gid, [u for pid in s.participants for u in self._urls(pid)]))
            return Writer().list(out, lambda w, e: w.struct(
                Writer().u32(e[0]).list(e[1], lambda x, u: x.string(u)))).data()
        log.info("MatchMakingExt method %d not handled, body %s", method, r.data[:128].hex())
        raise rmc.RmcError(rmc.ERR_NOT_IMPLEMENTED)

    # ------------------------------------------------------------ MatchmakeExtension (109)
    def extension(self, client, method, r):
        if client is None:
            raise rmc.RmcError(rmc.ERR_NOT_AUTHENTICATED)
        pid = client.pid
        sessions_out = lambda lst: Writer().list(lst, lambda w, s: s.write(w, pid in s.participants))
        if method in (1, 2):       # CloseParticipation, OpenParticipation
            self._owned(client, r.u32()).open = method == 2
            return b""
        if method == 3:            # AutoMatchmake_Postpone
            t = self._read_holder(r)
            s = self._auto(client, t, [self._template_criteria(t)], 1, r.string())
            return s.holder(Writer(), True).data()
        if method in (4, 5):       # BrowseMatchmakeSession(WithHostUrls)
            crit = Criteria().read(r)
            _, rr = r.struct()
            crit.offset, crit.size = rr.u32(), rr.u32()
            found = self._browse(client, crit)
            w = Writer().list(found, lambda x, s: s.holder(x, pid in s.participants))
            if method == 5:
                w.list(found, lambda x, s: x.struct(
                    Writer().u32(s.gid).list(self._urls(s.host), lambda y, u: y.string(u))))
            return w.data()
        if method == 6:            # CreateMatchmakeSession
            t = self._read_holder(r)
            r.string()
            s = self._create(client, t, r.u16() if r.left() >= 2 else 1)
            return Writer().u32(s.gid).buffer(s.key).data()
        if method in (7, 30):      # JoinMatchmakeSession(Ex)
            gid, msg = r.u32(), r.string()
            count = 1
            if method == 30:
                r.bool()
                count = r.u16()
            return Writer().buffer(self._join(client, self._get(gid), count, msg).key).data()
        if method == 8:            # ModifyCurrentGameAttribute
            s = self._owned(client, r.u32())
            index, value = r.u32(), r.u32()
            if index >= len(s.attribs):
                raise rmc.RmcError(rmc.ERR_INVALID_ARGUMENT)
            s.attribs[index] = value
            return b""
        if method == 9:            # UpdateNotificationData (presence for friends: not kept)
            return b""
        if method in (10, 13):     # Get(lst)FriendNotificationData
            return Writer().u32(0).data()
        if method == 11:           # UpdateApplicationBuffer
            s = self._owned(client, r.u32())
            buf = r.buffer()
            if len(buf) > MAX_APP_BUFFER:
                raise rmc.RmcError(rmc.ERR_INVALID_ARGUMENT)
            s.app_buffer = buf
            return b""
        if method == 12:           # UpdateMatchmakeSessionAttribute
            s = self._owned(client, r.u32())
            attribs = r.list(lambda x: x.u32())
            if len(attribs) > MAX_ATTRIBS:
                raise rmc.RmcError(rmc.ERR_INVALID_ARGUMENT)
            s.attribs = attribs
            return b""
        if method == 14:           # UpdateMatchmakeSession
            t = self._read_holder(r)
            s = self._owned(client, t.claimed_gid)
            for name in ("min_participants", "max_participants", "policy", "policy_arg", "flags", "state",
                         "description", "game_mode", "attribs", "open", "system_type", "app_buffer", "progress",
                         "option0", "param", "user_password", "user_password_enabled", "codeword"):
                setattr(s, name, getattr(t, name))
            s.max_participants = max(s.max_participants, s.count())
            return b""
        if method == 15:           # AutoMatchmakeWithSearchCriteria_Postpone
            crits = r.list(lambda x: Criteria().read(x))
            t = self._read_holder(r)
            return self._auto(client, t, crits[:4], 1, r.string()).holder(Writer(), True).data()
        if method == 16:           # GetPlayingSession
            pids = r.list(lambda x: x.pid())
            out = [(p, s) for p in pids for s in self.sessions.values()
                   if p in s.participants and s.system_type != SYSTEM_FRIENDS]
            return Writer().list(out[:MAX_RESULTS], lambda w, e: w.struct(
                e[1].holder(Writer().pid(e[0]), False))).data()
        if method in (20, 21, 22): # communities: none on this server
            return Writer().u32(0).data()
        if method == 23:           # UpdatePrivacySetting
            return b""
        if method == 24:           # GetMyBlockList
            return Writer().u32(0).data()
        if method in (25, 26, 27, 28):
            return b""
        if method == 29:           # IsViolationUser
            return Writer().bool(False).u32(0).data()
        if method == 31:           # GetSimplePlayingSession
            pids = r.list(lambda x: x.pid())
            if r.left() and r.bool():
                pids.append(pid)
            out = [(p, s) for p in pids for s in self.sessions.values() if p in s.participants]
            return Writer().list(out[:MAX_RESULTS], lambda w, e: w.struct(
                Writer().pid(e[0]).u32(e[1].gid).u32(e[1].game_mode)
                .u32(e[1].attribs[0] if e[1].attribs else 0))).data()
        if method == 32:           # GetSimpleCommunity
            return Writer().u32(0).data()
        if method == 34:           # UpdateProgressScore
            s = self._owned(client, r.u32())
            s.progress = r.u8()
            return b""
        if method == 36:           # GenerateMatchmakeSessionSystemPassword
            s = self._owned(client, r.u32())
            s.system_password = "%08d" % secrets.randbelow(10 ** 8)
            self._notify(s, N_SYSTEM_PASSWORD_SET, pid, skip=pid)
            return Writer().string(s.system_password).data()
        if method == 37:           # ClearMatchmakeSessionSystemPassword
            s = self._owned(client, r.u32())
            s.system_password = ""
            self._notify(s, N_SYSTEM_PASSWORD_CLEARED, pid, skip=pid)
            return b""
        if method == 38:           # CreateMatchmakeSessionWithParam
            _, p = r.struct()
            t = Session().read(p)
            p.list(lambda x: x.pid())
            p.u32()
            option = p.u32()
            p.string()
            count = p.u16()
            s = self._create(client, t, count)
            log.info("  create option %#x, %d player(s)", option, count)
            return s.write(Writer(), True).data()
        if method == 39:           # JoinMatchmakeSessionWithParam
            _, p = r.struct()
            gid = p.u32()
            p.list(lambda x: x.pid())
            p.u32()
            option, behavior = p.u32(), p.u8()
            user_pw, system_pw, msg, count = p.string(), p.string(), p.string(), p.u16()
            s = self._get(gid)
            if behavior == 1 and pid in s.participants:   # "I am already in": answer with the session
                return s.write(Writer(), True).data()
            log.info("  join option %#x, behaviour %d, %d player(s)", option, behavior, count)
            return self._join(client, s, count, msg, user_pw, system_pw).write(Writer(), True).data()
        if method in (40, 45):     # AutoMatchmakeWithParam_Postpone, RequestMatchmaking
            _, p = r.struct()
            t = Session().read(p)
            p.list(lambda x: x.pid())
            p.u32()
            option = p.u32()
            msg, count = p.string(), p.u16()
            crits = p.list(lambda x: Criteria().read(x))
            log.info("pid %d automatic matchmaking: option %#x, %d criteria", pid, option, len(crits))
            if method == 45:
                raise rmc.RmcError(rmc.ERR_NOT_IMPLEMENTED)
            return self._auto(client, t, crits[:4] or [self._template_criteria(t)], max(1, count),
                              msg).write(Writer(), True).data()
        if method in (41, 49):     # FindMatchmakeSessionBy(Single)GatheringId(Detail)
            s = self._get(r.u32())
            return s.write(Writer(), pid in s.participants).data()
        if method in (42, 43, 52, 53):   # BrowseMatchmakeSession...NoHolder
            crit = Criteria().read(r)
            if method in (42, 43):
                _, rr = r.struct()
                crit.offset, crit.size = rr.u32(), rr.u32()
            found = self._browse(client, crit)
            log.info("pid %d browsed: attributes %s, mode %r, system type %r -> %d lobby(ies)", pid, crit.attribs,
                     crit.game_mode, crit.system_type, len(found))
            w = sessions_out(found)
            if method in (43, 53):
                w.list(found, lambda x, s: x.struct(
                    Writer().u32(s.gid).list(self._urls(s.host), lambda y, u: y.string(u))))
            return w.data()
        if method == 44:           # UpdateMatchmakeSessionPart
            _, p = r.struct()
            s = self._owned(client, p.u32())
            flag = p.u32()
            attribs = p.list(lambda x: x.u32())
            open_ = p.bool()
            app = p.buffer()
            progress = p.u8()
            _, mp = p.struct()
            param = mp.read(mp.left())
            started = p.u64()
            user_pw = p.string()
            game_mode = p.u32()
            description = p.string()
            min_p, max_p = p.u16(), p.u16()
            system_type, policy, policy_arg = p.u32(), p.u32(), p.u32()
            codeword = p.string() if p.left() else ""
            if len(attribs) > MAX_ATTRIBS or len(app) > MAX_APP_BUFFER or len(param) > 1024:
                raise rmc.RmcError(rmc.ERR_INVALID_ARGUMENT)
            log.info("pid %d updates lobby %d: flag %#x", pid, s.gid, flag)
            # which bit selects which field is not documented: learnt from the game's requests (docs/online.md)
            s.update = dict(flag=flag, attribs=attribs, open=open_, app=app, progress=progress, param=param,
                            started=started, user_pw=user_pw, game_mode=game_mode, description=description,
                            min_p=min_p, max_p=max_p, system_type=system_type, policy=policy, policy_arg=policy_arg,
                            codeword=codeword)
            self._apply_update(s)
            return b""
        if method == 48:           # FindMatchmakeSessionByGatheringId
            gids = r.list(lambda x: x.u32())
            return sessions_out([self.sessions[g] for g in gids if g in self.sessions]).data()
        if method == 50:           # FindMatchmakeSessionByOwner
            owner = r.pid()
            return sessions_out([s for s in self.sessions.values()
                                 if s.owner == owner and s.system_type != SYSTEM_FRIENDS][:MAX_RESULTS]).data()
        if method == 51:           # FindMatchmakeSessionByParticipant
            _, p = r.struct()
            pids = p.list(lambda x: x.pid())
            out = [(q, s) for q in pids for s in self.sessions.values() if q in s.participants]
            return Writer().list(out[:MAX_RESULTS], lambda w, e: w.struct(
                e[1].write(Writer().pid(e[0]), pid in e[1].participants))).data()
        log.info("MatchmakeExtension method %d not handled, body %s", method, r.data[:128].hex())
        raise rmc.RmcError(rmc.ERR_NOT_IMPLEMENTED)

    def _apply_update(self, s):
        """UpdateMatchmakeSessionPart: bit n of the flag = field n of the structure after the flag (assumed)."""
        u = s.update
        fields = ["attribs", "open", "app", "progress", "param", "started", "user_pw", "game_mode", "description",
                  "min_p", "max_p", "system_type", "policy", "policy_arg", "codeword"]
        for bit, name in enumerate(fields):
            if not u["flag"] & (1 << bit):
                continue
            v = u[name]
            if name == "attribs": s.attribs = v
            elif name == "open": s.open = v
            elif name == "app": s.app_buffer = v
            elif name == "progress": s.progress = v
            elif name == "param": s.param = v or b"\0\0\0\0"
            elif name == "started": s.started = v
            elif name == "user_pw": s.user_password, s.user_password_enabled = v[:64], bool(v)
            elif name == "game_mode": s.game_mode = v
            elif name == "description": s.description = v[:256]
            elif name == "min_p": s.min_participants = v
            elif name == "max_p": s.max_participants = max(s.count(), min(v, MAX_PARTICIPANTS))
            elif name == "system_type": s.system_type = v
            elif name == "policy": s.policy = v
            elif name == "policy_arg": s.policy_arg = v
            elif name == "codeword": s.codeword = v[:64]
        del s.update


def install(server):
    mm = Matchmaking(server)
    server.matchmaking = mm
    server.protocols[P_MATCHMAKING] = mm.matchmaking
    server.protocols[P_MATCHMAKING_EXT] = mm.matchmaking_ext
    server.protocols[P_MATCHMAKE_EXTENSION] = mm.extension
    server.on_logout.append(mm.logout)
