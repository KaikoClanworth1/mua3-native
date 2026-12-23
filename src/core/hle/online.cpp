#include "core/hle/online.h"

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <random>

#include "core/hle/net_platform.h"
#include "core/hle/tls.h"

namespace hle::online {
namespace {

struct State {
    bool enabled = false;
    std::string host;
    u16 port = 28443;
    u32 ip = 0;
    u32 ip2 = 0;
    u64 id = 0;
    std::string secret;
    bool tls = false;
};

constexpr const char* kCaFile = "online_ca.pem";

bool PrivateAddress(u32 ip) {
    return (ip >> 24) == 127 || (ip >> 24) == 10 || (ip >> 20) == 0xAC1 || (ip >> 16) == 0xC0A8;
}

u32 Lookup(const std::string& host) {
    net::Start();
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res)
        return 0;
    const u32 ip = ntohl(reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr.s_addr);
    freeaddrinfo(res);
    return ip;
}

bool Hex(const std::string& s) {
    for (char c : s)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
            return false;
    return !s.empty();
}

void LoadIdentity(State& st) {
    const char* path = "online_id.txt";
    {
        std::ifstream f(path);
        std::string id, secret;
        if (f >> id >> secret; Hex(id) && id.size() == 16 && Hex(secret) && secret.size() == 64) {
            st.id = std::strtoull(id.c_str(), nullptr, 16);
            st.secret = secret;
            return;
        }
    }
    std::random_device rd;
    auto hex = [&](int bytes) {
        std::string s;
        for (int i = 0; i < bytes; i++)
            s += fmt::format("{:02x}", rd() & 0xFF);
        return s;
    };
    std::string id = hex(8);
    id[0] = '1'; // (never zero, never above 63 bits)
    st.id = std::strtoull(id.c_str(), nullptr, 16);
    st.secret = hex(32);
    std::ofstream f(path, std::ios::trunc);
    f << id << "\n" << st.secret << "\n";
    LOG_INFO("Online", "New online identity written to {}", path);
}

const State& Get() {
    static State st;
    static std::once_flag once;
    std::call_once(once, [] {
        const char* e = std::getenv("MUA3_ONLINE_SERVER");
        if (!e || !*e)
            return;
        std::string s = e;
        if (const size_t c = s.rfind(':'); c != std::string::npos) {
            const int p = std::atoi(s.c_str() + c + 1);
            if (p > 0 && p < 65536)
                st.port = u16(p);
            s.resize(c);
        }
        st.host = s;
        st.ip = Lookup(s);
        if (!st.ip) {
            LOG_WARN("Online", "The online server's name could not be resolved: online play stays off");
            return;
        }
        const char* t = std::getenv("MUA3_ONLINE_TLS");
        st.tls = !PrivateAddress(st.ip) || (t && t[0] == '1');
        if (st.tls && (!tls::Available() || !std::ifstream(kCaFile).good())) {
            LOG_WARN("Online", "The online server needs an encrypted connection, but {}: online play stays off",
                        tls::Available() ? "online_ca.pem is missing" : "this build has no TLS support");
            return;
        }
        // The game's NAT check wants two server addresses (it refuses to start with one). MUA3_ONLINE_SERVER2
        // names the second; a server on this PC gets the loopback address 100 higher (127.0.0.1 -> 127.0.0.101).
        if (const char* e2 = std::getenv("MUA3_ONLINE_SERVER2"); e2 && *e2)
            st.ip2 = Lookup(e2);
        else if ((st.ip >> 24) == 127)
            st.ip2 = (st.ip & 0xFFFFFF00u) | ((st.ip + 100) & 0xFF);
        if (!st.ip2 || st.ip2 == st.ip)
            LOG_WARN("Online", "No second server address (MUA3_ONLINE_SERVER2): creating and joining rooms will fail");
        LoadIdentity(st);
        st.enabled = true;
        LOG_INFO("Online", "Online play on: server port {}, {}", st.port,
                 st.tls ? "encrypted" : "not encrypted (local address)");
    });
    return st;
}

bool EndsWith(const std::string& s, const char* tail) {
    const size_t n = std::strlen(tail);
    return s.size() >= n && s.compare(s.size() - n, n, tail) == 0;
}

} // namespace

bool Enabled() { return Get().enabled; }
u32 ServerIp() { return Get().ip; }
u32 ServerIp2() { return Get().ip2 ? Get().ip2 : Get().ip; }
u16 ServerPort() { return Get().port; }
const std::string& ServerHost() { return Get().host; }
bool UseTls() { return Get().tls; }
const char* CaFile() { return kCaFile; }

u32 Resolve(const std::string& name) {
    if (!Enabled())
        return 0;
    // the game server (g<id>-<env>.s.n.srv.nintendo.net) and the NAT check servers (nncs1/2-<env>.n.n.srv...)
    if (EndsWith(name, ".n.n.srv.nintendo.net"))
        return name.rfind("nncs2", 0) == 0 ? ServerIp2() : ServerIp();
    if (EndsWith(name, ".s.n.srv.nintendo.net"))
        return ServerIp();
    return 0;
}

void MapEndpoint(u32& ip, u16& port) {
    if (!Enabled() || (ip != ServerIp() && ip != ServerIp2()))
        return;
    if (port == 443)
        port = ServerPort();
    else if (port == 10025)
        port = u16(ServerPort() + 1);
    else if (port == 10125)
        port = u16(ServerPort() + 2);
}

bool UdpAllowed(u32 ip) {
    return PrivateAddress(ip) || ip == 0xFFFFFFFFu || (Enabled() && (ip == ServerIp() || ip == ServerIp2() || !PrivateAddress(ServerIp())));
}
bool TcpAllowed(u32 ip) { return PrivateAddress(ip) || (Enabled() && ip == ServerIp()); }

u64 AccountId() { return Get().id; }
std::string IdToken() { return fmt::format("MUA3v1.{:016x}.{}", Get().id, Get().secret); }

} // namespace hle::online
