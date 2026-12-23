# Online server

A replacement server for the game's ONLINE mode, speaking the game's original protocol (NEX over a WebSocket).
Background, evidence and the staged plan: [docs/online.md](../../docs/online.md).

**State:** login works against a scripted client. Lobbies and play are not built yet. Not tested with the game.

## Run

Python 3.8 or newer, nothing to install. Windows and Linux.

```
python server.py                  # this PC only: 127.0.0.1:28443
python server.py --host 0.0.0.0   # the local network too
python tests/test_login.py        # a scripted login against the running server
```

Options: `--port`, `--data <folder>` (the accounts file), `--cert` / `--key` (TLS), `--guests`, `--verbose`.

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
tests/               scripted clients
```

The formats follow the public documentation in kinnay's NintendoClients wiki (MIT); the code here is our own.
