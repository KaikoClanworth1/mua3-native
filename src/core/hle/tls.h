// TLS for the game's connection to the online server (services/online_services.cpp), with Mbed TLS
// (external/mbedtls, Apache-2.0; built in when the folder is there: MUA3_TLS).
// The server's certificate must chain to the certificate in the CA file and match the server's name: there is no
// "accept anything" mode.
#pragma once
#include <memory>
#include <string>

#include "common/common.h"

namespace hle::tls {

// Built with TLS support.
bool Available();

class Session {
public:
    Session();
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // The handshake on a connected host socket (blocking or not; waits up to 15 s). `host` is the name the
    // certificate must be for; `ca_file` a PEM file with the trusted certificate(s). False: `error` says why.
    bool Handshake(u64 host_socket, const std::string& host, const std::string& ca_file, std::string& error);
    // Bytes read / written; 0: the peer closed; kWouldBlock; kFailed.
    static constexpr int kWouldBlock = -1, kFailed = -2;
    int Read(void* data, size_t size);
    int Write(const void* data, size_t size);
    // Decrypted bytes waiting to be read without touching the socket.
    size_t Pending() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace hle::tls
