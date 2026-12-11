// The PC's address for LAN play (ldn and bsd, services/ldn.cpp and services/bsd.cpp).
#pragma once
#include "common/common.h"

namespace hle::ldn_net {

// Our IPv4 address in host order: MUA3_LAN_IP (test aid, e.g. 127.0.0.2: several games on one PC), else the
// address of the PC's network adapter that has a default gateway (the first one with an IPv4 address otherwise).
u32 LanIp();
u32 LanMask();      // its subnet mask (host order)
u32 LanBroadcast(); // its subnet's broadcast address (0 in loopback mode)
bool Loopback();    // LanIp is 127.x.x.x
// A made-up MAC address for an address (02:00 + the address).
void MacFor(u32 ip, u8* mac);

} // namespace hle::ldn_net
