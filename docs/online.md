# Online play: findings and plan

Goal: the game's ONLINE mode working again against our own server, speaking the original game's protocol, so the
same unmodified game can meet in one lobby from the Windows port, the Android port, Switch emulators and modded
consoles.

Status (2026-12-23): research done; the server runs on this PC and passes scripted logins and lobby tests written
from the documentation; the port's side is written but not yet built or run. Nothing is tested with the game yet.

Every fact has its evidence beside it. "main+0x..." is an offset in the game's decompressed main program (4.0.1);
"[doc]" is published documentation (links at the end), "[agent]" was gathered from the web by a research pass and
is marked verified (read on the page) or unverified.

## 1. What the game uses

| Fact | Evidence |
|---|---|
| Matchmaking and login: Nintendo's **NEX** library, built from SDK 6.5.0 | paths `C:/Nintendo/SDK6.5.0/NintendoSDK-NEX/...` (main+0x18c8865); classes `nn::nex::NgsFacade`, `AuthenticationClient`, `TicketGrantingProtocolClient`, `SecureConnectionClient`, `MatchMakingClient`, `MatchMakingProtocolExtClient`, `MatchmakeExtensionClient`, `NATTraversalProtocolClient`, `NATTraversalRelayClient`, `AcquireNsaIdTokenClient`, `SmartDeviceVoiceChatClient` (type names from main+0x1e8b000 on) |
| Peer-to-peer play: Nintendo's **Pia** library (mesh of consoles, no game traffic through the server) | `nn::pia::session`, `mesh`, `transport` (`ReliableProtocol`, `UnreliableProtocol`, `BandwidthCheckProtocol`, `RttProtocol`, `SyncClockProtocol`), `nn::pia::nex::NatTraversalProtocol`, `nn::pia::local::LdnProtocol` / `LocalProtocol`; heaps "pia common / local / nex / session heap" |
| Game server name | `g%08x-%%.s.n.srv.nintendo.net` (main+0x18ee3b1), built in main+0x13c2e20 and turned into a URL; `%` is the environment, filled in by `nn::nsd::ResolveEx` (`lp1` on a retail console) |
| Game server id **0x24AE5700**; the access key is an 8-character string at main+0x196bce9 (its value is not written here: the server reads it from the player's own copy) | the game's network set-up at main+0x2a2a0 stores 0x24AE5700 and the string at main+0x196bce9 into the parameter block for main+0x139acc0. Name on a console: `g24ae5700-lp1.s.n.srv.nintendo.net` |
| Transport to the server: PRUDP "Lite" inside a **WebSocket over TLS** | `wss://` (main+0x195f133), `ClientWebSocketDriver`, the WebSocket handshake lines at main+0x18740a7 (`Sec-WebSocket-Protocol: %s`), `prudps` (main+0x18d4c84); port 443 and subprotocol `NEX` per [doc] |
| NAT type check servers | `nncs1-%.n.n.srv.nintendo.net`, `nncs2-%.n.n.srv.nintendo.net` (main+0x18a387a, +0x188c17c, used in main+0x14da930); UDP 10025 / 10125 per [doc] |
| Phone voice chat (Nintendo Switch Online app) | `api-%%.znc.srv.nintendo.net` (main+0x1e8e039). Not planned: it needs Nintendo's app |
| HTTP: libcurl 7.55.1 and zlib 1.2.11 linked into the game | version strings main+0x18d5092, +0x192019a |
| System functions the game imports for online | account: `EnsureNetworkServiceAccountAvailable`, `EnsureNetworkServiceAccountIdTokenCacheAsync`, `LoadNetworkServiceAccountIdTokenCache`, `GetNetworkServiceAccountId`; nifm: `SubmitNetworkRequest`, `IsNetworkAvailable`, `IsNetworkRequestOnHold`, `HandleNetworkRequestErrorResult`, `GetCurrentPrimaryIpAddress`, `GetCurrentProxySetting`; nsd: `ResolveEx`; socket: the full set incl. `GetAddrInfo`; ssl: `Context::Create`, `Context::ImportServerPki`; friends: `GetFriendList`, `AddPlayHistory`, `GetPlayHistoryRegistrationKey`; err: `ShowError` (import names in main's symbol table) |
| The game itself never talks to Nintendo's account servers | it only receives a token string from `nn::account` and hands it to the NEX login ([doc]: `AuthenticationInfo` with the token; the account system module does the rest) |

Not yet known (to be read from the first connection to our server, which logs everything it is asked):
the NEX minor version and login method (method 2 for NEX 4.0-4.3, method 6 for 4.4+ per [doc]), the WebSocket URL
path, the Pia version, where `ImportServerPki`'s certificate comes from (no certificate is stored in main in plain
DER form), and the exact matchmaking calls with their attributes.

## 2. What the online mode does

From the game's job names (main+0x1874260 on; these are the game's own network layer on top of NEX and Pia):

- **Log in**: `NexLoginJob`, then `NexNatServerAddressResolveJob` and `NexNatTypeDetectionJob` (the NAT type check).
- **Create a lobby**: `NexMatchCreateSessionJob`; a password lobby uses `NexMatchGenerateSystemPasswordJob` /
  `NexMatchClearSystemPasswordJob`; settings changes `NexMatchUpdateSessionSettingJob` (`WaitModifyAttribute`,
  `WaitUpdateApplicationData`).
- **Find lobbies**: `NexMatchBrowseMatchmakeJob` (`WaitBrowseMatchmake`, `WaitFindSessionBySessionId`), random
  matchmaking `NexMatchRandomMatchmakeJob`.
- **Join / leave**: `NexMatchJoinSessionJob`, `NexMatchLeaveSessionJob`, `NexMatchDestroySessionJob`.
- **Play with friends / invitations**: `NexMatchJointSessionJob` ("joint session": moving a group between
  sessions, `WaitForAnswerToCompletionInvitation`), `NexMatchCommunityManagementJob` (`FindCommunityByParticipant`,
  `DestroyCommunity`), the console's friend list (`nn::friends::GetFriendList`).
- **In a level**: Pia mesh between the players (`NexCreateMeshJob`, `NexJoinMeshJob` with `WaitBandwidthCheck`,
  `NexConnectStationJob`). Direct peer-to-peer after NAT traversal through the server
  (`NexMatchJoinSessionJob::StartNatSession`); a relay exists in the library (`NATTraversalRelayClient`,
  "RelayService") but its wire format is undocumented.
- **Host migration**: `NexProcessHostMigrationJob`, `NexLeaveWithHostMigrationJob`,
  `NexMatchLeaveSessionJob::MigrateMatchmakeSessionOwner`.
- **Kick**: `NexJoinMeshJob::WaitCheckKickoutJob`.
- No leaderboard or stored-data protocol classes (Ranking, DataStore) are in the binary: lobbies and play only.

The LAN mode has the same jobs with the `Local` prefix (`LocalMatchCreateSessionJob`, `LocalHostMigrationJob`), and
the menus are shared: `UI/screenlayout/30_online*` (select, list, lobby, create, join dialog) serve both.

## 3. What the port already has (LAN co-op)

- `src/core/hle/services/ldn.cpp`: the Switch's local wireless service over the PC's network. On master it uses our
  own small UDP room protocol on port 39741 (scan, join, leave, close), not compatible with other programs.
- `src/core/hle/services/bsd.cpp`: the game's sockets on Winsock, with the Switch's numbers translated.
- `src/core/hle/ldn_net.*`: the PC's LAN address. `src/core/hle/coop_menu.cpp`: the CO-OP screen; **ONLINE is
  greyed and A is refused** there today.
- nifm says "no network", `acc` has no token functions, `ssl` is a stub, there is no `sfdnsres` or `nsd` service.

Shared with online: the whole in-level part. Pia does the peer-to-peer traffic itself over `nn::socket` in both
modes, so `bsd.cpp` carries it already (tested for LAN between two PCs/instances). Online adds the server
connection (TLS WebSocket), name lookup, the account token and NAT traversal; none of the LAN room protocol is used.

## 4. How each client can reach our server

| Client | Name lookup | TLS | Account token | State |
|---|---|---|---|---|
| **Windows port** | our `nsd` / `sfdnsres` answer with the configured server (`MUA3_ONLINE_SERVER` for now) and refuse every other name | our `ssl` service. First step: no encryption, local network only. Real TLS (needs a TLS library, to be chosen with the owner) before any use over the internet | a secret made on the player's PC at first start (`online_id.txt`); the server keeps only its hash | code written, not built or run |
| **Android port** | same code (keep it portable) | same | same | after Windows, with the Android chat |
| **Ryujinx** | stock Ryujinx refuses `*-lp1.(n\|s).n.srv.nintendo.net` *before* its hosts file is read [agent, verified in source], so a hosts entry cannot help: it needs a build with that block lifted | uses the PC's certificate store [agent, verified]: the player would install our own CA | returns a made-up token with a random user id each run [agent, verified]: fine for joining, useless for a lasting identity | not possible with a stock build; not tested |
| **yuzu forks** (Eden, Citron, ...) | not verified | real TLS since yuzu PR 10912 [agent, unverified] | not verified | unknown |
| **Modded Switch** | Atmosphere's hosts file (`/atmosphere/hosts/default.txt`) can redirect the name [agent, verified] | the console only trusts Nintendo's and some commercial CAs; nobody can get a public certificate for a `nintendo.net` name, so the game or `ssl` would need a patch | the token comes from Nintendo's servers through the console's identity. **We will not use or get round that** (project limit), so a console can only join with its own genuine token, which means going online with Nintendo | not possible within our limits without homebrew that replaces the token and certificate check; not planned until asked |

So the original protocol reaches the two ports cleanly; emulators need a changed build; consoles need homebrew we
have not designed. The second route below covers those two without any of that.

### Second route: LAN-compatible play (ldn_mitm protocol)

Emulators and consoles have a common way to play local-wireless games over a network: **ldn_mitm**'s LAN protocol
(Ryujinx has an "ldn_mitm" mode that plays with consoles running ldn_mitm). The port's LAN mode now speaks it
(`src/core/hle/services/ldn.cpp`), so the Windows port, the Android port, Ryujinx and modded consoles can share one
LAN lobby, and over the internet with any LAN tunnel (switch-lan-play, a VPN). No Nintendo names, tokens or
certificates are involved. It gives LAN lobbies (create / search / join), not the ONLINE menu's matchmaking.

The protocol, from its two implementations (ldn_mitm `master` and Ryujinx / Ryubing; both GPL, so ours is written
from a description, with none of their code):

| | |
|---|---|
| Port | 11452, UDP and TCP |
| Find rooms | a 12-byte `Scan` to the subnet's broadcast address; each host answers the sender with `ScanResponse` + the room's NetworkInfo (0x480 bytes) |
| Join | the station connects to the host over TCP and sends `Connect` + its NodeInfo (0x40 bytes); the host seats it and sends `SyncNetwork` + NetworkInfo to every station, and again after each change |
| Leave / close | the TCP connection closes; nothing is sent |
| Header | magic `0x11451400`, type (0 Scan, 1 ScanResponse, 2 Connect, 3 SyncNetwork), compressed flag, length, original length; little endian |
| Compression | zero bytes run-length coded (a zero, then how many more zeros follow) |
| Addresses | every device uses its real LAN address; all must be in one subnet |
| Security | none: no password or encryption; anyone on the network who speaks it can see and join |

Limits that follow: two devices behind one address cannot both take part, Ryujinx ignores anything coming from its
own address (so the port and Ryujinx on one PC cannot see each other without a second address), and a port from
before this change does not see rooms of a port after it.

State: written, not compiled or run. `server/online/tests/ldn_peer.py` is an independent stand-in for another
device (scan / join / host), for testing without an emulator or console. Not tested with Ryujinx or a console.

## 5. Existing work we can lean on

| Project | Licence | Use |
|---|---|---|
| kinnay/NintendoClients and its wiki | MIT [agent, verified] | the reference for NEX on Switch (PRUDP Lite, RMC, Kerberos, protocols) and for Pia's packet format, keys and NAT check servers. We write our own server from the documentation; MIT allows reuse with attribution if needed |
| Pretendo nex-go / nex-protocols-go | AGPL-3.0 [agent, verified] | not used (licence); no Switch service |
| Atmosphere (dns.mitm), ldn_mitm, ryu_ldn_nx | GPL-2.0 | facts only |
| switch-lan-play | GPL-3.0 | a tool players can run themselves; not included |

**Risk to weigh before any public server**: the only fan service for Switch NEX games, Nextendo (Mario Kart 8
Deluxe, Splatoon 2, Smash), is listed as shut down on 2026-12-10, reportedly after a legal complaint from Nintendo
[agent: the shutdown is verified on AlternativeTo, the reason comes from secondary sources]. Our server stays on
this PC / local network until the owner decides otherwise.

## 6. Design

- **Server** (`server/online`, Python 3 standard library only, Windows and Linux): one process with
  1. the NEX endpoint: TLS WebSocket, PRUDP Lite, RMC; protocols Authentication, Secure Connection, MatchMaking /
     MatchmakeExtension, NAT Traversal, notifications;
  2. the two NAT check UDP ports (a full check needs two public addresses; on one address it reports what it can);
  3. the server's own accounts: the port makes a random id and secret on the player's first start and sends them
     as the login token; the server stores a hash. No e-mail, no password, no Nintendo identity.
- **Peer-to-peer key**: the server makes each lobby's session key, which Pia uses to encrypt the players' traffic
  [doc]; players in other lobbies cannot read it.
- **Hostile input**: every length and id checked before use, per-connection and per-address limits, lobbies owned
  by the connection that made them, nothing a client says about another player is trusted. Logs hold no IP
  addresses or tokens (a salted hash where a handle is needed).
- **Port side**: `nifm` reports the PC's network when online is enabled; `acc` gets the token functions; new
  `nsd`, `sfdnsres`, `ssl` services; sockets stay in `bsd.cpp`. Network code goes behind a small platform layer
  (`src/core/hle/net_platform.*`) so Android shares it. Agreed interface with the Android chat: to do.
- **No cheats, and mods**: both players' games must agree on anything that changes play (characters' data, stats,
  levels, the game version and DLC). Cosmetic mods (models, textures, sound) need not match. Plan: the port sends a
  fingerprint of its play-affecting mod files to our server on a side channel (not inside the game's protocol, so
  other clients are unaffected); the lobby list marks lobbies that differ and the player is told before joining.
  What counts as play-affecting is to be settled with the Mods chat.

## 7. Stages

| # | Stage | Done when | State |
|---|---|---|---|
| 1 | Server skeleton on this PC: WebSocket, PRUDP Lite, login | a scripted test client logs in | **done** (`server/online/tests/test_login.py`) |
| 2 | Port reaches it: nifm, account token, nsd, name lookup, ssl; ONLINE opens | the game's login succeeds and the server log shows its calls | **done** on this PC, unencrypted on loopback (one copy of the port; TLS path not run) |
| 3 | Lobbies: create, browse, join, leave, settings, password | two copies of the port see each other in one lobby | scripted two-player test passes (`tests/test_lobby.py`); **done** on this PC: one copy creates a room, a second finds and enters it |
| 4 | Into a level: NAT traversal calls, Pia mesh | two copies of the port play one level (first milestone, screenshot) | **reached** on this PC (both players stand in The Raft); longer play not yet tested |
| 5 | Host migration, random matchmaking, invitations | each tested | not started |
| 6 | ldn_mitm-compatible LAN (second route) | port and an emulator in one LAN lobby | written (`services/ldn.cpp`), not built or run; stand-in peer `tests/ldn_peer.py`; no emulator at hand |
| 7 | Emulator on the original protocol | needs the owner's emulator and a changed build | not started |
| 8 | Android | with the Android chat | not started |
| 9 | Modded Switch | LAN route first; original protocol only if the owner asks | not started |

## 7a. What the real game showed (runs of the port against the local server, 2026-12-23)

- **Login**: NEX 4.6.0 (version field 40600), client version 2, login method 6 (`ValidateAndRequestTicketWithParam`),
  WebSocket path `/`, subprotocol `NEX`. The game's WebSocket key is only 3 characters long, so the server accepts
  short keys. The game then connects to the secure service, registers its address and pings.
- **Name lookups**: the game uses `GetHostByName` for the game server and `GetAddrInfo` for the two NAT check
  servers. In both answers the system library expects addresses and ports low byte first [sdk disassembly]. The
  first version of the port had this wrong: the game read 127.0.0.1 as 1.0.0.127 and, in two test runs, sent one
  WebSocket request (server name and a random key, no token) to that public address. Fixed, and the port now
  refuses online connections to anything but private addresses and the configured server.
- **TLS reads**: the game sets its connection non-blocking and holds a lock while reading, so `ssl` Read must
  return at once when nothing has arrived.
- **Room creation**: `CreateMatchmakeSessionWithParam` with game mode 2235951, six attributes, 4 players, 512
  bytes of application data. The game then waits up to 10 s for its own "participant joined" notice (type 3001)
  and gives up without it; the server now sends it.
- **NAT check needs two addresses**: after that notice the game looks up both NAT check servers and picks two
  of the answers with different IP addresses [main+0x14de280]; with one address for both names its check refuses
  to start ("invalid state"), the game removes the room and shows "Connection was lost" (2618-0006). The port
  now answers `nncs2` with a second address (`MUA3_ONLINE_SERVER2`; 127.0.0.101 for a server on this PC) and the
  server's NAT check listens on both (`--host2`). A server for other machines needs two addresses too.
- **After the check**: the game reports its NAT type (protocol 3 method 5), replaces its station URL (protocol 11
  method 7), updates the room (`UpdateMatchmakeSessionPart`) and shows the lobby screen. It also asks for the
  voice chat server (`api-lp1.znc.srv.nintendo.net`), which the port refuses; the game carries on.

- **Search**: `BrowseMatchmakeSession` with the mode, stage and difficulty as attribute ranges; the game sends the
  result offset 0xFFFFFFFF for "none". A room only shows when the searching player picks the same stage.
- **ReplaceURL**: after its NAT check the game replaces its registered address (port 1) with the real UDP port
  and connection id. Other players must be given that address, with the `type` flag (2 public, 3 behind NAT);
  without the flag the joining game drops the address.
- **Who is in the room**: the game keeps its own list of a room's players from the type 3001 notices (param 1 the
  room, param 2 the player) [main+0x1504370] and will not connect to a player missing from it
  [main+0x150b3b0, main+0x1503650]. A joining player must therefore be sent a notice for everyone already there.
- **Result (2026-12-23)**: two copies of the port on this PC (127.0.0.2 and 127.0.0.3, server on 127.0.0.1,
  unencrypted) log in, one creates a room, the other finds and enters it, both show the two-player lobby, and
  the host starts The Raft with both players in the level. Not checked: play beyond the first seconds, leaving,
  host migration, more than two players, TLS, two PCs.

## 8. Open questions

1. Pia version.
2. Which certificate the game imports and what it accepts (decides what an emulator or console needs).
3. Whether the game insists on a NAT check answer from a second address, and whether it falls back to the relay.
4. Whether two copies on one PC can traverse to each other on loopback (LAN tests used 127.0.0.2 / 127.0.0.3).
5. Friends: what the friend list should show on our server (the console's list is Nintendo's).
6. Which emulator the owner has, and whether a changed emulator build is acceptable.
7. Where a public server would live, and whether to run one at all given section 5's risk (owner's decision).
8. Mods: the list of play-affecting files (with the Mods chat).

## Sources

- kinnay, NintendoClients wiki: https://github.com/kinnay/NintendoClients/wiki (NEX Overview, PRUDP Protocol, RMC
  Protocol, Kerberos Authentication, Authentication Protocol, Matchmake Extension Protocol, NAT Traversal Protocol,
  Pia Protocol, Pia Overview, NAT Check Servers, BAAS, Switch Tokens)
- Atmosphere dns.mitm: https://github.com/Atmosphere-NX/Atmosphere/blob/master/docs/features/dns_mitm.md
- Switch ssl services: https://switchbrew.org/wiki/SSL_services
- ldn_mitm: https://github.com/spacemeowx2/ldn_mitm ; switch-lan-play: https://github.com/spacemeowx2/switch-lan-play
