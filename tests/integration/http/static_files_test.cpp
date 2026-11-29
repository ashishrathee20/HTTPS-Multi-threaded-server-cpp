// Static files over loopback TCP: real directory, real parser, router and PathGuard.

#include "hs/filesystem/static_files.hpp"

#include "hs/http/server.hpp"
#include "hs/routing/router.hpp"

#include <gtest/gtest.h>

#include "temp_dir.hpp"
#include "test_client.hpp"
#include <array>
#include <memory>
#include <string>

using namespace std::chrono_literals;

namespace hs {
namespace {

using test::TestClient;

constexpr std::string_view kSecret = "TOP-SECRET-CONTENT";

struct Reply {
    int status = 0;
    std::string head;
    std::string body;
    [[nodiscard]] std::string header(std::string_view name) const {
        const std::string key = "\r\n" + std::string(name) + ": ";
        const auto at = head.find(key);
        if (at == std::string::npos) return {};
        const auto start = at + key.size();
        return head.substr(start, head.find("\r\n", start) - start);
    }
};

Reply readReply(TestClient& c, bool headOnly = false) {
    Reply r;
    while (r.head.find("\r\n\r\n") == std::string::npos) {
        const std::string b = c.recvExactly(1, 5s);
        if (b.empty()) throw std::runtime_error("closed mid-response");
        r.head += b;
    }
    r.status = std::stoi(r.head.substr(9, 3));
    const std::string len = r.header("Content-Length");
    if (!len.empty() && !headOnly) r.body = c.recvExactly(std::stoul(len), 20s);
    return r;
}

class StaticOverTheWire : public ::testing::TestWithParam<std::size_t> {
protected:
    void SetUp() override {
        dir_.write("secret.txt", kSecret);  // outside the web root
        dir_.write("www/index.html", "<p>home</p>");
        dir_.write("www/data.txt", "0123456789");
        dir_.write("www/.env", kSecret);
        dir_.write("www/docs/index.html", "docs");
        big_.resize(std::size_t{20} * 1024 * 1024);
        for (std::size_t i = 0; i < big_.size(); ++i) big_[i] = static_cast<char>((i * 7U) & 0xFFU);
        dir_.write("www/big.bin", big_);

        router_.get("/static/*path", filesystem::staticFiles({.root = dir_.path() / "www"}));
        http::HttpServerOptions o;
        o.tcp.bind = {"127.0.0.1", 0};
        o.tcp.ioThreads = 2;
        o.workerThreads = GetParam();
        server_ = std::make_unique<http::HttpServer>(o, router_.handler());
        server_->start();
    }
    void TearDown() override { server_->stop(); }

    static Reply get(TestClient& c, const std::string& target, const std::string& extra = "",
                     const std::string& method = "GET") {
        c.sendAll(method + " " + target + " HTTP/1.1\r\nHost: t\r\n" + extra + "\r\n");
        return readReply(c, method == "HEAD");
    }

    // NOLINTBEGIN(cppcoreguidelines-non-private-member-variables-in-classes): gtest fixture
    test::TempDir dir_;
    std::string big_;
    routing::Router router_;
    std::unique_ptr<http::HttpServer> server_;
    // NOLINTEND(cppcoreguidelines-non-private-member-variables-in-classes)
};

TEST_P(StaticOverTheWire, ConditionalGetAndRangesOnOneConnection) {
    TestClient c(server_->localEndpoint());
    const Reply full = get(c, "/static/data.txt");
    EXPECT_EQ(full.status, 200);
    EXPECT_EQ(full.body, "0123456789");
    const std::string etag = full.header("ETag");
    ASSERT_FALSE(etag.empty());

    const Reply cached = get(c, "/static/data.txt", "If-None-Match: " + etag + "\r\n");
    EXPECT_EQ(cached.status, 304);
    EXPECT_TRUE(cached.header("Content-Length").empty()) << "304 has no body framing";

    const Reply part = get(c, "/static/data.txt", "Range: bytes=3-6\r\n");
    EXPECT_EQ(part.status, 206);
    EXPECT_EQ(part.header("Content-Range"), "bytes 3-6/10");
    EXPECT_EQ(part.body, "3456");

    const Reply head = get(c, "/static/data.txt", "", "HEAD");
    EXPECT_EQ(head.header("Content-Length"), "10");
    EXPECT_EQ(get(c, "/static/index.html").body, "<p>home</p>") << "connection still in sync";
}

TEST_P(StaticOverTheWire, StreamsALargeFileIntact) {
    TestClient c(server_->localEndpoint());
    const Reply r = get(c, "/static/big.bin");
    EXPECT_EQ(r.header("Content-Type"), "application/octet-stream");
    EXPECT_TRUE(r.body == big_) << "20 MiB body differs";

    const Reply tail = get(c, "/static/big.bin", "Range: bytes=-1000\r\n");
    EXPECT_TRUE(tail.body == big_.substr(big_.size() - 1000));
}

TEST_P(StaticOverTheWire, DirectoryRedirectAndIndex) {
    TestClient c(server_->localEndpoint());
    const Reply redirect = get(c, "/static/docs?x=1");
    EXPECT_EQ(redirect.status, 301);
    EXPECT_EQ(redirect.header("Location"), "/static/docs/?x=1");
    EXPECT_EQ(get(c, "/static/docs/").body, "docs");
}

// Raw request targets, exactly as an attacker would send them. Whatever layer stops
// each one (parser 400, router/guard 404), the secret must never come back.
TEST_P(StaticOverTheWire, TraversalAttemptsNeverLeakTheSecret) {
    constexpr std::array targets = {
        "/static/../secret.txt",
        "/static/%2e%2e/secret.txt",
        "/static/%2E%2E/secret.txt",
        "/static/.%2e/secret.txt",
        "/static/%2e%2e%2fsecret.txt",
        "/static/..%2fsecret.txt",
        "/static/..%2Fsecret.txt",
        "/static/%252e%252e/secret.txt",  // double-encoded: stays a literal name
        "/static/..%5csecret.txt",        // backslash
        "/static/docs/../../secret.txt",
        "/static//secret.txt",
        "/static/.env",
        "/static/%2eenv",
        "/static/data.txt%00.png",  // NUL injection
        "/static/data.txt::$DATA",
        "/static/C:%5csecret.txt",
        "/static/../../../../../../etc/passwd",
    };
    for (const char* target : targets) {
        TestClient c(server_->localEndpoint());
        c.sendAll(std::string("GET ") + target + " HTTP/1.1\r\nHost: t\r\n\r\n");
        const Reply r = readReply(c);
        EXPECT_TRUE(r.status == 404 || r.status == 400) << target << " -> " << r.status;
        EXPECT_EQ(r.body.find(kSecret), std::string::npos) << target;
    }
}

INSTANTIATE_TEST_SUITE_P(InlineAndWorkers, StaticOverTheWire, ::testing::Values(0U, 2U),
                         [](const auto& p) { return p.param == 0 ? "Inline" : "Workers"; });

}  // namespace
}  // namespace hs
