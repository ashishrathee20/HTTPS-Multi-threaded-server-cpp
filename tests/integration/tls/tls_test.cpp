// HTTPS end to end: HttpServer + TlsContext against a verifying OpenSSL client.

#include "hs/security/tls.hpp"

#include "hs/http/server.hpp"

#include <gtest/gtest.h>
#include <openssl/ssl.h>

#include "tls_test_support.hpp"
#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace hs {
namespace {

using security::TlsContext;
using security::TlsError;
using test::TestPki;
using test::TlsClientOptions;
using test::TlsTestClient;

// ---- configuration --------------------------------------------------------------------

TEST(TlsContext, LoadsAMatchingCertificateAndKey) {
    const TestPki pki;
    EXPECT_NO_THROW((void)TlsContext::create(
        {.certificateChain = pki.serverCert(), .privateKey = pki.serverKey()}));
}

TEST(TlsContext, RefusesBadConfigurationAtStartup) {
    const TestPki pki;
    try {
        (void)TlsContext::create(
            {.certificateChain = pki.serverCert(), .privateKey = pki.otherKey()});
        ADD_FAILURE() << "mismatched key accepted";
    } catch (const TlsError& e) {
        // OpenSSL 3 reports "key values mismatch" while loading the key; our own
        // check reports "does not match". Either way startup fails with a clear reason.
        EXPECT_NE(std::string(e.what()).find("match"), std::string::npos) << e.what();
    }
    EXPECT_THROW((void)TlsContext::create(
                     {.certificateChain = pki.garbage(), .privateKey = pki.serverKey()}),
                 TlsError);
    EXPECT_THROW((void)TlsContext::create(
                     {.certificateChain = "/missing/cert.pem", .privateKey = pki.serverKey()}),
                 TlsError);
    EXPECT_THROW((void)TlsContext::create({.certificateChain = pki.serverCert(),
                                           .privateKey = pki.serverKey(),
                                           .tls12Ciphers = "NOT-A-CIPHER"}),
                 TlsError);
}

// ---- server fixture -------------------------------------------------------------------

class Https : public ::testing::Test {
protected:
    void start(bool requireTls13 = false, std::chrono::milliseconds handshakeTimeout = 5s,
               std::size_t workers = 0) {
        tls_ = TlsContext::create({.certificateChain = pki_.serverCert(),
                                   .privateKey = pki_.serverKey(),
                                   .requireTls13 = requireTls13});
        http::HttpServerOptions o;
        o.tcp.bind = {"127.0.0.1", 0};
        o.tcp.ioThreads = 2;
        o.tcp.transform = tls_->factory();
        o.tcp.connection.handshakeTimeout = handshakeTimeout;
        o.workerThreads = workers;
        server_ =
            std::make_unique<http::HttpServer>(o, [](http::Request& req, http::Response& res) {
                if (req.path == "/big") {
                    res.setBody(std::string(std::size_t{6} * 1024 * 1024, 'x'));
                } else {
                    res.setBody("secure " + req.path + (req.body.empty() ? "" : ":" + req.body));
                }
            });
        server_->start();
    }
    void TearDown() override {
        if (server_) server_->stop();
    }

    [[nodiscard]] TlsTestClient client(const TlsClientOptions& o = {}) const {
        return {server_->localEndpoint(), pki_.caCert(), o};
    }

    static std::string bodyOf(const std::string& response) {
        const auto at = response.find("\r\n\r\n");
        return at == std::string::npos ? std::string() : response.substr(at + 4);
    }

    // NOLINTBEGIN(cppcoreguidelines-non-private-member-variables-in-classes): gtest fixture
    TestPki pki_;
    std::shared_ptr<TlsContext> tls_;
    std::unique_ptr<http::HttpServer> server_;
    // NOLINTEND(cppcoreguidelines-non-private-member-variables-in-classes)
};

// ---- handshake and verification -------------------------------------------------------

TEST_F(Https, ServesAVerifiedTls13RequestWithAlpn) {
    start();
    TlsTestClient c = client();
    ASSERT_TRUE(c.handshake()) << c.lastError();
    EXPECT_EQ(c.version(), "TLSv1.3");
    EXPECT_EQ(c.alpn(), "http/1.1");
    c.sendAll("GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n");
    const std::string response = c.recvHttpResponse();
    EXPECT_TRUE(response.starts_with("HTTP/1.1 200 OK\r\n")) << response;
    EXPECT_EQ(bodyOf(response), "secure /hello");
}

TEST_F(Https, Tls12StillWorksButNothingOlder) {
    start();
    TlsTestClient tls12 = client({.maxVersion = TLS1_2_VERSION});
    ASSERT_TRUE(tls12.handshake()) << tls12.lastError();
    EXPECT_EQ(tls12.version(), "TLSv1.2");

    // A client willing to go down to TLS 1.0 (security level 0 so the *client* allows
    // it): the server must refuse.
    TlsTestClient old =
        client({.minVersion = TLS1_VERSION, .maxVersion = TLS1_1_VERSION, .securityLevel = 0});
    EXPECT_FALSE(old.handshake());
    EXPECT_NE(old.lastError().find("protocol version"), std::string::npos) << old.lastError();
}

TEST_F(Https, RequireTls13RefusesTls12) {
    start(/*requireTls13=*/true);
    TlsTestClient tls12 = client({.maxVersion = TLS1_2_VERSION});
    EXPECT_FALSE(tls12.handshake());
    TlsTestClient tls13 = client();
    EXPECT_TRUE(tls13.handshake()) << tls13.lastError();
}

// Negative controls: prove the client really verifies, so the passing tests mean
// something.
TEST_F(Https, ClientRejectsAWrongHostnameOrAnUntrustedCertificate) {
    start();
    TlsTestClient wrongName = client({.serverName = "evil.example"});
    EXPECT_FALSE(wrongName.handshake());
    EXPECT_NE(wrongName.lastError().find("verify"), std::string::npos) << wrongName.lastError();

    TlsTestClient untrusted = client({.trustCa = false});
    EXPECT_FALSE(untrusted.handshake());
}

// ---- data path ----------------------------------------------------------------------

TEST_F(Https, KeepAlivePipeliningAndLargeBodies) {
    start();
    TlsTestClient c = client();
    ASSERT_TRUE(c.handshake()) << c.lastError();
    c.sendAll(
        "GET /a HTTP/1.1\r\nHost: l\r\n\r\n"
        "POST /b HTTP/1.1\r\nHost: l\r\nContent-Length: 4\r\n\r\ndata"
        "GET /big HTTP/1.1\r\nHost: l\r\n\r\n"
        "GET /c HTTP/1.1\r\nHost: l\r\n\r\n");
    EXPECT_EQ(bodyOf(c.recvHttpResponse()), "secure /a");
    EXPECT_EQ(bodyOf(c.recvHttpResponse()), "secure /b:data");
    const std::string big = bodyOf(c.recvHttpResponse(20s));
    EXPECT_EQ(big.size(), std::size_t{6} * 1024 * 1024);
    EXPECT_EQ(big.find_first_not_of('x'), std::string::npos);
    EXPECT_EQ(bodyOf(c.recvHttpResponse()), "secure /c");
}

TEST_F(Https, WorksWithTheWorkerPool) {
    start(false, 5s, /*workers=*/2);
    TlsTestClient c = client();
    ASSERT_TRUE(c.handshake()) << c.lastError();
    for (int i = 0; i < 5; ++i) {
        c.sendAll("GET /w" + std::to_string(i) + " HTTP/1.1\r\nHost: l\r\n\r\n");
        EXPECT_EQ(bodyOf(c.recvHttpResponse()), "secure /w" + std::to_string(i));
    }
}

TEST_F(Https, ConnectionCloseSendsCloseNotify) {
    start();
    TlsTestClient c = client();
    ASSERT_TRUE(c.handshake()) << c.lastError();
    c.sendAll("GET /bye HTTP/1.1\r\nHost: l\r\nConnection: close\r\n\r\n");
    EXPECT_EQ(bodyOf(c.recvHttpResponse()), "secure /bye");
    // close_notify lets the client tell a complete response from a truncated one.
    EXPECT_EQ(c.waitForClose(), TlsTestClient::Close::CloseNotify);
}

TEST_F(Https, ManyConcurrentClients) {
    start(false, 5s, 2);
    std::atomic<int> ok{0};
    std::vector<std::thread> threads;
    threads.reserve(16);
    for (int t = 0; t < 16; ++t) {
        threads.emplace_back([&, t] {
            TlsTestClient c = client();
            if (!c.handshake()) return;
            for (int i = 0; i < 5; ++i) {
                const std::string path = "/t" + std::to_string(t) + "_" + std::to_string(i);
                c.sendAll("GET " + path + " HTTP/1.1\r\nHost: l\r\n\r\n");
                if (bodyOf(c.recvHttpResponse()) == "secure " + path) ++ok;
            }
        });
    }
    for (auto& th : threads) th.join();
    EXPECT_EQ(ok.load(), 16 * 5);
}

// ---- hostile and broken clients ------------------------------------------------------------

TEST_F(Https, PlaintextHttpToTheTlsPortGetsNoHttpResponse) {
    start();
    test::TestClient raw(server_->localEndpoint());
    raw.sendAll("GET / HTTP/1.1\r\nHost: l\r\n\r\n");
    const std::string reply = raw.recvExactly(4096, 2s);
    EXPECT_EQ(reply.find("HTTP/1.1"), std::string::npos) << "plaintext must never be answered";
    EXPECT_TRUE(raw.waitForClose(2s));
}

TEST_F(Https, SilentClientIsDroppedAfterTheHandshakeTimeout) {
    start(false, 300ms);
    test::TestClient raw(server_->localEndpoint());
    const auto begin = std::chrono::steady_clock::now();
    EXPECT_TRUE(raw.waitForClose(3s));
    EXPECT_LT(std::chrono::steady_clock::now() - begin, 2s);
}

TEST_F(Https, TricklingHandshakeBytesDoesNotExtendTheDeadline) {
    start(false, 400ms);
    test::TestClient raw(server_->localEndpoint());
    // The start of a TLS record header, one byte every 100 ms: activity, but never
    // a complete handshake. (Idle timeouts alone wouldn't catch this.)
    const std::string header("\x16\x03\x01\x02\x00", 5);
    bool closed = false;
    const auto begin = std::chrono::steady_clock::now();
    for (const char b : header) {
        try {
            raw.sendAll(std::string(1, b));
        } catch (const std::exception&) {
            closed = true;
            break;
        }
        std::this_thread::sleep_for(100ms);
    }
    EXPECT_TRUE(closed || raw.waitForClose(2s));
    EXPECT_LT(std::chrono::steady_clock::now() - begin, 2s);
}

TEST_F(Https, GarbageAfterTheHandshakeClosesTheConnection) {
    start();
    TlsTestClient c = client();
    ASSERT_TRUE(c.handshake()) << c.lastError();
    c.tcp().sendAll(std::string(64, 'Z'));  // not a valid TLS record
    EXPECT_NE(c.waitForClose(), TlsTestClient::Close::Timeout);
    // The server keeps serving everyone else.
    TlsTestClient fresh = client();
    ASSERT_TRUE(fresh.handshake()) << fresh.lastError();
    fresh.sendAll("GET /still-up HTTP/1.1\r\nHost: l\r\n\r\n");
    EXPECT_EQ(bodyOf(fresh.recvHttpResponse()), "secure /still-up");
}

}  // namespace
}  // namespace hs
