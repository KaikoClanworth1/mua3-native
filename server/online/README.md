# Online server

A replacement server for the game's ONLINE mode, speaking the game's original protocol (NEX over a WebSocket).
Background, evidence and the staged plan: [docs/online.md](../../docs/online.md).

**State:** login, lobbies (create, browse, join, leave, ownership, passwords), probe forwarding and the NAT check
ports work against scripted clients written from the documentation. Not yet tested with the game itself.

## Run

Python 3.8 or newer, nothing to install. Windows and Linux.

```
python server.py --game-main <main.bin>                  # this PC only: 127.0.0.1:28443
python server.py --game-main <main.bin> --host 0.0.0.0   # the local network too
```

The game's access key is not included here. The server reads it from your own copy of the game's decompressed main
program (version 4.0.1; `build\recomp_work\nso\main.bin` after the port's build steps), or takes it from
`--access-key` / the environment variable `NEX_ACCESS_KEY`.

Tests use a made-up key:

```
python server.py --access-key testkey0
python tests/test_login.py        # a scripted login against the running server
python tests/test_lobby.py        # two scripted players: create, find, join, leave
```

Options: `--port`, `--data <folder>` (the accounts file), `--cert` / `--key` (TLS), `--guests`, `--verbose`.

`--verbose` is for development only.

Without `--cert` the connection is not encrypted: use that only on your own PC or network.

## What it keeps

- `data/accounts.json`: for each account an id, a number and a hash of its secret. The secret is made by the game on
  the player's PC (`online_id.txt` beside `mua3.ini`) the first time it goes online. No names, e-mail or addresses.
- Logs go to the console only and name players by number. No addresses or tokens are logged.

## Layout

```
server.py            the listener: limits per address, per connection, idle time-out
nexsrv/websocket.py  WebSocket (RFC 6455), binary messages
nexsrv/prudp.py      PRUDP "Lite" packets and virtual connections
nexsrv/rmc.py        remote method calls and result codes
nexsrv/streams.py    NEX data encoding
nexsrv/kerberos.py   login tickets
nexsrv/core.py       accounts, Authentication and Secure Connection protocols
nexsrv/matchmaking.py  lobbies (MatchMaking, MatchMakingExt, MatchmakeExtension)
nexsrv/nat.py        NAT traversal requests and the NAT check UDP ports (port + 1, port + 2)
tests/               scripted clients
```

The formats follow the public documentation in kinnay's NintendoClients wiki (MIT); the code here is our own.
