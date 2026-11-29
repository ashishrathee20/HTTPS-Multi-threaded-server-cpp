#pragma once

// TLS test helpers (only built with HS_HAS_TLS):
//   - TestPki: a throwaway CA and server certificate generated at runtime, so no
//     private key ever lives in the repository.
//   - TlsTestClient: a verifying TLS client (chain + hostname) on OpenSSL memory BIOs
//     over TestClient, so it runs unchanged on Linux and Windows.

#include "hs/networking/endpoint.hpp"

#include "temp_dir.hpp"
#include "test_client.hpp"
#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

struct ssl_st;
struct ssl_ctx_st;
struct bio_st;

namespace hs::test {

class TestPki {
public:
    TestPki();  // writes everything into its own TempDir

    [[nodiscard]] std::filesystem::path caCert() const { return dir_.path() / "ca.pem"; }
    [[nodiscard]] std::filesystem::path serverCert() const { return dir_.path() / "server.pem"; }
    [[nodiscard]] std::filesystem::path serverKey() const { return dir_.path() / "server.key"; }
    /// A valid key that doesn't belong to serverCert().
    [[nodiscard]] std::filesystem::path otherKey() const { return dir_.path() / "other.key"; }
    /// Not a PEM file at all.
    [[nodiscard]] std::filesystem::path garbage() const { return dir_.path() / "garbage.pem"; }

private:
    TempDir dir_;
};

struct TlsClientOptions {
    std::string serverName = "localhost";  // SNI and the name the certificate must match
    int minVersion = 0;                    // e.g. TLS1_VERSION; 0 = library default
    int maxVersion = 0;
    int securityLevel = -1;  // -1 = library default
    std::vector<std::string> alpn = {"http/1.1"};
    bool trustCa = true;  // false: empty trust store (must fail)
};

class TlsTestClient {
public:
    enum class Close { CloseNotify, TcpOnly, Timeout };

    TlsTestClient(const net::Endpoint& server, const std::filesystem::path& caFile,
                  const TlsClientOptions& options = {});
    ~TlsTestClient();
    TlsTestClient(const TlsTestClient&) = delete;
    TlsTestClient& operator=(const TlsTestClient&) = delete;
    TlsTestClient(TlsTestClient&&) = delete;
    TlsTestClient& operator=(TlsTestClient&&) = delete;

    /// Runs the handshake; false on failure (see lastError()).
    bool handshake(std::chrono::milliseconds timeout = std::chrono::seconds(5));
    void sendAll(std::string_view plaintext);
    [[nodiscard]] std::string recvExactly(
        std::size_t n, std::chrono::milliseconds timeout = std::chrono::seconds(10));
    /// Reads a full HTTP response head plus Content-Length body.
    [[nodiscard]] std::string recvHttpResponse(
        std::chrono::milliseconds timeout = std::chrono::seconds(10));
    /// Reads until the server closes; reports whether it sent close_notify first.
    [[nodiscard]] Close waitForClose(std::chrono::milliseconds timeout = std::chrono::seconds(5));

    [[nodiscard]] std::string alpn() const;
    [[nodiscard]] std::string version() const;
    [[nodiscard]] const std::string& lastError() const noexcept { return lastError_; }
    [[nodiscard]] TestClient& tcp() noexcept { return tcp_; }

private:
    void pumpOut();
    // Feeds network bytes into OpenSSL. False on timeout or close (closed_ says which).
    bool pumpIn(std::chrono::milliseconds timeout);

    TestClient tcp_;
    ssl_ctx_st* ctx_ = nullptr;
    ssl_st* ssl_ = nullptr;
    bio_st* in_ = nullptr;   // owned by ssl_
    bio_st* out_ = nullptr;  // owned by ssl_
    bool closed_ = false;
    std::string lastError_;
};

}  // namespace hs::test
