// bsd: nn::socket on the PC's sockets (Winsock), for LAN play (services/ldn.cpp).
//
// The game's sockets are host sockets; the game's numbers (address family, options, errno, poll bits, O_NONBLOCK)
// are the Switch's (BSD layout addresses, Linux errno values) and are translated both ways. In loopback test mode
// (MUA3_LAN_IP=127.0.0.x, several games on one PC) a socket bound to "any address" is bound to our own address, so
// two games can use the same port, and a broadcast is sent to each 127.0.0.1-16 instead.
// nifm still reports no internet connection, so the game's online play never starts.
#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <vector>

#include "core/hle/ldn_net.h"
#include "core/hle/online.h"
#include "core/hle/service.h"
#include "core/hle/services/bsd.h"

#pragma comment(lib, "ws2_32.lib")

namespace hle {
namespace {

// The Switch's numbers
enum : s32 {
    kEBADF = 9, kEAGAIN = 11, kENOMEM = 12, kEINVAL = 22, kEMFILE = 24, kEPIPE = 32, kEMSGSIZE = 90, kENOPROTOOPT = 92,
    kEOPNOTSUPP = 95, kEADDRINUSE = 98, kEADDRNOTAVAIL = 99, kENETDOWN = 100, kENETUNREACH = 101, kECONNABORTED = 103,
    kECONNRESET = 104, kENOTCONN = 107, kETIMEDOUT = 110, kECONNREFUSED = 111, kEHOSTUNREACH = 113, kEALREADY = 114,
    kEINPROGRESS = 115,
};
constexpr s32 kSolSocket = 0xffff, kONonblock = 0x800, kFGetfl = 3, kFSetfl = 4;
constexpr s16 kPollIn = 1, kPollPri = 2, kPollOut = 4, kPollErr = 8, kPollHup = 0x10, kPollNval = 0x20;

s32 Errno(int wsa) {
    switch (wsa) {
    case 0: return 0;
    case WSAEWOULDBLOCK: return kEAGAIN;
    case WSAEBADF: case WSAENOTSOCK: return kEBADF;
    case WSAEINVAL: return kEINVAL;
    case WSAEMFILE: return kEMFILE;
    case WSAEMSGSIZE: return kEMSGSIZE;
    case WSAENOPROTOOPT: return kENOPROTOOPT;
    case WSAEOPNOTSUPP: return kEOPNOTSUPP;
    case WSAEADDRINUSE: return kEADDRINUSE;
    case WSAEADDRNOTAVAIL: return kEADDRNOTAVAIL;
    case WSAENETDOWN: return kENETDOWN;
    case WSAENETUNREACH: return kENETUNREACH;
    case WSAECONNABORTED: return kECONNABORTED;
    case WSAECONNRESET: return kECONNRESET;
    case WSAENOTCONN: return kENOTCONN;
    case WSAETIMEDOUT: return kETIMEDOUT;
    case WSAECONNREFUSED: return kECONNREFUSED;
    case WSAEHOSTUNREACH: return kEHOSTUNREACH;
    case WSAEALREADY: return kEALREADY;
    case WSAEINPROGRESS: return kEINPROGRESS;
    default: return kEINVAL;
    }
}

struct GuestAddr { // sockaddr_in, BSD layout
    u8 len, family;
    u16 port; // network order
    u32 addr; // network order
    u8 zero[8];
};
static_assert(sizeof(GuestAddr) == 16);

struct Sock {
    SOCKET s = INVALID_SOCKET;
    int type = 0;
    bool nonblock = false;
    bool broadcast = false;
};

std::mutex g_mutex;
std::map<s32, Sock> g_socks;
s32 g_next = 3;

bool StartWsa() {
    static bool ok = [] {
        WSADATA w;
        return WSAStartup(MAKEWORD(2, 2), &w) == 0;
    }();
    return ok;
}

bool Find(s32 fd, Sock& out) {
    std::lock_guard lk(g_mutex);
    auto it = g_socks.find(fd);
    if (it == g_socks.end())
        return false;
    out = it->second;
    return true;
}

sockaddr_in ToHost(const std::vector<u8>& b) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    if (b.size() >= 8) {
        GuestAddr g{};
        std::memcpy(&g, b.data(), std::min(b.size(), sizeof(g)));
        a.sin_port = g.port;
        a.sin_addr.s_addr = g.addr;
    }
    return a;
}
GuestAddr ToGuest(const sockaddr_in& a) {
    GuestAddr g{};
    g.len = sizeof(g);
    g.family = 2;
    g.port = a.sin_port;
    g.addr = a.sin_addr.s_addr;
    return g;
}

bool IsBroadcast(u32 ip) { // host order
    return ip == 0xFFFFFFFFu || (ldn_net::Loopback() ? (ip & 0x00FFFFFFu) == 0x00FFFFFFu && (ip >> 24) == 127
                                                     : ip == ldn_net::LanBroadcast());
}

// The game's fixed ports on the online server's address -> the server's real ports (hle/online.h).
void MapOnline(sockaddr_in& a) {
    u32 ip = ntohl(a.sin_addr.s_addr);
    u16 port = ntohs(a.sin_port);
    online::MapEndpoint(ip, port);
    a.sin_port = htons(port);
}

void Reply(Request& r, s32 ret, s32 err) {
    r.Push<s32>(ret);
    r.Push<s32>(err);
}
// ret = -1 and the errno of the last Winsock error, or ret
void ReplyWsa(Request& r, int ret) {
    if (ret == SOCKET_ERROR) {
        const int e = WSAGetLastError();
        Reply(r, -1, Errno(e));
    } else {
        Reply(r, ret, 0);
    }
}

// The game's option to the host's (level, name); false: not supported (accepted and ignored).
bool MapOption(s32 level, s32 name, int& hl, int& hn) {
    if (level == kSolSocket) {
        hl = SOL_SOCKET;
        switch (name) {
        case 0x4: hn = SO_REUSEADDR; return true;
        case 0x8: hn = SO_KEEPALIVE; return true;
        case 0x20: hn = SO_BROADCAST; return true;
        case 0x80: hn = SO_LINGER; return true;
        case 0x1001: hn = SO_SNDBUF; return true;
        case 0x1002: hn = SO_RCVBUF; return true;
        case 0x1007: hn = SO_ERROR; return true;
        case 0x1008: hn = SO_TYPE; return true;
        default: return false;
        }
    }
    if (level == 0) { // IPPROTO_IP
        hl = IPPROTO_IP;
        switch (name) {
        case 4: hn = IP_TTL; return true;
        default: return false;
        }
    }
    if (level == 6 && name == 1) { // TCP_NODELAY
        hl = IPPROTO_TCP, hn = TCP_NODELAY;
        return true;
    }
    return false;
}

class BsdService final : public Service {
public:
    explicit BsdService(std::string n) : Service(std::move(n)) {
        Reg(0, "RegisterClient", [](Request& r) {
            StartWsa();
            r.Push<s32>(0);
        });
        Ok(1, "StartMonitoring");
        auto socket_ = [](Request& r) {
            const s32 domain = r.ArgAt<s32>(0), type = r.ArgAt<s32>(4), proto = r.ArgAt<s32>(8);
            if (domain != 2 || (type != 1 && type != 2)) {
                Reply(r, -1, kEOPNOTSUPP);
                return;
            }
            SOCKET s = socket(AF_INET, type == 1 ? SOCK_STREAM : SOCK_DGRAM, proto ? proto : (type == 1 ? IPPROTO_TCP : IPPROTO_UDP));
            if (s == INVALID_SOCKET) {
                ReplyWsa(r, SOCKET_ERROR);
                return;
            }
            if (type == 2) { // (no WSAECONNRESET on a UDP socket after a send to a closed port)
                BOOL off = FALSE;
                DWORD ret = 0;
                WSAIoctl(s, _WSAIOW(IOC_VENDOR, 12), &off, sizeof(off), nullptr, 0, &ret, nullptr, nullptr);
            }
            std::lock_guard lk(g_mutex);
            const s32 fd = g_next++;
            g_socks[fd] = {s, type};
            LOG_INFO("bsd", "Socket {}: {}", fd, type == 1 ? "TCP" : "UDP");
            Reply(r, fd, 0);
        };
        Reg(2, "Socket", socket_);
        Reg(3, "SocketExempt", socket_);
        Reg(5, "Select", [](Request& r) { Select(r); });
        Reg(6, "Poll", [](Request& r) { Poll(r); });
        Reg(8, "Recv", [](Request& r) { RecvFrom(r, false); });
        Reg(9, "RecvFrom", [](Request& r) { RecvFrom(r, true); });
        Reg(10, "Send", [](Request& r) { SendTo(r, false); });
        Reg(11, "SendTo", [](Request& r) { SendTo(r, true); });
        Reg(12, "Accept", [](Request& r) {
            Sock s;
            if (!Find(r.ArgAt<s32>(0), s)) {
                Reply(r, -1, kEBADF);
                return;
            }
            sockaddr_in a{};
            int al = sizeof(a);
            SOCKET c = accept(s.s, reinterpret_cast<sockaddr*>(&a), &al);
            if (c == INVALID_SOCKET) {
                ReplyWsa(r, SOCKET_ERROR);
                r.Push<u32>(0);
                return;
            }
            const GuestAddr g = ToGuest(a);
            r.WriteOut(&g, sizeof(g));
            std::lock_guard lk(g_mutex);
            const s32 fd = g_next++;
            g_socks[fd] = {c, 1};
            Reply(r, fd, 0);
            r.Push<u32>(sizeof(g));
        });
        Reg(13, "Bind", [](Request& r) {
            Sock s;
            const s32 fd = r.ArgAt<s32>(0);
            if (!Find(fd, s)) {
                Reply(r, -1, kEBADF);
                return;
            }
            sockaddr_in a = ToHost(r.ReadIn());
            if (ldn_net::Loopback() && a.sin_addr.s_addr == INADDR_ANY)
                a.sin_addr.s_addr = htonl(ldn_net::LanIp());
            const int ret = bind(s.s, reinterpret_cast<sockaddr*>(&a), sizeof(a));
            char ip[32];
            inet_ntop(AF_INET, &a.sin_addr, ip, sizeof(ip));
            LOG_INFO("bsd", "Bind {} to {}:{}{}", fd, ip, ntohs(a.sin_port), ret ? fmt::format(" failed ({})", WSAGetLastError()) : "");
            ReplyWsa(r, ret);
        });
        Reg(14, "Connect", [](Request& r) {
            Sock s;
            if (!Find(r.ArgAt<s32>(0), s)) {
                Reply(r, -1, kEBADF);
                return;
            }
            sockaddr_in a = ToHost(r.ReadIn());
            if (s.type == 1 && !online::TcpAllowed(ntohl(a.sin_addr.s_addr))) {
                LOG_WARN("bsd", "Connect {}: a TCP connection to an address that is neither the online server nor "
                                "local was refused", r.ArgAt<s32>(0));
                Reply(r, -1, kENETUNREACH);
                return;
            }
            MapOnline(a);
            const int ret = connect(s.s, reinterpret_cast<sockaddr*>(&a), sizeof(a));
            const int err = ret ? WSAGetLastError() : 0;
            LOG_INFO("bsd", "Connect {} to port {}: {}", r.ArgAt<s32>(0), ntohs(a.sin_port),
                     !ret ? "done" : err == WSAEWOULDBLOCK ? "in progress" : fmt::format("failed ({})", err));
            WSASetLastError(err);
            ReplyWsa(r, ret);
        });
        auto name = [](Request& r, bool peer) {
            Sock s;
            if (!Find(r.ArgAt<s32>(0), s)) {
                Reply(r, -1, kEBADF);
                r.Push<u32>(0);
                return;
            }
            sockaddr_in a{};
            int al = sizeof(a);
            const int ret = peer ? getpeername(s.s, reinterpret_cast<sockaddr*>(&a), &al)
                                 : getsockname(s.s, reinterpret_cast<sockaddr*>(&a), &al);
            const GuestAddr g = ToGuest(a);
            r.WriteOut(&g, sizeof(g));
            ReplyWsa(r, ret);
            r.Push<u32>(sizeof(g));
        };
        Reg(15, "GetPeerName", [name](Request& r) { name(r, true); });
        Reg(16, "GetSockName", [name](Request& r) { name(r, false); });
        Reg(17, "GetSockOpt", [](Request& r) {
            Sock s;
            if (!Find(r.ArgAt<s32>(0), s)) {
                Reply(r, -1, kEBADF);
                r.Push<u32>(0);
                return;
            }
            int hl, hn;
            int v = 0, vl = sizeof(v);
            int ret = 0;
            if (MapOption(r.ArgAt<s32>(4), r.ArgAt<s32>(8), hl, hn)) {
                ret = getsockopt(s.s, hl, hn, reinterpret_cast<char*>(&v), &vl);
                if (hl == SOL_SOCKET && hn == SO_ERROR)
                    v = Errno(v);
                if (hl == SOL_SOCKET && hn == SO_TYPE)
                    v = v == SOCK_STREAM ? 1 : 2;
            }
            r.WriteOut(&v, sizeof(v));
            ReplyWsa(r, ret);
            r.Push<u32>(sizeof(v));
        });
        Reg(18, "Listen", [](Request& r) {
            Sock s;
            if (!Find(r.ArgAt<s32>(0), s)) {
                Reply(r, -1, kEBADF);
                return;
            }
            ReplyWsa(r, listen(s.s, r.ArgAt<s32>(4)));
        });
        Reg(19, "Ioctl", [](Request& r) { Reply(r, 0, 0); });
        Reg(20, "Fcntl", [](Request& r) {
            const s32 fd = r.ArgAt<s32>(0), cmd = r.ArgAt<s32>(4), arg = r.ArgAt<s32>(8);
            std::lock_guard lk(g_mutex);
            auto it = g_socks.find(fd);
            if (it == g_socks.end()) {
                Reply(r, -1, kEBADF);
                return;
            }
            if (cmd == kFGetfl) {
                Reply(r, it->second.nonblock ? kONonblock : 0, 0);
            } else if (cmd == kFSetfl) {
                u_long nb = (arg & kONonblock) ? 1 : 0;
                ioctlsocket(it->second.s, FIONBIO, &nb);
                it->second.nonblock = nb != 0;
                Reply(r, 0, 0);
            } else {
                Reply(r, 0, 0);
            }
        });
        Reg(21, "SetSockOpt", [](Request& r) {
            const s32 fd = r.ArgAt<s32>(0), level = r.ArgAt<s32>(4), opt = r.ArgAt<s32>(8);
            const std::vector<u8> v = r.ReadIn();
            std::lock_guard lk(g_mutex);
            auto it = g_socks.find(fd);
            if (it == g_socks.end()) {
                Reply(r, -1, kEBADF);
                return;
            }
            int hl, hn;
            if (!MapOption(level, opt, hl, hn)) {
                LOG_DEBUG("bsd", "SetSockOpt {} level {:#x} option {:#x} ignored", fd, level, opt);
                Reply(r, 0, 0);
                return;
            }
            if (hl == SOL_SOCKET && hn == SO_BROADCAST && v.size() >= 4)
                it->second.broadcast = *reinterpret_cast<const s32*>(v.data()) != 0;
            if (hl == SOL_SOCKET && hn == SO_LINGER) {
                linger l{};
                if (v.size() >= 8)
                    l.l_onoff = u_short(*reinterpret_cast<const s32*>(v.data())), l.l_linger = u_short(*reinterpret_cast<const s32*>(v.data() + 4));
                ReplyWsa(r, setsockopt(it->second.s, hl, hn, reinterpret_cast<const char*>(&l), sizeof(l)));
                return;
            }
            ReplyWsa(r, setsockopt(it->second.s, hl, hn, reinterpret_cast<const char*>(v.data()), int(v.size())));
        });
        Reg(22, "Shutdown", [](Request& r) {
            Sock s;
            if (!Find(r.ArgAt<s32>(0), s)) {
                Reply(r, -1, kEBADF);
                return;
            }
            ReplyWsa(r, shutdown(s.s, r.ArgAt<s32>(4)));
        });
        Reg(24, "Write", [](Request& r) { SendTo(r, false); });
        Reg(25, "Read", [](Request& r) { RecvFrom(r, false); });
        Reg(26, "Close", [](Request& r) {
            const s32 fd = r.ArgAt<s32>(0);
            std::lock_guard lk(g_mutex);
            auto it = g_socks.find(fd);
            if (it == g_socks.end()) {
                Reply(r, -1, kEBADF);
                return;
            }
            closesocket(it->second.s);
            g_socks.erase(it);
            LOG_INFO("bsd", "Close {}", fd);
            Reply(r, 0, 0);
        });
        for (u32 id : {4u, 7u, 23u, 27u, 28u, 29u, 30u, 31u, 32u})
            Reg(id, "socket call (not supported)", [](Request& r) { Reply(r, -1, kEOPNOTSUPP); });
    }

private:
    static void RecvFrom(Request& r, bool from) {
        const s32 fd = r.ArgAt<s32>(0), flags = r.ArgAt<s32>(4);
        Sock s;
        if (!Find(fd, s)) {
            Reply(r, -1, kEBADF);
            if (from)
                r.Push<u32>(0);
            return;
        }
        std::vector<char> buf(r.OutSize(0));
        sockaddr_in a{};
        int al = sizeof(a);
        int hf = 0;
        if (flags & 0x1) hf |= MSG_OOB;
        if (flags & 0x2) hf |= MSG_PEEK;
        // MSG_DONTWAIT (0x80 on the Switch): non-blocking for this call
        const bool dontwait = (flags & 0x80) && !s.nonblock;
        if (dontwait) {
            u_long nb = 1;
            ioctlsocket(s.s, FIONBIO, &nb);
        }
        const int n = recvfrom(s.s, buf.data(), int(buf.size()), hf, reinterpret_cast<sockaddr*>(&a), &al);
        const int err = n == SOCKET_ERROR ? WSAGetLastError() : 0;
        if (dontwait) {
            u_long nb = 0;
            ioctlsocket(s.s, FIONBIO, &nb);
        }
        if (n > 0)
            r.WriteOut(buf.data(), size_t(n), 0);
        if (from && n >= 0) {
            const GuestAddr g = ToGuest(a);
            r.WriteOut(&g, sizeof(g), 1);
        }
        if (n == SOCKET_ERROR && err == WSAEMSGSIZE) { // (Windows: a datagram bigger than the buffer: its start is in buf)
            r.WriteOut(buf.data(), buf.size(), 0);
            Reply(r, int(buf.size()), 0);
        } else {
            Reply(r, n == SOCKET_ERROR ? -1 : n, Errno(err));
        }
        if (from)
            r.Push<u32>(n >= 0 ? sizeof(GuestAddr) : 0);
    }

    static void SendTo(Request& r, bool to) {
        const s32 fd = r.ArgAt<s32>(0);
        Sock s;
        if (!Find(fd, s)) {
            Reply(r, -1, kEBADF);
            return;
        }
        const std::vector<u8> data = r.ReadIn(0);
        if (!to) {
            ReplyWsa(r, send(s.s, reinterpret_cast<const char*>(data.data()), int(data.size()), 0));
            return;
        }
        sockaddr_in a = ToHost(r.ReadIn(1));
        MapOnline(a);
        const u32 ip = ntohl(a.sin_addr.s_addr);
        if (!online::UdpAllowed(ip) && (ip & ldn_net::LanMask()) != (ldn_net::LanIp() & ldn_net::LanMask())) {
            static std::atomic<int> logged{0};
            if (logged++ < 5)
                LOG_WARN("bsd", "SendTo {}: a datagram to an address that is not local was not sent", fd);
            Reply(r, int(data.size()), 0);
            return;
        }
        if (ldn_net::Loopback() && IsBroadcast(ip)) { // every other game on this PC
            int sent = 0;
            for (u32 i = 1; i <= 16; i++) {
                if ((0x7F000000u | i) == ldn_net::LanIp())
                    continue;
                a.sin_addr.s_addr = htonl(0x7F000000u | i);
                if (sendto(s.s, reinterpret_cast<const char*>(data.data()), int(data.size()), 0, reinterpret_cast<sockaddr*>(&a), sizeof(a)) > 0)
                    sent++;
            }
            Reply(r, int(data.size()), 0);
            return;
        }
        ReplyWsa(r, sendto(s.s, reinterpret_cast<const char*>(data.data()), int(data.size()), 0, reinterpret_cast<sockaddr*>(&a), sizeof(a)));
    }

    // pollfd: s32 fd, s16 events, s16 revents
    static void Poll(Request& r) {
        std::vector<u8> in = r.ReadIn();
        const s32 nfds = r.ArgAt<s32>(0), timeout = r.ArgAt<s32>(4);
        const size_t n = std::min<size_t>(size_t(std::max(nfds, 0)), in.size() / 8);
        std::vector<WSAPOLLFD> host(n);
        for (size_t i = 0; i < n; i++) {
            s32 fd;
            s16 ev;
            std::memcpy(&fd, &in[i * 8], 4);
            std::memcpy(&ev, &in[i * 8 + 4], 2);
            Sock s;
            host[i].fd = Find(fd, s) ? s.s : INVALID_SOCKET;
            host[i].events = short((ev & (kPollIn | kPollPri) ? POLLRDNORM : 0) | (ev & kPollOut ? POLLWRNORM : 0));
        }
        int ret = 0;
        std::vector<size_t> valid;
        std::vector<WSAPOLLFD> real;
        for (size_t i = 0; i < n; i++)
            if (host[i].fd != INVALID_SOCKET)
                valid.push_back(i), real.push_back(host[i]);
        if (!real.empty())
            ret = WSAPoll(real.data(), ULONG(real.size()), timeout);
        else if (timeout > 0)
            Sleep(DWORD(timeout));
        for (size_t k = 0; k < valid.size(); k++)
            host[valid[k]].revents = real[k].revents;
        int count = 0;
        for (size_t i = 0; i < n; i++) {
            const short h = host[i].revents;
            s16 out = 0;
            if (host[i].fd == INVALID_SOCKET)
                out = kPollNval;
            else {
                if (h & (POLLRDNORM | POLLRDBAND)) out |= kPollIn;
                if (h & POLLWRNORM) out |= kPollOut;
                if (h & POLLERR) out |= kPollErr;
                if (h & POLLHUP) out |= kPollHup;
                if (h & POLLNVAL) out |= kPollNval;
            }
            count += out != 0;
            std::memcpy(&in[i * 8 + 6], &out, 2);
        }
        r.WriteOut(in);
        if (ret == SOCKET_ERROR)
            ReplyWsa(r, SOCKET_ERROR);
        else
            Reply(r, count, 0);
    }

    // Select: nfds, then an optional timeval {bool set; s64 sec; s64 usec}; fd_sets of 1024 bits in and out.
    static void Select(Request& r) {
        const s32 nfds = r.ArgAt<s32>(0);
        const bool has_timeout = r.ArgAt<u8>(8) != 0;
        const s64 sec = r.ArgAt<s64>(16), usec = r.ArgAt<s64>(24);
        std::vector<u8> sets[3];
        for (int k = 0; k < 3; k++)
            sets[k] = r.ReadIn(size_t(k));
        std::vector<WSAPOLLFD> fds;
        std::vector<std::pair<s32, int>> who; // (fd, set mask)
        for (s32 fd = 0; fd < std::min(nfds, 1024); fd++) {
            int mask = 0;
            for (int k = 0; k < 3; k++)
                if (sets[k].size() > size_t(fd / 8) && (sets[k][size_t(fd / 8)] >> (fd % 8) & 1))
                    mask |= 1 << k;
            Sock s;
            if (!mask || !Find(fd, s))
                continue;
            WSAPOLLFD p{};
            p.fd = s.s;
            p.events = short((mask & 1 ? POLLRDNORM : 0) | (mask & 2 ? POLLWRNORM : 0));
            fds.push_back(p);
            who.push_back({fd, mask});
        }
        const int ms = has_timeout ? int(sec * 1000 + usec / 1000) : -1;
        int ret = fds.empty() ? 0 : WSAPoll(fds.data(), ULONG(fds.size()), ms);
        for (auto& s : sets)
            std::fill(s.begin(), s.end(), 0);
        int count = 0;
        for (size_t i = 0; ret != SOCKET_ERROR && i < fds.size(); i++) {
            const s32 fd = who[i].first;
            const short h = fds[i].revents;
            auto mark = [&](int k) {
                if (sets[k].size() > size_t(fd / 8))
                    sets[k][size_t(fd / 8)] |= u8(1 << (fd % 8)), count++;
            };
            if ((who[i].second & 1) && (h & (POLLRDNORM | POLLHUP | POLLERR))) mark(0);
            if ((who[i].second & 2) && (h & POLLWRNORM)) mark(1);
            if ((who[i].second & 4) && (h & POLLERR)) mark(2);
        }
        for (int k = 0; k < 3; k++)
            if (!sets[k].empty())
                r.WriteOut(sets[k], size_t(k));
        if (ret == SOCKET_ERROR)
            ReplyWsa(r, SOCKET_ERROR);
        else
            Reply(r, count, 0);
    }
};

} // namespace

bool BsdHostSocket(s32 fd, u64& host_socket) {
    Sock s;
    if (!Find(fd, s))
        return false;
    host_socket = u64(s.s);
    return true;
}

void RegisterBsd(ServiceManager& sm) {
    for (const char* n : {"bsd:u", "bsd:s", "bsd:a"})
        sm.RegisterService(n, [n] { return Make<BsdService>(n); });
}

} // namespace hle
