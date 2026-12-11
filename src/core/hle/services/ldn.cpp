// ldn: the Switch's local wireless play (CO-OP > LAN) over the PC's network.
//
// Each game is a node with an IPv4 address: the PC's LAN address, or MUA3_LAN_IP (test aid: 127.0.0.x, several
// games on one PC). The game's own traffic goes through nn::socket (bsd, services/bsd.cpp) to those addresses. Rooms
// are found and joined with our own small UDP protocol on port kPort:
//   SCAN   station -> everyone (broadcast; 127.0.0.1-16 in loopback mode)   the room's NetworkInfo comes back (ROOM)
//   JOIN   station -> host: user name, version      the host seats it and sends the room to everyone (ROOM)
//   LEAVE  station -> host                          the host drops it (ROOM to the rest)
//   CLOSE  host -> stations                         the room is gone
// The host is the room's truth: every change goes out to all stations as ROOM, which they take as their own.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <random>
#include <thread>

#include "core/hle/ldn_net.h"
#include "core/hle/service.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")

namespace hle {
namespace {

constexpr u16 kPort = 39741;
constexpr u32 kMagic = 0x4E414C4D; // "MLAN"
constexpr int kNodesMax = 8;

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
struct Msg {
    u32 magic;
    u32 type;
    u32 from_ip;
    s32 node_id;
    char user_name[0x21];
    u8 pad[3];
    s16 version;
    u16 pad2;
    NetworkInfo info;
};
#pragma pack(pop)
static_assert(sizeof(NodeInfo) == 0x40 && sizeof(NetworkInfo) == 0x480 && sizeof(NetworkConfig) == 0x20);

enum Type : u32 { kScan = 1, kRoom, kJoin, kLeave, kClose };
enum State : u32 { kNone, kInitialized, kAccessPoint, kAccessPointCreated, kStation, kStationConnected, kError };

constexpr Result kResultBadState = 203 | (32 << 9);
constexpr Result kResultConnectFailed = 203 | (64 << 9);

std::string IpText(u32 ip) {
    return fmt::format("{}.{}.{}.{}", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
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
    bool joining = false;    // station: Connect is waiting for the host's answer
    u16 disconnect_reason = 0;
    std::array<u8, kNodesMax> node_changes{}; // since the last GetNetworkInfoLatestUpdate: 1 joined, 2 left
    std::array<std::pair<std::chrono::steady_clock::time_point, NetworkInfo>, 16> found{}; // scan answers
    int found_count = 0;
    std::shared_ptr<kernel::Event> event;
    char user_name[0x21] = "Player";

    u32 Ip() const { return ldn_net::LanIp(); }

    void Start() {
        std::lock_guard lk(m);
        if (sock_ != INVALID_SOCKET)
            return;
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
        sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        BOOL yes = TRUE;
        setsockopt(sock_, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&yes), sizeof(yes));
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(kPort);
        // loopback mode: our own address (several games share the PC); LAN: any (broadcasts reach us)
        a.sin_addr.s_addr = ldn_net::Loopback() ? htonl(Ip()) : INADDR_ANY;
        if (!ldn_net::Loopback())
            setsockopt(sock_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
        if (bind(sock_, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0)
            LOG_ERROR("ldn", "LAN port {} on {} could not be opened ({}): rooms will not be found", kPort,
                      IpText(ntohl(a.sin_addr.s_addr)), WSAGetLastError());
        LOG_INFO("ldn", "LAN play on {} ({})", IpText(Ip()), ldn_net::Loopback() ? "loopback test mode" : "the PC's network");
        std::thread([this] { Receive(); }).detach();
    }

    void Send(u32 ip, const Msg& msg) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(kPort);
        a.sin_addr.s_addr = htonl(ip);
        sendto(sock_, reinterpret_cast<const char*>(&msg), sizeof(msg), 0, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    }
    // Everyone who could host: the LAN's broadcast address, or 127.0.0.1-16 in loopback mode.
    void SendAll(const Msg& msg) {
        if (ldn_net::Loopback()) {
            for (u32 i = 1; i <= 16; i++)
                if ((0x7F000000u | i) != Ip())
                    Send(0x7F000000u | i, msg);
            return;
        }
        Send(0xFFFFFFFFu, msg);
        if (const u32 bc = ldn_net::LanBroadcast())
            Send(bc, msg);
    }
    Msg Make(Type t) {
        Msg msg{};
        msg.magic = kMagic;
        msg.type = t;
        msg.from_ip = Ip();
        std::memcpy(msg.user_name, user_name, sizeof(user_name));
        msg.version = s16(config.local_communication_version);
        return msg;
    }
    void Signal() {
        if (event)
            kernel::K().SignalEvent(*event);
    }
    // Host: the room to every station (call with m held).
    void Broadcast() {
        Msg msg = Make(kRoom);
        msg.info = info;
        for (int i = 1; i < kNodesMax; i++)
            if (info.nodes[i].is_connected)
                Send(info.nodes[i].ipv4, msg);
    }

private:
    SOCKET sock_ = INVALID_SOCKET;

    void Receive() {
        std::vector<char> buf(sizeof(Msg) + 64);
        for (;;) {
            sockaddr_in from{};
            int fl = sizeof(from);
            const int n = recvfrom(sock_, buf.data(), int(buf.size()), 0, reinterpret_cast<sockaddr*>(&from), &fl);
            if (n < 0) {
                if (WSAGetLastError() == WSAECONNRESET) // (a port unreachable answer to an earlier send)
                    continue;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                continue;
            }
            if (n != int(sizeof(Msg)))
                continue;
            Msg msg;
            std::memcpy(&msg, buf.data(), sizeof(msg));
            if (msg.magic != kMagic || msg.from_ip == Ip())
                continue;
            OnMessage(msg);
        }
    }

    void OnMessage(const Msg& msg) {
        std::lock_guard lk(m);
        switch (msg.type) {
        case kScan:
            if (state == kAccessPointCreated) {
                Msg r = Make(kRoom);
                r.info = info;
                Send(msg.from_ip, r);
            }
            break;
        case kRoom:
            if (state == kStation || state == kStationConnected) {
                if ((state == kStationConnected || joining) && msg.from_ip == host_ip) {
                    for (int i = 0; i < kNodesMax; i++)
                        if (info.nodes[i].is_connected != msg.info.nodes[i].is_connected)
                            node_changes[i] = msg.info.nodes[i].is_connected ? 1 : 2;
                    info = msg.info;
                    Signal();
                } else { // a scan answer
                    const auto now = std::chrono::steady_clock::now();
                    int slot = -1;
                    for (int i = 0; i < found_count; i++)
                        if (found[i].second.nodes[0].ipv4 == msg.info.nodes[0].ipv4)
                            slot = i;
                    if (slot < 0 && found_count < int(found.size()))
                        slot = found_count++;
                    if (slot >= 0)
                        found[slot] = {now, msg.info};
                }
            }
            break;
        case kJoin:
            if (state == kAccessPointCreated) {
                int seat = -1;
                for (int i = 1; i < std::min<int>(kNodesMax, info.node_count_max); i++)
                    if (info.nodes[i].is_connected && info.nodes[i].ipv4 == msg.from_ip)
                        seat = i; // (a second JOIN: the same seat)
                for (int i = 1; seat < 0 && i < std::min<int>(kNodesMax, info.node_count_max); i++)
                    if (!info.nodes[i].is_connected)
                        seat = i;
                if (seat < 0) {
                    LOG_WARN("ldn", "{} asked to join a full room", IpText(msg.from_ip));
                    break;
                }
                NodeInfo& n = info.nodes[seat];
                if (!n.is_connected)
                    node_changes[seat] = 1;
                n = {};
                n.ipv4 = msg.from_ip;
                ldn_net::MacFor(msg.from_ip, n.mac);
                n.node_id = s8(seat);
                n.is_connected = 1;
                std::memcpy(n.user_name, msg.user_name, sizeof(n.user_name));
                n.user_name[0x20] = 0;
                n.local_communication_version = msg.version;
                info.node_count = 0;
                for (auto& x : info.nodes)
                    info.node_count += x.is_connected;
                LOG_INFO("ldn", "{} ({}) joined as node {}", IpText(msg.from_ip), n.user_name, seat);
                Broadcast();
                Signal();
            }
            break;
        case kLeave:
            if (state == kAccessPointCreated)
                for (int i = 1; i < kNodesMax; i++)
                    if (info.nodes[i].is_connected && info.nodes[i].ipv4 == msg.from_ip) {
                        info.nodes[i] = {};
                        node_changes[i] = 2;
                        info.node_count--;
                        LOG_INFO("ldn", "{} left (node {})", IpText(msg.from_ip), i);
                        Broadcast();
                        Signal();
                    }
            break;
        case kClose:
            if (state == kStationConnected && msg.from_ip == host_ip) {
                LOG_INFO("ldn", "the host closed the room");
                state = kStation;
                disconnect_reason = 3; // destroyed by the host
                info = {};
                Signal();
            }
            break;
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
                L.SendAll(L.Make(kScan));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(300)); // (answers come within a LAN round trip)
            std::lock_guard lk(L.m);
            const u64 want = r.ArgAt<u64>(8); // ScanFilter: network id first (after the channel)
            std::vector<u8> out;
            u32 count = 0;
            const size_t max = r.OutSize() / sizeof(NetworkInfo);
            for (int i = 0; i < L.found_count && count < max; i++) {
                const NetworkInfo& ni = L.found[i].second;
                (void)want;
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
            ni.random_authentication_id = (u64(rd()) << 32) | rd();
            L.node_changes.fill(0);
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
                L.Broadcast();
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
                L.host_ip = target.nodes[0].ipv4;
                L.info = {};
                L.joining = true;
                L.Send(L.host_ip, L.Make(kJoin));
            }
            for (int t = 0; t < 60; t++) { // up to 3 s for the host's answer
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                std::lock_guard lk(L.m);
                for (int i = 1; i < kNodesMax; i++)
                    if (L.info.nodes[i].is_connected && L.info.nodes[i].ipv4 == L.Ip()) {
                        L.state = kStationConnected;
                        L.joining = false;
                        L.disconnect_reason = 0;
                        LOG_INFO("ldn", "Connect: joined {} as node {}", IpText(L.host_ip), i);
                        L.Signal();
                        return;
                    }
                if (t % 20 == 19)
                    L.Send(L.host_ip, L.Make(kJoin));
            }
            {
                std::lock_guard lk(L.m);
                L.joining = false;
            }
            LOG_WARN("ldn", "Connect: no answer from {}", IpText(L.host_ip));
            r.SetError(kResultConnectFailed);
        };
        // (Connect's state check passes kStation only; the answer handler fills info while it waits)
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
        const Msg msg = L.Make(kClose);
        for (int i = 1; i < kNodesMax; i++)
            if (L.info.nodes[i].is_connected)
                L.Send(L.info.nodes[i].ipv4, msg);
        L.info = {};
        LOG_INFO("ldn", "room closed");
    }
    static void Leave(Lan& L) { // station: leave the room
        std::lock_guard lk(L.m);
        if (L.state != kStationConnected)
            return;
        L.Send(L.host_ip, L.Make(kLeave));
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
