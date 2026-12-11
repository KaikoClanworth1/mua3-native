#include "core/hle/ldn_net.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

#include <cstdlib>
#include <mutex>
#include <vector>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")

namespace hle::ldn_net {
namespace {

struct Addr {
    u32 ip = 0x7F000001, mask = 0xFF000000;
};

Addr Find() {
    Addr a;
    if (const char* e = std::getenv("MUA3_LAN_IP"); e && *e) {
        in_addr x{};
        if (inet_pton(AF_INET, e, &x) == 1) {
            a.ip = ntohl(x.s_addr);
            a.mask = (a.ip >> 24) == 127 ? 0xFF000000u : 0xFFFFFF00u;
            return a;
        }
    }
    ULONG size = 32 * 1024;
    std::vector<u8> buf(size);
    auto* list = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    if (GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_SKIP_MULTICAST,
                             nullptr, list, &size) != NO_ERROR)
        return a;
    bool have = false;
    for (auto* ad = list; ad; ad = ad->Next) {
        if (ad->OperStatus != IfOperStatusUp || ad->IfType == IF_TYPE_SOFTWARE_LOOPBACK)
            continue;
        for (auto* u = ad->FirstUnicastAddress; u; u = u->Next) {
            if (u->Address.lpSockaddr->sa_family != AF_INET)
                continue;
            const u32 ip = ntohl(reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr.s_addr);
            if ((ip >> 16) == 0xA9FE) // 169.254: no network
                continue;
            const u32 mask = u->OnLinkPrefixLength ? ~0u << (32 - u->OnLinkPrefixLength) : 0xFFFFFF00u;
            if (ad->FirstGatewayAddress) // the adapter the PC's traffic goes out on: take it
                return {ip, mask};
            if (!have)
                a = {ip, mask}, have = true;
        }
    }
    return a;
}

const Addr& Get() {
    static Addr a;
    static std::once_flag once;
    std::call_once(once, [] { a = Find(); });
    return a;
}

} // namespace

u32 LanIp() { return Get().ip; }
u32 LanMask() { return Get().mask; }
bool Loopback() { return (Get().ip >> 24) == 127; }
u32 LanBroadcast() { return Loopback() ? 0 : (Get().ip | ~Get().mask); }
void MacFor(u32 ip, u8* mac) {
    mac[0] = 0x02, mac[1] = 0x00;
    mac[2] = u8(ip >> 24), mac[3] = u8(ip >> 16), mac[4] = u8(ip >> 8), mac[5] = u8(ip);
}

} // namespace hle::ldn_net
