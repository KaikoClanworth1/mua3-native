// The host's sockets under one set of names, for network code shared by the Windows and Android ports
// (online.cpp, services/online_services.cpp). Only what differs between Winsock and POSIX sockets is here.
#pragma once

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace hle::net {

#ifdef _WIN32
using Socket = SOCKET;
constexpr Socket kInvalid = INVALID_SOCKET;
inline void Start() {
    static const bool ok = [] {
        WSADATA w;
        return WSAStartup(MAKEWORD(2, 2), &w) == 0;
    }();
    (void)ok;
}
inline bool WouldBlock() { return WSAGetLastError() == WSAEWOULDBLOCK; }
inline int Poll(pollfd* fds, unsigned n, int timeout_ms) { return WSAPoll(fds, n, timeout_ms); }
inline void SetNonBlocking(Socket s, bool on) {
    u_long v = on ? 1 : 0;
    ioctlsocket(s, FIONBIO, &v);
}
#else
using Socket = int;
constexpr Socket kInvalid = -1;
inline void Start() {}
inline bool WouldBlock() { return errno == EAGAIN || errno == EWOULDBLOCK; }
inline int Poll(pollfd* fds, unsigned n, int timeout_ms) { return ::poll(fds, n, timeout_ms); }
inline void SetNonBlocking(Socket s, bool on) {
    const int f = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, on ? (f | O_NONBLOCK) : (f & ~O_NONBLOCK));
}
#endif

} // namespace hle::net
