// Router + middleware behind a real HttpServer, over loopback TCP.

#include "hs/http/server.hpp"
#include "hs/middleware/middleware.hpp"
#include "hs/routing/router.hpp"
#include "hs/utils/json.hpp"

#include <gtest/gtest.h>

#include "test_client.hpp"
#include <string>

using namespace std::chrono_literals;

namespace hs {
namespace {

using http::Request;
using http::Response;
using test::TestClient;

struct Reply {
    int status = 0;
    std::string head;
    std::string body;
    [[nodiscard]] bool has(std::string_view line) const {
        return head.find("\r\n" + std::string(line) + "\r\n") != std::string::npos;
    }
};

Reply readReply(TestClient& c, bool head = false) {
    Reply r;
    while (r.head.find("\r\n\r\n") == std::string::npos) {
        const std::string b = c.recvExactly(1, 5s);
        if (b.empty()) throw std::runtime_error("closed mid-response");
        r.head += b;
    }
    r.status = std::stoi(r.head.substr(9, 3));
    if (const auto cl = r.head.find("Content-Length: "); cl != std::string::npos && !head) {
        r.body = c.recvExactly(std::stoul(r.head.substr(cl + 16)), 5s);
    }
    return r;
}

class RoutedServer : public ::testing::Test {
protected:
    void SetUp() override {
        router_.use(middleware::securityHeaders());
        router_.get("/users/:id", [](Request& req, Response& res) {
            utils::JsonWriter w;
            w.beginObject().key("id").value(req.param("id").value_or("")).endObject();
            res.setJson(w.str());
        });
        router_.post("/users", [](Request& req, Response& res) {
            res.setStatus(http::StatusCode::Created);
            res.setBody(req.body);
        });
        router_.get("/files/*path", [](Request& req, Response& res) {
            res.setBody(std::string(req.param("path").value_or("")));
        });

        http::HttpServerOptions o;
        o.tcp.bind = {"127.0.0.1", 0};
        o.tcp.ioThreads = 2;
        o.workerThreads = 2;
        server_ = std::make_unique<http::HttpServer>(o, router_.handler());
        server_->start();
        client_ = std::make_unique<TestClient>(server_->localEndpoint());
    }
    void TearDown() override {
        client_.reset();
        server_->stop();
    }

    Reply request(const std::string& raw, bool head = false) {
        client_->sendAll(raw);
        return readReply(*client_, head);
    }

    // gtest fixtures share state with their TEST_F bodies through protected members.
    // NOLINTBEGIN(cppcoreguidelines-non-private-member-variables-in-classes)
    routing::Router router_;  // outlives the server, as Router::handler() requires
    std::unique_ptr<http::HttpServer> server_;
    std::unique_ptr<TestClient> client_;
    // NOLINTEND(cppcoreguidelines-non-private-member-variables-in-classes)
};

TEST_F(RoutedServer, RoutesWithParametersAndReturnsJson) {
    const Reply r = request("GET /users/a%22%3Cb HTTP/1.1\r\nHost: t\r\n\r\n");
    EXPECT_EQ(r.status, 200);
    EXPECT_TRUE(r.has("Content-Type: application/json"));
    EXPECT_EQ(r.body, "{\"id\":\"a\\\"\\u003cb\"}");
}

TEST_F(RoutedServer, WildcardKeepsEncodedSlashesInsideTheValue) {
    EXPECT_EQ(request("GET /files/docs/a%2Fb.txt HTTP/1.1\r\nHost: t\r\n\r\n").body,
              "docs/a/b.txt");
}

TEST_F(RoutedServer, WrongMethodGets405AndUnknownPathGets404OnTheWire) {
    const Reply notAllowed = request("DELETE /users/1 HTTP/1.1\r\nHost: t\r\n\r\n");
    EXPECT_EQ(notAllowed.status, 405);
    EXPECT_TRUE(notAllowed.has("Allow: GET, HEAD, OPTIONS"));
    EXPECT_EQ(request("GET /nope HTTP/1.1\r\nHost: t\r\n\r\n").status, 404);
}

TEST_F(RoutedServer, HeadUsesTheGetRouteWithoutABody) {
    const Reply head = request("HEAD /users/7 HTTP/1.1\r\nHost: t\r\n\r\n", /*head=*/true);
    EXPECT_EQ(head.status, 200);
    EXPECT_TRUE(head.has("Content-Length: 10"));  // {"id":"7"}
    // Same connection: proves no body bytes followed the HEAD response.
    EXPECT_EQ(request("GET /users/8 HTTP/1.1\r\nHost: t\r\n\r\n").body, R"({"id":"8"})");
}

TEST_F(RoutedServer, PostBodyReachesTheHandler) {
    const Reply r = request("POST /users HTTP/1.1\r\nHost: t\r\nContent-Length: 5\r\n\r\nhello");
    EXPECT_EQ(r.status, 201);
    EXPECT_EQ(r.body, "hello");
}

TEST_F(RoutedServer, SecurityHeadersAreOnEveryResponseIncluding404) {
    for (const char* path : {"/users/1", "/nope"}) {
        const Reply r = request(std::string("GET ") + path + " HTTP/1.1\r\nHost: t\r\n\r\n");
        EXPECT_TRUE(r.has("X-Content-Type-Options: nosniff")) << path;
        EXPECT_TRUE(r.has("X-Frame-Options: DENY")) << path;
    }
}

}  // namespace
}  // namespace hs
