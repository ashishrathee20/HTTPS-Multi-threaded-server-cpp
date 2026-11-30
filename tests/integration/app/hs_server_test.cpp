// hs_server end to end: ServerApp (exactly what main() runs) over real sockets.

#include <gtest/gtest.h>

#include "server_app.hpp"
#include "sync.hpp"
#include "temp_dir.hpp"
#include "test_client.hpp"
#include <algorithm>
#include <chrono>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#ifdef HS_HAS_TLS
#include "hs/security/tls.hpp"

#include "tls_test_support.hpp"
#endif

using namespace std::chrono_literals;

namespace hs::app {
namespace {

class HsServer : public ::testing::Test {
protected:
    void SetUp() override {
        root_.write("index.html", "<h1>home</h1>");
        root_.write("a.txt", "hello");
        root_.write(".env", "SECRET=1");
        root_.write("docs/guide.txt", "guide");
    }

    [[nodiscard]] ServerConfig baseConfig() const {
        ServerConfig c;
        c.listen = {"127.0.0.1", 0};
        c.ioThreads = 2;
        c.root = root_.path();
        return c;
    }

    void start(ServerConfig c) {
        app_ = std::make_unique<ServerApp>(std::move(c), [this](std::string_view line) {
            const std::scoped_lock lock(logMutex_);
            log_.emplace_back(line);
        });
        app_->start();
    }

    std::string get(const std::string& target, const std::string& extra = "") {
        test::TestClient c(app_->localEndpoint());
        c.sendAll("GET " + target + " HTTP/1.1\r\nHost: t\r\nConnection: close\r\n" + extra +
                  "\r\n");
        std::string all;
        for (std::string part; !(part = c.recvExactly(65536, 5s)).empty();) all += part;
        return all;
    }

    static int status(const std::string& response) {
        return response.size() > 12 ? std::stoi(response.substr(9, 3)) : 0;
    }
    static std::string body(const std::string& response) {
        const auto at = response.find("\r\n\r\n");
        return at == std::string::npos ? "" : response.substr(at + 4);
    }
    static bool hasHeader(const std::string& response, const std::string& line) {
        return response.find("\r\n" + line + "\r\n") != std::string::npos;
    }

    std::vector<std::string> logLines() {
        const std::scoped_lock lock(logMutex_);
        return log_;
    }

    // NOLINTBEGIN(cppcoreguidelines-non-private-member-variables-in-classes): gtest fixture
    test::TempDir root_;
    std::mutex logMutex_;
    std::vector<std::string> log_;
    std::unique_ptr<ServerApp> app_;  // last: destroyed (and stopped) first
    // NOLINTEND(cppcoreguidelines-non-private-member-variables-in-classes)
};

TEST_F(HsServer, ServesTheRootWithSecurityHeadersAndHealth) {
    start(baseConfig());
    const std::string index = get("/");
    EXPECT_EQ(status(index), 200);
    EXPECT_EQ(body(index), "<h1>home</h1>");
    EXPECT_TRUE(hasHeader(index, "X-Content-Type-Options: nosniff")) << index;
    EXPECT_NE(index.find("Content-Security-Policy: default-src 'self'"), std::string::npos);
    EXPECT_NE(index.find("X-Request-Id: "), std::string::npos);

    EXPECT_EQ(body(get("/a.txt")), "hello");
    EXPECT_EQ(body(get("/docs/guide.txt")), "guide");
    EXPECT_EQ(status(get("/.env")), 404) << "dotfiles are never served";
    EXPECT_EQ(status(get("/missing")), 404);

    const std::string health = get("/healthz");
    EXPECT_EQ(status(health), 200);
    EXPECT_EQ(body(health), "ok\n");
    EXPECT_TRUE(hasHeader(health, "Cache-Control: no-store"));

    EXPECT_EQ(status(get("/metrics")), 404) << "metrics are off unless enabled";
}

TEST_F(HsServer, AMountPrefixScopesTheFiles) {
    ServerConfig c = baseConfig();
    c.mount = "/files";
    start(std::move(c));
    EXPECT_EQ(body(get("/files/a.txt")), "hello");
    EXPECT_EQ(status(get("/a.txt")), 404);
    EXPECT_EQ(status(get("/healthz")), 200) << "the health check stays at its own path";
}

TEST_F(HsServer, MetricsWhenEnabled) {
    ServerConfig c = baseConfig();
    c.metrics = true;
    c.cache = true;
    start(std::move(c));
    (void)get("/a.txt");
    (void)get("/a.txt");
    const std::string m = body(get("/metrics"));
    EXPECT_NE(m.find("hs_http_requests_total{method=\"GET\",code=\"200\"} 2\n"), std::string::npos)
        << m;
    EXPECT_NE(m.find("hs_connections_accepted_total"), std::string::npos);
    EXPECT_NE(m.find("hs_file_cache_hits_total 1\n"), std::string::npos)
        << "the second read of a.txt came from the cache\n"
        << m;
}

TEST_F(HsServer, RateLimitAnswers429WithRetryAfter) {
    ServerConfig c = baseConfig();
    c.rateLimit = true;
    c.rateLimitBurst = 2;
    c.rateLimitPerSecond = 0.01;  // no refill during the test
    start(std::move(c));
    EXPECT_EQ(status(get("/a.txt")), 200);
    EXPECT_EQ(status(get("/a.txt")), 200);
    const std::string limited = get("/a.txt");
    EXPECT_EQ(status(limited), 429);
    EXPECT_NE(limited.find("Retry-After: "), std::string::npos) << limited;
}

TEST_F(HsServer, AccessLogLinesCarryTheRequestIdAndNeverTheQuery) {
    start(baseConfig());
    const std::string r = get("/a.txt?token=SECRET");
    const auto idAt = r.find("X-Request-Id: ");
    ASSERT_NE(idAt, std::string::npos);
    const std::string id = r.substr(idAt + 14, r.find("\r\n", idAt) - idAt - 14);

    ASSERT_TRUE(test::eventually([&] {
        return std::ranges::any_of(logLines(), [&](const std::string& line) {
            return line.find("request_id=" + id) != std::string::npos;
        });
    }));
    for (const auto& line : logLines()) {
        EXPECT_EQ(line.find("SECRET"), std::string::npos) << line;
    }
    EXPECT_NE(logLines().front().find("msg=listening"), std::string::npos) << logLines().front();
}

TEST_F(HsServer, InvalidConfigurationIsRefusedBeforeListening) {
    ServerConfig c = baseConfig();
    c.root = root_.path() / "nope";
    EXPECT_THROW(const ServerApp app(c), ConfigError);
}

TEST_F(HsServer, StopIsGracefulAndIdempotent) {
    start(baseConfig());
    const net::Endpoint at = app_->localEndpoint();
    app_->stop();
    app_->stop();
    // Once stopped, a new connection is refused or closed unanswered: never served.
    bool notServed = false;
    try {
        test::TestClient late(at);
        late.sendAll("GET / HTTP/1.1\r\nHost: t\r\n\r\n");
        notServed = late.waitForClose(2s);
    } catch (const std::exception&) {
        notServed = true;  // connection refused
    }
    EXPECT_TRUE(notServed);
}

#ifdef HS_HAS_TLS
TEST_F(HsServer, ServesHttpsWithHsts) {
    const test::TestPki pki;
    ServerConfig c = baseConfig();
    c.tls = TlsConfig{pki.serverCert(), pki.serverKey()};
    c.hstsMaxAge = std::chrono::seconds(31536000);
    start(std::move(c));

    test::TlsTestClient client(app_->localEndpoint(), pki.caCert());
    ASSERT_TRUE(client.handshake()) << client.lastError();
    client.sendAll("GET /a.txt HTTP/1.1\r\nHost: localhost\r\n\r\n");
    const std::string r = client.recvHttpResponse();
    EXPECT_EQ(status(r), 200) << r;
    EXPECT_EQ(body(r), "hello");
    EXPECT_TRUE(hasHeader(r, "Strict-Transport-Security: max-age=31536000")) << r;
}

TEST_F(HsServer, AKeyThatDoesNotMatchTheCertificateIsRefused) {
    const test::TestPki pki;
    ServerConfig c = baseConfig();
    c.tls = TlsConfig{pki.serverCert(), pki.otherKey()};
    EXPECT_THROW(const ServerApp app(c), security::TlsError);
}
#endif

}  // namespace
}  // namespace hs::app
