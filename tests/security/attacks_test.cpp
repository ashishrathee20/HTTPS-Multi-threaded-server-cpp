// Abuse scenarios over real sockets: what one hostile client can and can't do.
// (Request smuggling, slowloris, header/body floods and traversal are covered next to
// the code that stops them: parser_test, http_server_test, static_files_test.)

#include "hs/http/server.hpp"
#include "hs/middleware/middleware.hpp"
#include "hs/networking/tcp_server.hpp"
#include "hs/routing/router.hpp"
#include "hs/security/rate_limiter.hpp"

#include <gtest/gtest.h>

#include "test_client.hpp"
#include <chrono>
#include <memory>
#include <string>
#include <vector>

using namespace std::chrono_literals;

namespace hs {
namespace {

using test::eventually;
using test::TestClient;

net::ConnectionHandler echo() {
    net::ConnectionHandler h;
    h.onData = [](const net::ConnectionPtr& c, std::string& in) {
        c->send(in);
        in.clear();
    };
    return h;
}

TEST(ClientAddress, MappedIpv4IsReducedToPlainIpv4) {
    EXPECT_EQ(net::clientAddress({"::ffff:10.1.2.3", 1}), "10.1.2.3");
    EXPECT_EQ(net::clientAddress({"10.1.2.3", 1}), "10.1.2.3");
    EXPECT_EQ(net::clientAddress({"::1", 1}), "::1");
    EXPECT_EQ(net::clientAddress({"::ffff:abcd", 1}), "::ffff:abcd") << "not a mapped IPv4";
}

TEST(ConnectionFlood, OneAddressCannotTakeEverySlot) {
    net::TcpServerOptions o;
    o.bind = {"127.0.0.1", 0};
    o.maxConnectionsPerIp = 4;
    net::TcpServer server(o, echo());
    server.start();

    std::vector<std::unique_ptr<TestClient>> held;
    for (int i = 0; i < 4; ++i) {
        held.push_back(std::make_unique<TestClient>(server.localEndpoint()));
        held.back()->sendAll("ping");
        ASSERT_EQ(held.back()->recvExactly(4), "ping") << "connection " << i;
    }
    TestClient fifth(server.localEndpoint());
    EXPECT_TRUE(fifth.waitForClose(2s)) << "over the per-address cap: closed at once";
    EXPECT_GE(server.stats().rejected, 1U);

    held.pop_back();  // free a slot
    ASSERT_TRUE(eventually([&] { return server.stats().active == 3; }));
    TestClient again(server.localEndpoint());
    again.sendAll("pong");
    EXPECT_EQ(again.recvExactly(4), "pong") << "the slot is reusable after a close";
    server.stop();
}

class RequestFlood : public ::testing::Test {
protected:
    void SetUp() override {
        limiter_ = std::make_shared<security::RateLimiter>(
            security::RateLimit{.capacity = 5, .refillPerSecond = 0.01});
        router_.use(middleware::rateLimit(limiter_));
        router_.get("/whoami", [](http::Request& req, http::Response& res) {
            res.setBody(req.remoteAddress);
        });
        http::HttpServerOptions o;
        o.tcp.bind = {"::", 0};  // dual-stack: IPv4 clients arrive as ::ffff:127.0.0.1
        server_ = std::make_unique<http::HttpServer>(o, router_.handler());
        server_->start();
    }
    void TearDown() override { server_->stop(); }

    static std::string get(TestClient& c, const std::string& path) {
        c.sendAll("GET " + path + " HTTP/1.1\r\nHost: t\r\n\r\n");
        std::string head;
        while (head.find("\r\n\r\n") == std::string::npos) {
            const std::string b = c.recvExactly(1, 5s);
            if (b.empty()) return head;
            head += b;
        }
        const auto cl = head.find("Content-Length: ");
        return head + c.recvExactly(std::stoul(head.substr(cl + 16)), 5s);
    }

    // NOLINTBEGIN(cppcoreguidelines-non-private-member-variables-in-classes): gtest fixture
    std::shared_ptr<security::RateLimiter> limiter_;
    routing::Router router_;
    std::unique_ptr<http::HttpServer> server_;
    // NOLINTEND(cppcoreguidelines-non-private-member-variables-in-classes)
};

TEST_F(RequestFlood, IsCutOffWith429AndRetryAfter) {
    TestClient c({"127.0.0.1", server_->localEndpoint().port});
    for (int i = 0; i < 5; ++i) {
        const std::string r = get(c, "/whoami");
        ASSERT_TRUE(r.starts_with("HTTP/1.1 200")) << i << ": " << r;
        EXPECT_TRUE(r.ends_with("\r\n\r\n127.0.0.1")) << "mapped address normalized: " << r;
    }
    const std::string refused = get(c, "/whoami");
    EXPECT_TRUE(refused.starts_with("HTTP/1.1 429 Too Many Requests")) << refused;
    EXPECT_NE(refused.find("\r\nRetry-After: 100\r\n"), std::string::npos) << refused;
}

TEST_F(RequestFlood, NewConnectionsDoNotResetTheBudget) {
    for (int i = 0; i < 5; ++i) {
        TestClient c({"127.0.0.1", server_->localEndpoint().port});
        ASSERT_TRUE(get(c, "/whoami").starts_with("HTTP/1.1 200")) << i;
    }
    TestClient fresh({"127.0.0.1", server_->localEndpoint().port});
    EXPECT_TRUE(get(fresh, "/whoami").starts_with("HTTP/1.1 429"))
        << "the budget is per address, not per connection";
}

}  // namespace
}  // namespace hs
