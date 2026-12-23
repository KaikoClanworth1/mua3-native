#include "core/hle/tls.h"

#include <chrono>

#include "core/hle/net_platform.h"

#if MUA3_TLS
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>
#endif

namespace hle::tls {

#if MUA3_TLS

bool Available() { return true; }

struct Session::Impl {
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_x509_crt ca;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_entropy_context entropy;
    net::Socket sock = net::kInvalid;
    bool ready = false;

    Impl() {
        mbedtls_ssl_init(&ssl);
        mbedtls_ssl_config_init(&conf);
        mbedtls_x509_crt_init(&ca);
        mbedtls_ctr_drbg_init(&drbg);
        mbedtls_entropy_init(&entropy);
    }
    ~Impl() {
        mbedtls_ssl_free(&ssl);
        mbedtls_ssl_config_free(&conf);
        mbedtls_x509_crt_free(&ca);
        mbedtls_ctr_drbg_free(&drbg);
        mbedtls_entropy_free(&entropy);
    }

    static int Send(void* ctx, const unsigned char* buf, size_t len) {
        auto* self = static_cast<Impl*>(ctx);
        const int n = int(::send(self->sock, reinterpret_cast<const char*>(buf), int(len), 0));
        if (n < 0)
            return net::WouldBlock() ? MBEDTLS_ERR_SSL_WANT_WRITE : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
        return n;
    }
    static int Recv(void* ctx, unsigned char* buf, size_t len) {
        auto* self = static_cast<Impl*>(ctx);
        const int n = int(::recv(self->sock, reinterpret_cast<char*>(buf), int(len), 0));
        if (n < 0)
            return net::WouldBlock() ? MBEDTLS_ERR_SSL_WANT_READ : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
        return n;
    }
};

std::string ErrorText(int code) {
    char buf[160]{};
    mbedtls_strerror(code, buf, sizeof(buf));
    return fmt::format("{} (-{:#x})", buf, unsigned(-code));
}

Session::Session() : impl_(std::make_unique<Impl>()) {}
Session::~Session() = default;

bool Session::Handshake(u64 host_socket, const std::string& host, const std::string& ca_file, std::string& error) {
    Impl& d = *impl_;
    d.sock = net::Socket(host_socket);
    int rc = psa_crypto_init() == PSA_SUCCESS ? 0 : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    if (!rc)
        rc = mbedtls_ctr_drbg_seed(&d.drbg, mbedtls_entropy_func, &d.entropy, nullptr, 0);
    if (!rc)
        rc = mbedtls_x509_crt_parse_file(&d.ca, ca_file.c_str());
    if (rc) {
        error = "set-up or the CA file: " + ErrorText(rc);
        return false;
    }
    rc = mbedtls_ssl_config_defaults(&d.conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                     MBEDTLS_SSL_PRESET_DEFAULT);
    if (rc) {
        error = ErrorText(rc);
        return false;
    }
    mbedtls_ssl_conf_authmode(&d.conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&d.conf, &d.ca, nullptr);
    mbedtls_ssl_conf_rng(&d.conf, mbedtls_ctr_drbg_random, &d.drbg);
    mbedtls_ssl_conf_min_tls_version(&d.conf, MBEDTLS_SSL_VERSION_TLS1_2);
    if ((rc = mbedtls_ssl_setup(&d.ssl, &d.conf)) != 0 || (rc = mbedtls_ssl_set_hostname(&d.ssl, host.c_str())) != 0) {
        error = ErrorText(rc);
        return false;
    }
    mbedtls_ssl_set_bio(&d.ssl, &d, Impl::Send, Impl::Recv, nullptr);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while ((rc = mbedtls_ssl_handshake(&d.ssl)) != 0) {
        if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE) {
            error = "handshake: " + ErrorText(rc);
            if (const u32 flags = mbedtls_ssl_get_verify_result(&d.ssl))
                error += fmt::format(" (certificate check {:#x})", flags);
            return false;
        }
        if (std::chrono::steady_clock::now() > deadline) {
            error = "handshake timed out";
            return false;
        }
        pollfd p{};
        p.fd = d.sock;
        p.events = short(rc == MBEDTLS_ERR_SSL_WANT_READ ? POLLRDNORM : POLLWRNORM);
        net::Poll(&p, 1, 250);
    }
    d.ready = true;
    return true;
}

int Session::Read(void* data, size_t size) {
    if (!impl_->ready)
        return kFailed;
    for (;;) {
        const int n = mbedtls_ssl_read(&impl_->ssl, static_cast<unsigned char*>(data), size);
        if (n >= 0)
            return n;
        if (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE)
            return kWouldBlock;
        if (n == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET)
            continue; // (TLS 1.3 housekeeping: read again)
        if (n == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY)
            return 0;
        return kFailed;
    }
}

int Session::Write(const void* data, size_t size) {
    if (!impl_->ready)
        return kFailed;
    const int n = mbedtls_ssl_write(&impl_->ssl, static_cast<const unsigned char*>(data), size);
    if (n >= 0)
        return n;
    return n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE ? kWouldBlock : kFailed;
}

size_t Session::Pending() const { return impl_->ready ? mbedtls_ssl_get_bytes_avail(&impl_->ssl) : 0; }

#else // no TLS library in this build

bool Available() { return false; }
struct Session::Impl {};
Session::Session() = default;
Session::~Session() = default;
bool Session::Handshake(u64, const std::string&, const std::string&, std::string& error) {
    error = "this build has no TLS support";
    return false;
}
int Session::Read(void*, size_t) { return kFailed; }
int Session::Write(const void*, size_t) { return kFailed; }
size_t Session::Pending() const { return 0; }

#endif

} // namespace hle::tls
