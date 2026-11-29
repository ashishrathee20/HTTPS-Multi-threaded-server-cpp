// hs::client::httpsGet against this project's own HTTPS server and test CA.

#include "hs/client/https_client.hpp"

#include "hs/http/server.hpp"
#include "hs/networking/tcp_server.hpp"
#include "hs/security/tls.hpp"

#include <gtest/gtest.h>

#include "tls_test_support.hpp"
#include <chrono>
#include <memory>
#include <stdexcept>
#include <string>

using namespace std::chrono_literals;

namespace hs {
namespace {

using client::ClientError;
using client::httpsGet;
using client::HttpsRequest;

class Generated : public http::BodySource {  // unknown length -> chunked
public:
    explicit Generated(std::size_t n, bool failHalfway = false) : n_(n), fail_(failHalfway) {}
    [[nodiscard]] std::optional<std::uint64_t> size() const override {
        return fail_ ? std::optional<std::uint64_t>(n_) : std::nullopt;
    }
    std::size_t read(std::span<char> out) override {
        if (fail_ && pos_ >= n_ / 2) throw std::runtime_error("upstream died");
        const std::size_t k = std::min(out.size(), n_ - pos_);
        for (std::size_t i = 0; i < k; ++i) out[i] = static_cast<char>('a' + ((pos_ + i) % 26));
        pos_ += k;
        return k;
    }

private:
    std::size_t n_;
    bool fail_;
    std::size_t pos_ = 0;
};

class HttpsClient : public ::testing::Test {
protected:
    void SetUp() override {
        tls_ = security::TlsContext::create(
            {.certificateChain = pki_.serverCert(), .privateKey = pki_.serverKey()});
        http::HttpServerOptions o;
        o.tcp.bind = {"127.0.0.1", 0};
        o.tcp.transform = tls_->factory();
        server_ =
            std::make_unique<http::HttpServer>(o, [](http::Request& req, http::Response& res) {
                if (req.path == "/json") {
                    res.setJson(R"({"ok":true})");
                } else if (req.path == "/chunked") {
                    res.setBodySource(std::make_shared<Generated>(100'000));
                } else if (req.path == "/truncated") {
                    res.setBodySource(std::make_shared<Generated>(100'000, true));
                } else if (req.path == "/echo-header") {
                    res.setBody(std::string(req.headers.get("x-test").value_or("none")));
                } else if (req.path == "/big") {
                    res.setBody(std::string(std::size_t{2} * 1024 * 1024, 'b'));
                } else {
                    res.setStatus(http::StatusCode::NotFound);
                    res.setBody("nope");
                }
            });
        server_->start();
    }
    void TearDown() override { server_->stop(); }

    [[nodiscard]] HttpsRequest request(std::string path) const {
        HttpsRequest r;
        r.host = "localhost";
        r.port = server_->localEndpoint().port;
        r.pathAndQuery = std::move(path);
        r.caFile = pki_.caCert();
        r.timeout = 5s;
        return r;
    }

    // NOLINTBEGIN(cppcoreguidelines-non-private-member-variables-in-classes): gtest fixture
    test::TestPki pki_;
    std::shared_ptr<security::TlsContext> tls_;
    std::unique_ptr<http::HttpServer> server_;
    // NOLINTEND(cppcoreguidelines-non-private-member-variables-in-classes)
};

TEST_F(HttpsClient, GetsAContentLengthBodyAndHeaders) {
    const auto r = httpsGet(request("/json"));
    EXPECT_EQ(r.status, 200);
    EXPECT_EQ(r.body, R"({"ok":true})");
    EXPECT_EQ(r.headers.get("content-type"), "application/json");
}

TEST_F(HttpsClient, DecodesChunkedBodies) {
    const auto r = httpsGet(request("/chunked"));
    ASSERT_EQ(r.body.size(), 100'000U);
    EXPECT_EQ(r.body.substr(0, 3), "abc");
    EXPECT_EQ(r.body[99'999], static_cast<char>('a' + (99'999 % 26)));
}

TEST_F(HttpsClient, ReturnsHttpErrorStatusesInsteadOfThrowing) {
    const auto r = httpsGet(request("/missing"));
    EXPECT_EQ(r.status, 404);
    EXPECT_EQ(r.body, "nope");
}

TEST_F(HttpsClient, SendsRequestHeadersAndRefusesInjection) {
    auto req = request("/echo-header");
    req.headers = {{"X-Test", "hello"}};
    EXPECT_EQ(httpsGet(req).body, "hello");
    req.headers = {{"X-Test", "a\r\nInjected: yes"}};
    EXPECT_THROW((void)httpsGet(req), ClientError);
    auto bad = request("/json?x=a b");
    EXPECT_THROW((void)httpsGet(bad), ClientError) << "spaces would split the request line";
}

TEST_F(HttpsClient, RefusesAServerItCannotVerify) {
    auto req = request("/json");
    req.caFile.clear();  // system trust store: the test CA isn't in it
    try {
        (void)httpsGet(req);
        ADD_FAILURE() << "an untrusted certificate was accepted";
    } catch (const ClientError& e) {
        EXPECT_NE(std::string(e.what()).find("verify"), std::string::npos) << e.what();
    }
}

TEST_F(HttpsClient, EnforcesTheResponseSizeCap) {
    auto req = request("/big");
    req.maxResponseBytes = std::size_t{1024} * 1024;
    EXPECT_THROW((void)httpsGet(req), ClientError);
    req.maxResponseBytes = std::size_t{4} * 1024 * 1024;
    EXPECT_EQ(httpsGet(req).body.size(), std::size_t{2} * 1024 * 1024);
}

TEST_F(HttpsClient, ATruncatedBodyIsAnErrorNotAShortResult) {
    EXPECT_THROW((void)httpsGet(request("/truncated")), ClientError);
}

TEST_F(HttpsClient, GivesUpOnAServerThatNeverAnswers) {
    // Plain TCP that accepts and stays silent: the TLS handshake can never complete.
    net::TcpServerOptions o;
    o.bind = {"127.0.0.1", 0};
    net::TcpServer silent(o, net::ConnectionHandler{});
    silent.start();
    auto req = request("/json");
    req.port = silent.localEndpoint().port;
    req.timeout = 1s;
    const auto begin = std::chrono::steady_clock::now();
    EXPECT_THROW((void)httpsGet(req), ClientError);
    EXPECT_LT(std::chrono::steady_clock::now() - begin, 5s);
    silent.stop();
}

}  // namespace
}  // namespace hs
