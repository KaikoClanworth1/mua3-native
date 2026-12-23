// The system services the game's online mode needs beside sockets (docs/online.md):
//   nsd       the environment's server names ("%" in a name becomes "lp1", as on a retail console)
//   sfdnsres  name lookup: the game's server names lead to our server (hle/online.h), every other name is refused
//   ssl       the game's TLS connection to the server: real TLS (hle/tls.h) with the server's certificate checked
//             against online_ca.pem, or, only for a server on this PC or a private network address, the bytes as
//             they are (hle/online.h UseTls).
#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>

#include "core/hle/net_platform.h"
#include "core/hle/online.h"
#include "core/hle/service.h"
#include "core/hle/services/bsd.h"
#include "core/hle/tls.h"

namespace hle {
namespace {

// ---------------------------------------------------------------- nsd
class NsdService final : public Service {
public:
    explicit NsdService(std::string n) : Service(std::move(n)) {
        auto resolve = [](Request& r, bool ex) {
            std::string name = r.ReadInString();
            name = name.c_str();
            for (size_t p; (p = name.find('%')) != std::string::npos;)
                name.replace(p, 1, "lp1");
            char out[0x100]{};
            std::memcpy(out, name.data(), std::min(name.size(), sizeof(out) - 1));
            r.WriteOut(out, sizeof(out));
            LOG_INFO("nsd", "Resolve -> {}", name);
            if (ex)
                r.Push<u32>(0); // the inner result
        };
        Reg(11, "GetEnvironmentIdentifier", [](Request& r) {
            char env[8] = "lp1";
            r.WriteOut(env, sizeof(env));
        });
        Reg(20, "Resolve", [resolve](Request& r) { resolve(r, false); });
        Reg(21, "ResolveEx", [resolve](Request& r) { resolve(r, true); });
    }
};

// ---------------------------------------------------------------- sfdnsres
// The serialized addrinfo list the system returns: per entry big-endian u32 magic, flags, family, socktype,
// protocol, address length, then the address (AddrInfoList below) and the canonical name (one NUL when none); a
// zero u32 ends the list.
void PutBe32(std::vector<u8>& b, u32 v) {
    for (int s = 24; s >= 0; s -= 8)
        b.push_back(u8(v >> s));
}
void PutBe16(std::vector<u8>& b, u16 v) { b.push_back(u8(v >> 8)), b.push_back(u8(v)); }

std::vector<u8> AddrInfoList(u32 ip, u16 port) {
    std::vector<u8> b;
    for (const auto& [type, proto] : {std::pair<u32, u32>{1, 6}, {2, 17}}) {
        PutBe32(b, 0xBEEFCAFE);
        PutBe32(b, 0);  // flags
        PutBe32(b, 2);  // AF_INET
        PutBe32(b, type);
        PutBe32(b, proto);
        PutBe32(b, 16); // address length
        // sockaddr_in (length, family, port, address, 8 zero bytes): port and address low byte first here, because
        // the system's library swaps every field once more on the way out, the already-swapped ones too
        b.push_back(16);
        b.push_back(2);
        b.push_back(u8(port)), b.push_back(u8(port >> 8));
        for (int s = 0; s <= 24; s += 8)
            b.push_back(u8(ip >> s));
        b.insert(b.end(), 8, 0);
        b.push_back(0); // no canonical name
    }
    PutBe32(b, 0);
    return b;
}

// hostent: name, aliases (count + strings), address type, length, addresses (count + values). The counts and
// types are big endian, but each address is stored low byte first: the system's library swaps it once more than
// it should, and the game's side undoes that. (Big endian here sent 127.0.0.1 out as 1.0.0.127.)
std::vector<u8> HostEnt(const std::string& name, u32 ip) {
    std::vector<u8> b(name.begin(), name.end());
    b.push_back(0);
    PutBe32(b, 0); // no aliases
    PutBe16(b, 2); // AF_INET
    PutBe16(b, 4);
    PutBe32(b, 1);
    for (int s = 0; s <= 24; s += 8)
        b.push_back(u8(ip >> s));
    return b;
}

constexpr u32 kNetDbHostNotFound = 1, kGaiNoName = 8;

class SfdnsresService final : public Service {
public:
    SfdnsresService() : Service("sfdnsres") {
        // out: netdb error, errno, size (2) / size, netdb error, errno (10)
        auto host = [](Request& r, bool options) {
            const std::string name = r.ReadInString().c_str();
            const u32 ip = online::Resolve(name);
            LOG_INFO("sfdnsres", "GetHostByName {}: {}", name, ip ? "our server" : "refused");
            std::vector<u8> data = ip ? HostEnt(name, ip) : std::vector<u8>{};
            if (ip)
                r.WriteOut(data);
            const u32 size = u32(data.size()), err = ip ? 0 : kNetDbHostNotFound;
            if (options)
                r.Push<u32>(size), r.Push<u32>(err), r.Push<u32>(0);
            else
                r.Push<u32>(err), r.Push<u32>(0), r.Push<u32>(size);
        };
        // out: errno, gai error, size (6) / size, gai error, netdb error, errno (12)
        auto info = [](Request& r, bool options) {
            const std::string name = r.ReadInString(0).c_str();
            const std::string service = r.a.size() > 1 || r.x.size() > 1 ? std::string(r.ReadInString(1).c_str()) : "";
            const u32 ip = online::Resolve(name);
            LOG_INFO("sfdnsres", "GetAddrInfo {} ({}): {}", name, service, ip ? "our server" : "refused");
            std::vector<u8> data;
            if (ip) {
                data = AddrInfoList(ip, u16(std::atoi(service.c_str())));
                r.WriteOut(data);
            }
            const u32 size = u32(data.size()), gai = ip ? 0 : kGaiNoName;
            if (options)
                r.Push<u32>(size), r.Push<u32>(gai), r.Push<u32>(ip ? 0 : kNetDbHostNotFound), r.Push<u32>(0);
            else
                r.Push<u32>(0), r.Push<u32>(gai), r.Push<u32>(size);
        };
        Reg(2, "GetHostByNameRequest", [host](Request& r) { host(r, false); });
        Reg(6, "GetAddrInfoRequest", [info](Request& r) { info(r, false); });
        Ok(8, "GetCancelHandleRequest");
        Ok(9, "CancelRequest");
        Reg(10, "GetHostByNameRequestWithOptions", [host](Request& r) { host(r, true); });
        Reg(12, "GetAddrInfoRequestWithOptions", [info](Request& r) { info(r, true); });
    }
};

// ---------------------------------------------------------------- ssl
constexpr Result kSslWouldBlock = 0x1987B;  // ssl 204
constexpr Result kSslNoSocket = 0xD67B;     // ssl 107 (not connected)
constexpr Result kSslClosed = 0x1A67B;      // ssl 211 (connection closed)
constexpr Result kSslHandshake = 0x1967B;   // ssl 203 (the handshake failed)

class SslConnection final : public Service {
public:
    SslConnection() : Service("ssl:ISslConnection") {
        Reg(0, "SetSocketDescriptor", [this](Request& r) {
            fd_ = r.ArgAt<s32>(0);
            u64 s = 0;
            sock_ = BsdHostSocket(fd_, s) ? net::Socket(s) : net::kInvalid;
            LOG_INFO("ssl", "Connection on socket {}{}", fd_, sock_ == net::kInvalid ? " (unknown)" : "");
            r.Push<s32>(-1); // the game keeps its own descriptor
        });
        Reg(1, "SetHostName", [this](Request& r) {
            host_ = r.ReadInString().c_str();
            LOG_INFO("ssl", "Host name {}", host_);
        });
        Reg(2, "SetVerifyOption", [this](Request& r) {
            verify_ = r.ArgAt<u32>(0);
            LOG_INFO("ssl", "Verify option {:#x}", verify_);
        });
        Reg(3, "SetIoMode", [this](Request& r) {
            io_mode_ = r.ArgAt<u32>(0);
            LOG_INFO("ssl", "Io mode {} ({})", io_mode_, io_mode_ == 2 ? "non-blocking" : "blocking");
        });
        Reg(4, "GetSocketDescriptor", [this](Request& r) { r.Push<s32>(fd_); });
        Reg(5, "GetHostName", [this](Request& r) {
            r.WriteOut(host_.data(), host_.size());
            r.Push<u32>(u32(host_.size()));
        });
        Reg(6, "GetVerifyOption", [this](Request& r) { r.Push<u32>(verify_); });
        Reg(7, "GetIoMode", [this](Request& r) { r.Push<u32>(io_mode_); });
        Reg(8, "DoHandshake", [this](Request& r) { Handshake(r); });
        Reg(9, "DoHandshakeGetServerCert", [this](Request& r) {
            Handshake(r);
            r.Push<u32>(0), r.Push<u32>(0);
        });
        Reg(10, "Read", [this](Request& r) { Read(r, false); });
        Reg(11, "Write", [this](Request& r) {
            const std::vector<u8> data = r.ReadIn();
            if (sock_ == net::kInvalid) {
                r.SetError(kSslNoSocket);
                return;
            }
            int n;
            if (tls_) {
                n = tls_->Write(data.data(), data.size());
                if (n < 0) {
                    r.SetError(n == tls::Session::kWouldBlock ? kSslWouldBlock : kSslClosed);
                    return;
                }
            } else {
                n = int(::send(sock_, reinterpret_cast<const char*>(data.data()), int(data.size()), 0));
                if (n < 0) {
                    r.SetError(net::WouldBlock() ? kSslWouldBlock : kSslClosed);
                    return;
                }
            }
            if (trace_ < 40)
                LOG_INFO("ssl", "Write {} of {} bytes", n, data.size()), trace_++;
            r.Push<u32>(u32(n));
        });
        Reg(12, "Pending", [this](Request& r) { r.Push<s32>(Available() > 0 ? 1 : 0); });
        Reg(13, "Peek", [this](Request& r) { Read(r, true); });
        Reg(14, "Poll", [this](Request& r) {
            const u32 want = r.ArgAt<u32>(0), timeout = r.ArgAt<u32>(4);
            pollfd p{};
            p.fd = sock_;
            p.events = short((want & 1 ? POLLRDNORM : 0) | (want & 2 ? POLLWRNORM : 0));
            u32 got = 0;
            if (tls_ && (want & 1) && tls_->Pending() > 0)
                got = 1;
            else if (sock_ != net::kInvalid && net::Poll(&p, 1, int(timeout)) > 0)
                got = (p.revents & (POLLRDNORM | POLLHUP | POLLERR) ? 1u : 0u) | (p.revents & POLLWRNORM ? 2u : 0u);
            r.Push<u32>(got & (want | 4));
        });
        Ok(15, "GetVerifyCertError");
        Reg(16, "GetNeededServerCertBufferSize", [](Request& r) { r.Push<u32>(0); });
        Ok(17, "SetSessionCacheMode");
        Reg(18, "GetSessionCacheMode", [](Request& r) { r.Push<u32>(0); });
        Ok(19, "FlushSessionCache");
        Ok(20, "SetRenegotiationMode");
        Reg(21, "GetRenegotiationMode", [](Request& r) { r.Push<u32>(0); });
        Ok(22, "SetOption");
        Reg(23, "GetOption", [](Request& r) { r.Push<u8>(0); });
    }

private:
    void Handshake(Request& r) {
        if (sock_ == net::kInvalid) {
            r.SetError(kSslNoSocket);
            return;
        }
        if (!online::UseTls()) {
            LOG_INFO("ssl", "Connection for {}: not encrypted (local server)", host_);
            return;
        }
        // the certificate must be for the server the player set, not for the name the game asked for
        std::string error;
        tls_ = std::make_unique<tls::Session>();
        if (!tls_->Handshake(u64(sock_), online::ServerHost(), online::CaFile(), error)) {
            LOG_WARN("ssl", "The encrypted connection to the online server failed: {}", error);
            tls_.reset();
            sock_ = net::kInvalid;
            r.SetError(kSslHandshake);
            return;
        }
        LOG_INFO("ssl", "Encrypted connection for {} is up", host_);
    }
    int Available() const {
        if (tls_ && tls_->Pending() > 0)
            return 1;
        if (sock_ == net::kInvalid)
            return 0;
        pollfd p{};
        p.fd = sock_;
        p.events = POLLRDNORM;
        return net::Poll(&p, 1, 0) > 0 ? 1 : 0;
    }
    void Read(Request& r, bool peek) {
        if (sock_ == net::kInvalid) {
            r.SetError(kSslNoSocket);
            return;
        }
        // non-blocking mode is the connection's own setting, whatever the socket's is: nothing to read is
        // "would block" at once (the game's reader holds its lock while it asks)
        if (io_mode_ == 2 && Available() <= 0) {
            r.SetError(kSslWouldBlock);
            return;
        }
        std::vector<char> buf(std::min<size_t>(r.OutSize(), 0x10000));
        int n;
        if (tls_) {
            if (peek) { // (not used by the game's library; a peek cannot be undone in the TLS layer)
                r.SetError(kSslWouldBlock);
                return;
            }
            n = tls_->Read(buf.data(), buf.size());
            if (n < 0) {
                r.SetError(n == tls::Session::kWouldBlock ? kSslWouldBlock : kSslClosed);
                return;
            }
        } else {
            n = int(::recv(sock_, buf.data(), int(buf.size()), peek ? MSG_PEEK : 0));
            if (n < 0) {
                r.SetError(net::WouldBlock() ? kSslWouldBlock : kSslClosed);
                return;
            }
        }
        if (trace_ < 40)
            LOG_INFO("ssl", "Read {} bytes (room for {})", n, buf.size()), trace_++;
        if (n == 0 && !buf.empty()) {
            r.SetError(kSslClosed);
            return;
        }
        r.WriteOut(buf.data(), size_t(n));
        r.Push<u32>(u32(n));
    }

    s32 fd_ = -1;
    net::Socket sock_ = net::kInvalid;
    std::string host_;
    u32 verify_ = 3, io_mode_ = 1;
    std::unique_ptr<tls::Session> tls_;
    int trace_ = 0; // the first reads and writes are logged (sizes only)
};

class SslContext final : public Service {
public:
    SslContext() : Service("ssl:ISslContext") {
        Ok(0, "SetOption");
        Reg(1, "GetOption", [](Request& r) { r.Push<u32>(0); });
        Reg(2, "CreateConnection", [this](Request& r) {
            count_++;
            r.PushInterface(Make<SslConnection>());
        });
        Reg(3, "GetConnectionCount", [this](Request& r) { r.Push<u32>(count_); });
        auto pki = [this](Request& r) {
            LOG_INFO("ssl", "Certificate import (cmd {}): {} bytes", r.cmd, r.ReadIn().size());
            r.Push<u64>(++next_id_);
        };
        Reg(4, "ImportServerPki", pki);
        Reg(5, "ImportClientPki", pki);
        Ok(6, "RemoveServerPki");
        Ok(7, "RemoveClientPki");
        Reg(8, "RegisterInternalPki", [this](Request& r) { r.Push<u64>(++next_id_); });
        Ok(9, "AddPolicyOid");
        Reg(10, "ImportCrl", [this](Request& r) { r.Push<u64>(++next_id_); });
    }

private:
    u32 count_ = 0;
    u64 next_id_ = 0;
};

class SslService final : public Service {
public:
    SslService() : Service("ssl") {
        Reg(0, "CreateContext", [](Request& r) { r.PushInterface(Make<SslContext>()); });
        Ok(5, "SetInterfaceVersion");
    }
};

} // namespace

void RegisterOnline(ServiceManager& sm) {
    for (const char* n : {"nsd:u", "nsd:a"})
        sm.RegisterService(n, [n] { return Make<NsdService>(n); });
    sm.RegisterService("sfdnsres", [] { return Make<SfdnsresService>(); });
    sm.RegisterService("ssl", [] { return Make<SslService>(); });
}

} // namespace hle
