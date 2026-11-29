#pragma once

// Server-side TLS on OpenSSL memory BIOs, plugged into connections as a
// net::StreamTransform:
//
//     auto tls = security::TlsContext::create({.certificateChain = "cert.pem",
//                                              .privateKey = "key.pem"});
//     httpOptions.tcp.transform = tls->factory();
//
// Defaults follow Mozilla's "intermediate" profile: TLS 1.2 minimum (1.3 preferred by
// OpenSSL), ECDHE + AEAD cipher suites only, server cipher preference, no TLS
// compression (CRIME), no renegotiation, ALPN "http/1.1". The private key must match
// the certificate, checked at startup. OpenSSL never touches the socket, so the
// same code works with any I/O backend and is testable without the network.

#include "hs/networking/stream_transform.hpp"

#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

struct ssl_ctx_st;  // OpenSSL's SSL_CTX, kept out of this header

namespace hs::security {

/// Thrown when the TLS configuration can't be loaded (message includes OpenSSL's reason).
class TlsError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct TlsOptions {
    std::filesystem::path certificateChain{};  // PEM: leaf first, then intermediates
    std::filesystem::path privateKey{};        // PEM, unencrypted
    bool requireTls13 = false;                 // false: TLS 1.2 and 1.3
    /// TLS 1.2 suites (TLS 1.3 suites are OpenSSL's defaults, all AEAD).
    std::string tls12Ciphers =
        "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256:"
        "ECDHE-ECDSA-AES256-GCM-SHA384:ECDHE-RSA-AES256-GCM-SHA384:"
        "ECDHE-ECDSA-CHACHA20-POLY1305:ECDHE-RSA-CHACHA20-POLY1305";
    std::vector<std::string> alpn = {"http/1.1"};
};

class TlsContext : public std::enable_shared_from_this<TlsContext> {
public:
    /// Throws TlsError if the certificate or key can't be loaded, don't match, or
    /// the cipher configuration is rejected.
    static std::shared_ptr<TlsContext> create(const TlsOptions& options);

    ~TlsContext();
    TlsContext(const TlsContext&) = delete;
    TlsContext& operator=(const TlsContext&) = delete;
    TlsContext(TlsContext&&) = delete;
    TlsContext& operator=(TlsContext&&) = delete;

    /// One server-side session (thread-safe to call; each session is then used by
    /// a single connection on its loop thread).
    [[nodiscard]] std::unique_ptr<net::StreamTransform> newSession() const;

    /// A factory for TcpServerOptions::transform; keeps this context alive.
    [[nodiscard]] net::TransformFactory factory() const;

private:
    struct Token {};  // makes the constructor usable by create() only

public:
    explicit TlsContext(Token /*unused*/) {}

private:
    friend int selectAlpn(void* ssl, const unsigned char** out, unsigned char* outLen,
                          const unsigned char* in, unsigned inLen, void* arg);
    ssl_ctx_st* ctx_ = nullptr;
    std::string alpnWire_;  // ALPN protocol list in wire format
};

}  // namespace hs::security
