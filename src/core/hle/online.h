// Online play against our own server (docs/online.md). The game speaks its original protocol (NEX over a TLS
// WebSocket, Pia between the players); this is the port's side of it: which server, the player's identity there, and
// where the game's own server names lead. Nintendo's servers are never contacted: every name the game looks up is
// either answered with our server or refused.
#pragma once
#include <string>

#include "common/common.h"

namespace hle::online {

// Online play is on: a server is set (MUA3_ONLINE_SERVER=host[:port], test aid until the menu has a row for it).
bool Enabled();

// The server's IPv4 address (host order; 0: not resolved) and the TCP port of its NEX endpoint.
u32 ServerIp();
u16 ServerPort();
// The server's name as the player gave it (what its TLS certificate must be for).
const std::string& ServerHost();
// The connection to the server is encrypted: always, except to this PC or a private network address
// (10.x, 172.16-31.x, 192.168.x), where MUA3_ONLINE_TLS=1 turns it on. The trusted certificate is the PEM file
// online_ca.pem beside mua3.ini. Without TLS support or that file, a server on a public address is refused.
bool UseTls();
const char* CaFile();

// A name the game asks the system to resolve -> our server's address (host order), or 0: refused.
u32 Resolve(const std::string& name);
// A TCP or UDP destination the game chose (host order): the game's fixed ports on our server's address become the
// server's real ports (443 -> ServerPort(); the NAT check ports follow it).
void MapEndpoint(u32& ip, u16& port);

// The player's account on our server: an id and a secret made on the first start and kept in online_id.txt beside
// mua3.ini. Nothing of Nintendo's is involved.
u64 AccountId();
// The token the game hands to the server at login ("MUA3v1.<id>.<secret>").
std::string IdToken();

} // namespace hle::online
