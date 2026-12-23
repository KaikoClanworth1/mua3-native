// ldn: the Switch's local wireless play (CO-OP > LAN) over the PC's network.
//
// Each game is a node with an IPv4 address: the PC's LAN address, or MUA3_LAN_IP (test aid: 127.0.0.x, several
// games on one PC). The game's own traffic goes through nn::socket (bsd, services/bsd.cpp) to those addresses.
//
// Rooms are found and joined with the LAN protocol that ldn_mitm (modded consoles) and Ryujinx's "ldn_mitm" mode
// speak, so those can share a room with the port on one network (written from a description of the protocol, no
// code of theirs: build/online/spec in the online work, summarised in docs/online.md). Port 11452 for both:
//   UDP  Scan          anyone -> the subnet's broadcast address       empty
//        ScanResponse  host -> the scanner                            the room's NetworkInfo
//   TCP  Connect       station -> host (the station connects)         the station's NodeInfo
//        SyncNetwork   host -> every station, after each change       the room's NetworkInfo
// Each message: 12-byte header (magic, type, compressed, length, original length), then the body, whose zero bytes
// may be run-length coded. A station leaves, or a room closes, by closing the TCP connection.
// There is no password or encryption in this protocol: anyone on the network who speaks it can see and join.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#include "core/hle/ldn_net.h"
#include "core/hle/net_platform.h"
#include "core/hle/service.h"

namespace hle {
namespace {

constexpr u16 kPort = 11452;
constexpr u32 kMagic = 0x11451400;
constexpr int kNodesMax = 8;
constexpr size_t kBufferMax = 2048;

#pragma pack(push, 1)
struct NodeInfo { // 0x40
    u32 ipv4;     // host order
    u8 mac[6];
    s8 node_id;
    u8 is_connected;
    char user_name[0x21];
    u8 reserved1;
    s16 local_communication_version;
    u8 reserved2[0x10];
};
struct NetworkInfo { // 0x480
    // NetworkId
    u64 local_communication_id;
    u8 pad0[2];
    u16 scene_id;
    u8 pad1[4];
    u8 session_id[0x10];
    // CommonNetworkInfo
    u8 bssid[6];
    u8 ssid_length;
    char ssid[0x21];
    s16 channel;
    s8 link_level;
    u8 network_type;
    u8 pad2[4];
    // LdnNetworkInfo
    u8 security_parameter[0x10];
    u16 security_mode;
    u8 station_accept_policy;
    u8 has_action_frame;
    u8 pad3[2];
    u8 node_count_max;
    u8 node_count;
    NodeInfo nodes[kNodesMax];
    u8 pad4[2];
    u16 advertise_data_size;
    u8 advertise_data[0x180];
    u8 pad5[0x8C];
    u64 random_authentication_id;
};
struct NetworkConfig { // 0x20
    u64 local_communication_id;
    u8 pad0[2];
    u16 scene_id;
    u8 pad1[4];
    s16 channel;
    u8 node_count_max;
    u8 pad2;
    u16 local_communication_version;
    u8 pad3[0xA];
};
struct Header { // 12 bytes, little endian
    u32 magic;
    u8 type;
    u8 compressed;
    u16 length;            // of the body as sent
    u16 decompress_length; // of the body before compression (0: not compressed)
    u16 reserved;
};
#pragma pack(pop)
static_assert(sizeof(NodeInfo) == 0x40 && sizeof(NetworkInfo) == 0x480 && sizeof(NetworkConfig) == 0x20 &&
              sizeof(Header) == 12);

enum Type : u8 { kScan = 0, kScanResponse = 1, kConnect = 2, kSyncNetwork = 3 };
enum State : u32 { kNone, kInitialized, kAccessPoint, kAccessPointCreated, kStation, kStationConnected, kError };

constexpr Result kResultBadState = 203 | (32 << 9);
constexpr Result kResultConnectFailed = 203 | (64 << 9);

std::string IpText(u32 ip) {
    return fmt::format("{}.{}.{}.{}", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
}

// ---------------------------------------------------------------- the wire form
// Zero bytes are run-length coded: a zero and the number of zeros that follow it (0-255).
std::vector<u8> Compress(const u8* in, size_t n) {
    std::vector<u8> out;
    for (size_t i = 0; i < n;) {
        if (in[i]) {
            out.push_back(in[i++]);
            continue;
        }
        size_t run = 1;
        while (i + run < n && !in[i + run] && run < 256)
            run++;
        out.push_back(0);
        out.push_back(u8(run - 1));
        i += run;
    }
    return out;
}
bool Decompress(const u8* in, size_t n, std::vector<u8>& out) {
    out.clear();
    for (size_t i = 0; i < n; i++) {
        if (in[i]) {
            out.push_back(in[i]);
        } else {
            if (++i >= n)
                return false;
            out.insert(out.end(), size_t(in[i]) + 1, 0);
        }
        if (out.size() > kBufferMax)
            return false;
    }
    return true;
}

// One message: header + body (compressed when that is smaller).
std::vector<u8> Pack(Type type, const void* body, size_t n) {
    Header h{};
    h.magic = kMagic;
    h.type = type;
    std::vector<u8> data;
    if (n) {
        data = Compress(static_cast<const u8*>(body), n);
        if (data.size() < n) {
            h.compressed = 1;
            h.decompress_length = u16(n);
        } else {
            data.assign(static_cast<const u8*>(body), static_cast<const u8*>(body) + n);
        }
    }
    h.length = u16(data.size());
    std::vector<u8> out(sizeof(h) + data.size());
    std::memcpy(out.data(), &h, sizeof(h));
    if (!data.empty())
        std::memcpy(out.data() + sizeof(h), data.data(), data.size());
    return out;
}

// Takes one whole message off the front of `buf`. 1: got one (type, body); 0: more bytes needed; -1: not ours.
int Unpack(std::vector<u8>& buf, u8& type, std::vector<u8>& body) {
    if (buf.size() < sizeof(Header))
        return 0;
    Header h;
    std::memcpy(&h, buf.data(), sizeof(h));
    if (h.magic != kMagic || sizeof(h) + h.length > kBufferMax)
        return -1;
    if (buf.size() < sizeof(h) + h.length)
        return 0;
    const u8* p = buf.data() + sizeof(h);
    bool ok = true;
    if (h.compressed)
        ok = Decompress(p, h.length, body) && body.size() == h.decompress_length;
    else
        body.assign(p, p + h.length);
    type = h.type;
    buf.erase(buf.begin(), buf.begin() + sizeof(h) + h.length);
    return ok ? 1 : -1;
}

void CloseSocket(net::Socket& s) {
    if (s == net::kInvalid)
        return;
#ifdef _WIN32
    closesocket(s);
#else
    ::close(s);
#endif
    s = net::kInvalid;
}

class Lan {
public:
    static Lan& Get() {
        static Lan l;
        return l;
    }

    std::mutex m;
    State state = kNone;
    NetworkInfo info{};      // the room (host: ours; station: the host's latest)
    NetworkConfig config{};
    u32 host_ip = 0;         // station: the room's host
    u16 disconnect_reason = 0;
    std::array<u8, kNodesMax> node_changes{}; // since the last GetNetworkInfoLatestUpdate: bit 0 joined, bit 1 left
    std::array<NetworkInfo, 16> found{};      // scan answers, one per host
    int found_count = 0;
    std::shared_ptr<kernel::Event> event;
    char user_name[0x21] = "Player";

    u32 Ip() const { return ldn_net::LanIp(); }

    void Start() {
        std::lock_guard lk(m);
        if (udp_ != net::kInvalid)
            return;
        net::Start();
        udp_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        int yes = 1;
        setsockopt(udp_, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&yes), sizeof(yes));
        // loopback mode: our own address (several games share the PC); LAN: any (broadcasts reach us)
        if (!ldn_net::Loopback())
            setsockopt(udp_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
        sockaddr_in a = Address(ldn_net::Loopback() ? Ip() : 0);
        if (bind(udp_, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0)
            LOG_ERROR("ldn", "LAN port {} (UDP) on {} could not be opened: rooms will not be found", kPort,
                      IpText(ntohl(a.sin_addr.s_addr)));
        LOG_INFO("ldn", "LAN play on {} ({})", IpText(Ip()),
                 ldn_net::Loopback() ? "loopback test mode" : "the PC's network");
        std::thread([this] { Worker(); }).detach();
    }

    void Signal() {
        if (event)
            kernel::K().SignalEvent(*event);
    }

    // ---- station (call with m held)
    // A Scan to everyone who could host: the subnet's broadcast address, or 127.0.0.1-16 in loopback mode.
    void SendScan() {
        const std::vector<u8> p = Pack(kScan, nullptr, 0);
        auto to = [&](u32 ip) {
            sockaddr_in a = Address(ip);
            sendto(udp_, reinterpret_cast<const char*>(p.data()), int(p.size()), 0, reinterpret_cast<sockaddr*>(&a),
                   sizeof(a));
        };
        if (ldn_net::Loopback()) {
            for (u32 i = 1; i <= 16; i++)
                if ((0x7F000000u | i) != Ip())
                    to(0x7F000000u | i);
            return;
        }
        if (const u32 bc = ldn_net::LanBroadcast())
            to(bc);
        to(0xFFFFFFFFu);
    }
    // Connects to the host and sends our NodeInfo. The host's first SyncNetwork (Worker) makes us connected.
    bool ConnectHost(u32 ip) {
        CloseSocket(host_);
        host_buf_.clear();
        net::Socket s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == net::kInvalid)
            return false;
        if (ldn_net::Loopback()) { // (leave from our own address, so the host tells the games on this PC apart)
            sockaddr_in me = Address(Ip());
            me.sin_port = 0;
            bind(s, reinterpret_cast<sockaddr*>(&me), sizeof(me));
        }
        net::SetNonBlocking(s, true);
        sockaddr_in a = Address(ip);
        connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        pollfd p{};
        p.fd = s;
        p.events = POLLWRNORM;
        int err = 0;
        socklen_t el = sizeof(err);
        if (net::Poll(&p, 1, 3000) <= 0 || !(p.revents & POLLWRNORM) ||
            getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &el) != 0 || err) {
            CloseSocket(s);
            return false;
        }
        net::SetNonBlocking(s, false);
        int yes = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&yes), sizeof(yes));
        NodeInfo me{};
        me.ipv4 = Ip();
        ldn_net::MacFor(Ip(), me.mac);
        me.is_connected = 1;
        std::memcpy(me.user_name, user_name, sizeof(me.user_name));
        me.local_communication_version = s16(config.local_communication_version);
        const std::vector<u8> msg = Pack(kConnect, &me, sizeof(me));
        if (send(s, reinterpret_cast<const char*>(msg.data()), int(msg.size()), 0) != int(msg.size())) {
            CloseSocket(s);
            return false;
        }
        host_ = s;
        host_ip = ip;
        return true;
    }
    void LeaveHost() {
        CloseSocket(host_);
        host_buf_.clear();
    }

    // ---- host (call with m held)
    bool OpenRoom() {
        CloseRoom();
        listen_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        int yes = 1;
        setsockopt(listen_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
        sockaddr_in a = Address(ldn_net::Loopback() ? Ip() : 0);
        if (bind(listen_, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || listen(listen_, 10) != 0) {
            LOG_ERROR("ldn", "LAN port {} (TCP) could not be opened: nobody can join this room", kPort);
            CloseSocket(listen_);
            return false;
        }
        return true;
    }
    void CloseRoom() {
        CloseSocket(listen_);
        for (auto& st : stations_) {
            CloseSocket(st.sock);
            st.buf.clear();
            st.seated = false;
        }
    }
    // The room to every seated station.
    void SyncAll() {
        const std::vector<u8> msg = Pack(kSyncNetwork, &info, sizeof(info));
        for (int i = 1; i < kNodesMax; i++)
            if (stations_[i].sock != net::kInvalid && stations_[i].seated)
                send(stations_[i].sock, reinterpret_cast<const char*>(msg.data()), int(msg.size()), 0);
    }

private:
    struct Station {
        net::Socket sock = net::kInvalid;
        std::vector<u8> buf;
        bool seated = false; // its Connect message has come
    };
    net::Socket udp_ = net::kInvalid, listen_ = net::kInvalid, host_ = net::kInvalid;
    std::array<Station, kNodesMax> stations_; // index = node id (0 unused)
    std::vector<u8> host_buf_;

    static sockaddr_in Address(u32 ip) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(kPort);
        a.sin_addr.s_addr = htonl(ip);
        return a;
    }
    void CountNodes() {
        info.node_count = 0;
        for (auto& x : info.nodes)
            info.node_count += x.is_connected;
    }

    void Worker() {
        std::vector<char> tmp(kBufferMax);
        for (;;) {
            // what to wait on (sockets are opened and closed by the service calls, under m)
            std::vector<pollfd> fds;
            std::vector<int> what; // -1 udp, -2 listener, -3 host, 1..7 station
            {
                std::lock_guard lk(m);
                auto add = [&](net::Socket s, int w) {
                    if (s == net::kInvalid)
                        return;
                    pollfd p{};
                    p.fd = s;
                    p.events = POLLRDNORM;
                    fds.push_back(p);
                    what.push_back(w);
                };
                add(udp_, -1);
                add(listen_, -2);
                add(host_, -3);
                for (int i = 1; i < kNodesMax; i++)
                    add(stations_[i].sock, i);
            }
            if (fds.empty() || net::Poll(fds.data(), unsigned(fds.size()), 100) <= 0) {
                if (fds.empty())
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
            std::lock_guard lk(m);
            for (size_t k = 0; k < fds.size(); k++) {
                if (!(fds[k].revents & (POLLRDNORM | POLLHUP | POLLERR)))
                    continue;
                const int w = what[k];
                if (w == -1)
                    OnUdp(tmp);
                else if (w == -2)
                    OnAccept();
                else if (w == -3 && host_ == fds[k].fd)
                    OnHostData(tmp);
                else if (w > 0 && stations_[w].sock == fds[k].fd)
                    OnStationData(w, tmp);
            }
        }
    }

    void OnUdp(std::vector<char>& tmp) {
        sockaddr_in from{};
        socklen_t fl = sizeof(from);
        const int n = int(recvfrom(udp_, tmp.data(), int(tmp.size()), 0, reinterpret_cast<sockaddr*>(&from), &fl));
        if (n < int(sizeof(Header)))
            return;
        if (ntohl(from.sin_addr.s_addr) == Ip())
            return; // our own broadcast
        std::vector<u8> buf(tmp.begin(), tmp.begin() + n), body;
        u8 type = 0;
        if (Unpack(buf, type, body) != 1)
            return;
        if (type == kScan) {
            if (state != kAccessPointCreated)
                return;
            const std::vector<u8> msg = Pack(kScanResponse, &info, sizeof(info));
            sendto(udp_, reinterpret_cast<const char*>(msg.data()), int(msg.size()), 0,
                   reinterpret_cast<sockaddr*>(&from), sizeof(from));
        } else if (type == kScanResponse && body.size() == sizeof(NetworkInfo)) {
            NetworkInfo ni;
            std::memcpy(&ni, body.data(), sizeof(ni));
            int slot = -1;
            for (int i = 0; i < found_count; i++)
                if (!std::memcmp(found[i].bssid, ni.bssid, 6))
                    slot = i;
            if (slot < 0 && found_count < int(found.size()))
                slot = found_count++;
            if (slot >= 0)
                found[slot] = ni;
        }
    }

    void OnAccept() {
        sockaddr_in from{};
        socklen_t fl = sizeof(from);
        net::Socket s = accept(listen_, reinterpret_cast<sockaddr*>(&from), &fl);
        if (s == net::kInvalid)
            return;
        const int limit = std::min<int>(kNodesMax, std::max<int>(info.node_count_max, 1));
        for (int i = 1; i < limit; i++)
            if (stations_[i].sock == net::kInvalid) {
                int yes = 1;
                setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&yes), sizeof(yes));
                stations_[i] = {s, {}, false};
                return;
            }
        LOG_WARN("ldn", "{} asked to join a full room", IpText(ntohl(from.sin_addr.s_addr)));
        CloseSocket(s);
    }

    // false: the connection is over (closed, or it sent something that is not this protocol)
    static bool Receive(net::Socket s, std::vector<u8>& buf, std::vector<char>& tmp) {
        const int n = int(recv(s, tmp.data(), int(tmp.size()), 0));
        if (n <= 0)
            return false;
        buf.insert(buf.end(), tmp.begin(), tmp.begin() + n);
        return buf.size() <= kBufferMax * 2;
    }

    void DropStation(int i) {
        CloseSocket(stations_[i].sock);
        stations_[i].buf.clear();
        const bool was = stations_[i].seated;
        stations_[i].seated = false;
        if (!was || state != kAccessPointCreated)
            return;
        LOG_INFO("ldn", "{} left (node {})", IpText(info.nodes[i].ipv4), i);
        info.nodes[i] = {};
        info.nodes[i].node_id = s8(i);
        node_changes[i] |= 2;
        CountNodes();
        SyncAll();
        Signal();
    }

    void OnStationData(int i, std::vector<char>& tmp) {
        Station& st = stations_[i];
        if (!Receive(st.sock, st.buf, tmp)) {
            DropStation(i);
            return;
        }
        for (;;) {
            u8 type = 0;
            std::vector<u8> body;
            const int got = Unpack(st.buf, type, body);
            if (got == 0)
                return;
            if (got < 0 || (type == kConnect && body.size() != sizeof(NodeInfo))) {
                DropStation(i);
                return;
            }
            if (type != kConnect || state != kAccessPointCreated)
                continue;
            // what the station says about itself is taken as it is, except its seat
            NodeInfo& n = info.nodes[i];
            std::memcpy(&n, body.data(), sizeof(n));
            n.node_id = s8(i);
            n.is_connected = 1;
            n.user_name[0x20] = 0;
            if (!st.seated)
                node_changes[i] |= 1;
            st.seated = true;
            CountNodes();
            LOG_INFO("ldn", "{} ({}) joined as node {}", IpText(n.ipv4), n.user_name, i);
            SyncAll();
            Signal();
        }
    }

    void OnHostData(std::vector<char>& tmp) {
        if (!Receive(host_, host_buf_, tmp)) {
            LeaveHost();
            if (state == kStationConnected) {
                LOG_INFO("ldn", "the host closed the room");
                state = kStation;
                disconnect_reason = 3; // destroyed by the host
                info = {};
                Signal();
            }
            return;
        }
        for (;;) {
            u8 type = 0;
            std::vector<u8> body;
            const int got = Unpack(host_buf_, type, body);
            if (got == 0)
                return;
            if (got < 0) {
                host_buf_.clear();
                return;
            }
            if (type != kSyncNetwork || body.size() != sizeof(NetworkInfo))
                continue;
            if (state != kStation && state != kStationConnected)
                continue;
            NetworkInfo ni;
            std::memcpy(&ni, body.data(), sizeof(ni));
            bool changed = true; // (every update is announced: the game reads the advertise data again)
            for (int i = 0; i < kNodesMax; i++)
                if (info.nodes[i].is_connected != ni.nodes[i].is_connected) {
                    node_changes[i] |= ni.nodes[i].is_connected ? 1 : 2;
                    changed = true;
                }
            info = ni;
            if (state == kStation) {
                state = kStationConnected;
                disconnect_reason = 0;
            }
            if (changed)
                Signal();
        }
    }
};

class IUserLocalCommunicationService final : public Service {
public:
    IUserLocalCommunicationService() : Service("ldn:IUserLocalCommunicationService") {
        auto& L = Lan::Get();
        Reg(0, "GetState", [&L](Request& r) {
            std::lock_guard lk(L.m);
            r.Push<u32>(L.state);
        });
        Reg(1, "GetNetworkInfo", [&L](Request& r) {
            std::lock_guard lk(L.m);
            if (!Connected(L)) {
                r.SetError(kResultBadState);
                return;
            }
            r.WriteOut(&L.info, sizeof(L.info));
        });
        Reg(2, "GetIpv4Address", [&L](Request& r) {
            r.Push<u32>(L.Ip());
            r.Push<u32>(ldn_net::Loopback() ? 0xFF000000u : ldn_net::LanMask());
        });
        Reg(3, "GetDisconnectReason", [&L](Request& r) {
            std::lock_guard lk(L.m);
            r.Push<u16>(L.disconnect_reason);
        });
        Reg(4, "GetSecurityParameter", [&L](Request& r) {
            std::lock_guard lk(L.m);
            if (!Connected(L)) {
                r.SetError(kResultBadState);
                return;
            }
            r.PushRaw(L.info.security_parameter, 0x10);
            r.PushRaw(L.info.session_id, 0x10);
        });
        Reg(5, "GetNetworkConfig", [&L](Request& r) {
            std::lock_guard lk(L.m);
            NetworkConfig c = L.config;
            if (L.state == kStationConnected) {
                c.local_communication_id = L.info.local_communication_id;
                c.scene_id = L.info.scene_id;
                c.channel = L.info.channel;
                c.node_count_max = L.info.node_count_max;
                c.local_communication_version = u16(L.info.nodes[0].local_communication_version);
            }
            r.PushRaw(&c, sizeof(c));
        });
        Reg(100, "AttachStateChangeEvent", [&L](Request& r) {
            std::lock_guard lk(L.m);
            if (!L.event)
                L.event = MakeEvent("ldn:state", false);
            r.PushCopy(L.event);
        });
        Reg(101, "GetNetworkInfoLatestUpdate", [&L](Request& r) {
            std::lock_guard lk(L.m);
            if (!Connected(L)) {
                r.SetError(kResultBadState);
                return;
            }
            r.WriteOut(&L.info, sizeof(L.info), 0);
            std::array<u8, kNodesMax * 8> upd{};
            for (int i = 0; i < kNodesMax; i++)
                upd[size_t(i) * 8] = L.node_changes[i];
            L.node_changes.fill(0);
            r.WriteOut(upd.data(), std::min<size_t>(upd.size(), r.OutSize(1)), 1);
        });
        auto scan = [&L](Request& r) {
            {
                std::lock_guard lk(L.m);
                if (L.state != kStation && L.state != kStationConnected && L.state != kAccessPoint &&
                    L.state != kAccessPointCreated) {
                    r.SetError(kResultBadState);
                    return;
                }
                L.found_count = 0;
                L.SendScan();
            }
            // (consoles and emulators wait a second for answers too; over a LAN tunnel they need it)
            std::this_thread::sleep_for(std::chrono::milliseconds(1000));
            std::lock_guard lk(L.m);
            // ScanFilter (after the channel): NetworkId (id, scene, session), ..., flags at +0x5C saying which count.
            // Other games' rooms on the network are left out by these.
            const u64 want_id = r.ArgAt<u64>(8);
            const u16 want_scene = r.ArgAt<u16>(8 + 0xA);
            const u32 flags = r.ArgAt<u32>(8 + 0x5C);
            std::vector<u8> out;
            u32 count = 0;
            const size_t max = r.OutSize() / sizeof(NetworkInfo);
            for (int i = 0; i < L.found_count && count < max; i++) {
                const NetworkInfo& ni = L.found[i];
                if ((flags & 0x01) && ni.local_communication_id != want_id)
                    continue;
                if ((flags & 0x20) && ni.scene_id != want_scene)
                    continue;
                if ((flags & 0x02) && std::memcmp(ni.session_id, r.args.data() + std::min<size_t>(8 + 0x10, r.args.size()),
                                                  r.args.size() >= 8 + 0x20 ? 0x10 : 0) != 0)
                    continue;
                out.insert(out.end(), reinterpret_cast<const u8*>(&ni), reinterpret_cast<const u8*>(&ni) + sizeof(ni));
                count++;
            }
            if (!out.empty())
                r.WriteOut(out);
            LOG_INFO("ldn", "Scan: {} room(s)", count);
            r.Push<u32>(count);
        };
        Reg(102, "Scan", scan);
        Reg(103, "ScanPrivate", scan);
        Ok(104, "SetWirelessControllerRestriction");
        Reg(200, "OpenAccessPoint", [&L](Request& r) { Set(L, r, kAccessPoint, {kInitialized, kAccessPoint}); });
        Reg(201, "CloseAccessPoint", [&L](Request& r) {
            Close(L);
            Set(L, r, kInitialized, {kAccessPoint, kAccessPointCreated});
        });
        auto create = [&L](Request& r) {
            std::lock_guard lk(L.m);
            if (L.state != kAccessPoint) {
                r.SetError(kResultBadState);
                return;
            }
            // CreateNetworkConfig: SecurityConfig (0x44), UserConfig (0x30), 4 padding, NetworkConfig
            const u16 security_mode = r.ArgAt<u16>(0);
            std::memcpy(L.user_name, r.args.data() + std::min<size_t>(0x44, r.args.size()), std::min<size_t>(0x20, r.args.size() > 0x44 ? r.args.size() - 0x44 : 0));
            L.user_name[0x20] = 0;
            if (r.args.size() >= 0x78 + sizeof(NetworkConfig))
                std::memcpy(&L.config, r.args.data() + 0x78, sizeof(NetworkConfig));
            NetworkInfo& ni = L.info;
            ni = {};
            std::random_device rd;
            for (auto& b : ni.session_id)
                b = u8(rd());
            for (auto& b : ni.security_parameter)
                b = u8(rd());
            ni.local_communication_id = L.config.local_communication_id;
            ni.scene_id = L.config.scene_id;
            ldn_net::MacFor(L.Ip(), ni.bssid);
            const std::string ssid = fmt::format("MUA3LAN{:08X}", L.Ip());
            ni.ssid_length = u8(ssid.size());
            std::memcpy(ni.ssid, ssid.data(), ssid.size());
            ni.channel = L.config.channel ? L.config.channel : 6;
            ni.link_level = 3;
            ni.network_type = 2; // ldn
            ni.security_mode = security_mode;
            ni.node_count_max = u8(std::clamp<int>(L.config.node_count_max, 1, kNodesMax));
            ni.node_count = 1;
            NodeInfo& me = ni.nodes[0];
            me.ipv4 = L.Ip();
            ldn_net::MacFor(L.Ip(), me.mac);
            me.node_id = 0;
            me.is_connected = 1;
            std::memcpy(me.user_name, L.user_name, sizeof(me.user_name));
            me.local_communication_version = s16(L.config.local_communication_version);
            for (int i = 1; i < kNodesMax; i++)
                ni.nodes[i].node_id = s8(i);
            ni.random_authentication_id = (u64(rd()) << 32) | rd();
            L.node_changes.fill(0);
            L.node_changes[0] = 1;
            if (!L.OpenRoom()) {
                ni = {};
                r.SetError(kResultBadState);
                return;
            }
            L.state = kAccessPointCreated;
            LOG_INFO("ldn", "CreateNetwork: room for {} on {} (id {:#x} scene {})", int(ni.node_count_max), IpText(L.Ip()),
                     ni.local_communication_id, ni.scene_id);
            L.Signal();
        };
        Reg(202, "CreateNetwork", create);
        Reg(203, "CreateNetworkPrivate", create);
        Reg(204, "DestroyNetwork", [&L](Request& r) {
            Close(L);
            Set(L, r, kAccessPoint, {kAccessPointCreated, kAccessPoint});
        });
        Ok(205, "Reject");
        Reg(206, "SetAdvertiseData", [&L](Request& r) {
            const std::vector<u8> d = r.ReadIn();
            std::lock_guard lk(L.m);
            L.info.advertise_data_size = u16(std::min<size_t>(d.size(), sizeof(L.info.advertise_data)));
            std::memset(L.info.advertise_data, 0, sizeof(L.info.advertise_data));
            std::memcpy(L.info.advertise_data, d.data(), L.info.advertise_data_size);
            if (L.state == kAccessPointCreated)
                L.SyncAll();
        });
        Reg(207, "SetStationAcceptPolicy", [&L](Request& r) {
            std::lock_guard lk(L.m);
            L.info.station_accept_policy = r.ArgAt<u8>(0);
        });
        Ok(208, "AddAcceptFilterEntry");
        Ok(209, "ClearAcceptFilter");
        Reg(300, "OpenStation", [&L](Request& r) { Set(L, r, kStation, {kInitialized, kStation}); });
        Reg(301, "CloseStation", [&L](Request& r) {
            Leave(L);
            Set(L, r, kInitialized, {kStation, kStationConnected});
        });
        auto connect = [&L](Request& r) {
            std::vector<u8> in = r.ReadIn();
            NetworkInfo target{};
            std::memcpy(&target, in.data(), std::min(in.size(), sizeof(target)));
            {
                std::lock_guard lk(L.m);
                if (L.state != kStation) {
                    r.SetError(kResultBadState);
                    return;
                }
                // ConnectNetworkData: SecurityConfig (0x44), UserConfig (0x30), version, option
                if (r.args.size() >= 0x44 + 0x21)
                    std::memcpy(L.user_name, r.args.data() + 0x44, 0x20);
                L.user_name[0x20] = 0;
                L.config.local_communication_version = u16(r.ArgAt<s32>(0x74));
                L.info = {};
                L.node_changes.fill(0);
                if (!target.node_count || !L.ConnectHost(target.nodes[0].ipv4)) {
                    LOG_WARN("ldn", "Connect: {} could not be reached", IpText(target.nodes[0].ipv4));
                    r.SetError(kResultConnectFailed);
                    return;
                }
            }
            for (int t = 0; t < 80; t++) { // up to 4 s for the host's first SyncNetwork (the worker takes it)
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                std::lock_guard lk(L.m);
                if (L.state == kStationConnected) {
                    LOG_INFO("ldn", "Connect: joined {}", IpText(L.host_ip));
                    return;
                }
            }
            {
                std::lock_guard lk(L.m);
                L.LeaveHost();
            }
            LOG_WARN("ldn", "Connect: no answer from {}", IpText(L.host_ip));
            r.SetError(kResultConnectFailed);
        };
        Reg(302, "Connect", connect);
        Reg(303, "ConnectPrivate", connect);
        Reg(304, "Disconnect", [&L](Request& r) {
            Leave(L);
            Set(L, r, kStation, {kStation, kStationConnected});
        });
        auto init = [&L](Request& r) {
            L.Start();
            std::lock_guard lk(L.m);
            if (L.state == kNone)
                L.state = kInitialized;
        };
        Reg(400, "Initialize", init);
        Reg(401, "Finalize", [&L](Request&) {
            Close(L);
            Leave(L);
            std::lock_guard lk(L.m);
            L.state = kNone;
        });
        Reg(402, "Initialize2", init);
    }

private:
    static bool Connected(Lan& L) { return L.state == kAccessPointCreated || L.state == kStationConnected; }
    static void Set(Lan& L, Request& r, State to, std::initializer_list<State> from) {
        std::lock_guard lk(L.m);
        if (std::find(from.begin(), from.end(), L.state) == from.end() && L.state != to) {
            LOG_WARN("ldn", "{}: state {} (wants {})", r.cmd, u32(L.state), u32(to));
            r.SetError(kResultBadState);
            return;
        }
        if (to == kInitialized || to == kAccessPoint || to == kStation)
            if (L.state != to && L.state != kAccessPointCreated && L.state != kStationConnected)
                L.info = {};
        L.state = to;
        L.Signal();
    }
    static void Close(Lan& L) { // host: the room goes away
        std::lock_guard lk(L.m);
        if (L.state != kAccessPointCreated)
            return;
        L.CloseRoom(); // (the stations see their connections close)
        L.info = {};
        LOG_INFO("ldn", "room closed");
    }
    static void Leave(Lan& L) { // station: leave the room
        std::lock_guard lk(L.m);
        if (L.state != kStationConnected)
            return;
        L.LeaveHost(); // (the host sees the connection close)
        L.info = {};
        L.disconnect_reason = 1; // by the user
        LOG_INFO("ldn", "left the room");
    }
};

class LdnService final : public Service {
public:
    explicit LdnService(std::string n) : Service(std::move(n)) {
        Reg(0, "CreateUserLocalCommunicationService",
            [](Request& r) { r.PushInterface(Make<IUserLocalCommunicationService>()); });
        Reg(1, "CreateClientProcessMonitor", [](Request& r) { r.PushInterface(MakeStub("ldn:IClientProcessMonitor")); });
    }
};

} // namespace

void RegisterLdn(ServiceManager& sm) {
    sm.RegisterService("ldn:u", [] { return Make<LdnService>("ldn:u"); });
}

} // namespace hle
