// Streamed response bodies (BodySource) over loopback TCP.

#include "hs/http/server.hpp"

#include <gtest/gtest.h>

#include "test_client.hpp"
#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

using namespace std::chrono_literals;

namespace hs::http {
namespace {

using test::eventually;
using test::TestClient;

constexpr std::size_t kKiB = 1024;
constexpr std::size_t kMiB = 1024 * kKiB;

char patternByte(std::uint64_t i) {
    return static_cast<char>((i * 31U + 7U) & 0xFFU);
}

// Produces `total` pattern bytes; counts what the server has pulled.
class GeneratorSource : public BodySource {
public:
    GeneratorSource(std::uint64_t total, bool announceSize,
                    std::shared_ptr<std::atomic<std::uint64_t>> read)
        : total_(total), announce_(announceSize), read_(std::move(read)) {}
    [[nodiscard]] std::optional<std::uint64_t> size() const override {
        return announce_ ? std::optional<std::uint64_t>(total_) : std::nullopt;
    }
    std::size_t read(std::span<char> out) override {
        const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(out.size(), total_ - pos_));
        for (std::size_t i = 0; i < n; ++i) out[i] = patternByte(pos_ + i);
        pos_ += n;
        read_->fetch_add(n);
        return n;
    }

private:
    std::uint64_t total_;
    bool announce_;
    std::uint64_t pos_ = 0;
    std::shared_ptr<std::atomic<std::uint64_t>> read_;
};

// Announces `claimed` bytes, delivers `actual`, then either ends or throws.
class FaultySource : public BodySource {
public:
    FaultySource(std::uint64_t claimed, std::uint64_t actual, bool throwAtEnd)
        : claimed_(claimed), actual_(actual), throw_(throwAtEnd) {}
    [[nodiscard]] std::optional<std::uint64_t> size() const override { return claimed_; }
    std::size_t read(std::span<char> out) override {
        if (pos_ >= actual_) {
            if (throw_) throw std::runtime_error("disk read failed");
            return 0;
        }
        const auto n =
            static_cast<std::size_t>(std::min<std::uint64_t>(out.size(), actual_ - pos_));
        for (std::size_t i = 0; i < n; ++i) out[i] = patternByte(pos_ + i);
        pos_ += n;
        return n;
    }

private:
    std::uint64_t claimed_;
    std::uint64_t actual_;
    bool throw_;
    std::uint64_t pos_ = 0;
};

struct Reply {
    int status = 0;
    std::string head;
    std::string body;
    bool truncated = false;
    [[nodiscard]] bool has(std::string_view line) const {
        return head.find("\r\n" + std::string(line) + "\r\n") != std::string::npos;
    }
};

std::string readLine(TestClient& c) {
    std::string line;
    while (!line.ends_with("\r\n")) {
        const std::string b = c.recvExactly(1, 5s);
        if (b.empty()) throw std::runtime_error("closed while reading a line");
        line += b;
    }
    return line.substr(0, line.size() - 2);
}

// Reads one response, decoding Content-Length, chunked, or read-until-close bodies.
Reply readReply(TestClient& c, bool headRequest = false) {
    Reply r;
    while (r.head.find("\r\n\r\n") == std::string::npos) {
        const std::string b = c.recvExactly(1, 5s);
        if (b.empty()) throw std::runtime_error("closed mid-head");
        r.head += b;
    }
    r.status = std::stoi(r.head.substr(9, 3));
    if (headRequest) return r;
    if (const auto cl = r.head.find("Content-Length: "); cl != std::string::npos) {
        const std::size_t len = std::stoul(r.head.substr(cl + 16));
        r.body = c.recvExactly(len, 60s);  // generous: sanitizer builds are slow
        r.truncated = r.body.size() != len;
    } else if (r.has("Transfer-Encoding: chunked")) {
        for (;;) {
            const std::size_t n = std::stoul(readLine(c), nullptr, 16);
            if (n == 0) {
                EXPECT_EQ(readLine(c), "") << "no trailers expected";
                break;
            }
            r.body += c.recvExactly(n, 10s);
            EXPECT_EQ(readLine(c), "");
        }
    } else {
        for (std::string part; !(part = c.recvExactly(64 * kKiB, 2s)).empty();) r.body += part;
    }
    return r;
}

bool matchesPattern(const std::string& body, std::uint64_t expectedSize) {
    if (body.size() != expectedSize) return false;
    for (std::size_t i = 0; i < body.size(); ++i) {
        if (body[i] != patternByte(i)) return false;
    }
    return true;
}

class Streaming : public ::testing::TestWithParam<std::size_t> {  // param: worker threads
protected:
    void SetUp() override {
        HttpServerOptions o;
        o.tcp.bind = {"127.0.0.1", 0};
        o.tcp.ioThreads = 2;
        o.workerThreads = GetParam();
        server_ = std::make_unique<HttpServer>(o, [this](Request& req, Response& res) {
            const auto size = std::stoull(req.query.empty() ? std::string("0") : req.query);
            if (req.path == "/known") {
                res.setBodySource(std::make_shared<GeneratorSource>(size, true, read_));
            } else if (req.path == "/unknown") {
                res.setBodySource(std::make_shared<GeneratorSource>(size, false, read_));
            } else if (req.path == "/throws") {
                res.setBodySource(std::make_shared<FaultySource>(kMiB, 100 * kKiB, true));
            } else if (req.path == "/short") {
                res.setBodySource(std::make_shared<FaultySource>(1000, 10, false));
            } else {
                res.setBody("small");
            }
        });
        server_->start();
    }
    void TearDown() override { server_->stop(); }

    // NOLINTBEGIN(cppcoreguidelines-non-private-member-variables-in-classes): gtest fixture
    std::shared_ptr<std::atomic<std::uint64_t>> read_ =
        std::make_shared<std::atomic<std::uint64_t>>(0);
    std::unique_ptr<HttpServer> server_;
    // NOLINTEND(cppcoreguidelines-non-private-member-variables-in-classes)
};

TEST_P(Streaming, KnownLengthBodyGetsContentLength) {
    TestClient c(server_->localEndpoint());
    c.sendAll("GET /known?5242880 HTTP/1.1\r\nHost: t\r\n\r\n");
    const Reply r = readReply(c);
    EXPECT_EQ(r.status, 200);
    EXPECT_TRUE(r.has("Content-Length: 5242880"));
    EXPECT_FALSE(r.has("Transfer-Encoding: chunked"));
    EXPECT_TRUE(matchesPattern(r.body, 5 * kMiB));
}

TEST_P(Streaming, UnknownLengthUsesChunkedEncoding) {
    TestClient c(server_->localEndpoint());
    c.sendAll("GET /unknown?300000 HTTP/1.1\r\nHost: t\r\n\r\n");
    const Reply r = readReply(c);
    EXPECT_TRUE(r.has("Transfer-Encoding: chunked"));
    EXPECT_EQ(r.head.find("Content-Length"), std::string::npos);
    EXPECT_TRUE(matchesPattern(r.body, 300000));
    // Chunked framing kept the connection usable.
    c.sendAll("GET /small HTTP/1.1\r\nHost: t\r\n\r\n");
    EXPECT_EQ(readReply(c).body, "small");
}

TEST_P(Streaming, UnknownLengthToHttp10IsDelimitedByClosing) {
    TestClient c(server_->localEndpoint());
    c.sendAll("GET /unknown?100000 HTTP/1.0\r\nConnection: keep-alive\r\n\r\n");
    const Reply r = readReply(c);
    EXPECT_TRUE(r.has("Connection: close")) << "HTTP/1.0 has no chunked encoding";
    EXPECT_EQ(r.head.find("Transfer-Encoding"), std::string::npos);
    EXPECT_TRUE(matchesPattern(r.body, 100000));
}

TEST_P(Streaming, IsPacedByTheClientInsteadOfBufferingEverything) {
    TestClient c(server_->localEndpoint());
    c.setReceiveBuffer(64 * kKiB);
    // 24 MiB: three times the bound asserted below, small enough to read quickly
    // even under ThreadSanitizer on a loaded machine.
    c.sendAll("GET /known?25165824 HTTP/1.1\r\nHost: t\r\n\r\n");
    std::this_thread::sleep_for(300ms);  // not reading
    const std::uint64_t pulledWhileStalled = read_->load();
    EXPECT_LT(pulledWhileStalled, 8 * kMiB) << "server read far ahead of a stalled client";

    const Reply r = readReply(c);
    EXPECT_TRUE(matchesPattern(r.body, 24 * kMiB));
}

TEST_P(Streaming, HeadSendsTheLengthWithoutReadingTheSource) {
    TestClient c(server_->localEndpoint());
    c.sendAll("HEAD /known?1048576 HTTP/1.1\r\nHost: t\r\n\r\n");
    const Reply r = readReply(c, /*headRequest=*/true);
    EXPECT_TRUE(r.has("Content-Length: 1048576"));
    c.sendAll("GET /small HTTP/1.1\r\nHost: t\r\n\r\n");
    EXPECT_EQ(readReply(c).body, "small");
    EXPECT_EQ(read_->load(), 0U);
}

TEST_P(Streaming, PipelinedRequestAfterAStreamIsAnsweredInOrder) {
    TestClient c(server_->localEndpoint());
    c.sendAll(
        "GET /known?2097152 HTTP/1.1\r\nHost: t\r\n\r\n"
        "GET /small HTTP/1.1\r\nHost: t\r\n\r\n"
        "GET /unknown?70000 HTTP/1.1\r\nHost: t\r\n\r\n"
        "GET /small HTTP/1.1\r\nHost: t\r\n\r\n");
    EXPECT_TRUE(matchesPattern(readReply(c).body, 2 * kMiB));
    EXPECT_EQ(readReply(c).body, "small");
    EXPECT_TRUE(matchesPattern(readReply(c).body, 70000));
    EXPECT_EQ(readReply(c).body, "small");
}

TEST_P(Streaming, SourceThatThrowsMidStreamCutsTheConnection) {
    TestClient c(server_->localEndpoint());
    c.sendAll("GET /throws HTTP/1.1\r\nHost: t\r\n\r\n");
    const Reply r = readReply(c);
    EXPECT_EQ(r.status, 200);
    EXPECT_TRUE(r.truncated) << "the client must be able to tell the body is incomplete";
    EXPECT_EQ(r.body.size(), 100 * kKiB);
    EXPECT_TRUE(c.waitForClose());
    EXPECT_EQ(server_->stats().streamErrors, 1U);
}

TEST_P(Streaming, SourceShorterThanItsDeclaredSizeCutsTheConnection) {
    TestClient c(server_->localEndpoint());
    c.sendAll("GET /short HTTP/1.1\r\nHost: t\r\n\r\n");
    const Reply r = readReply(c);
    EXPECT_TRUE(r.truncated);
    EXPECT_TRUE(c.waitForClose());
    EXPECT_EQ(server_->stats().streamErrors, 1U);
}

TEST_P(Streaming, ClientLeavingMidStreamReleasesTheSource) {
    {
        TestClient c(server_->localEndpoint());
        c.setReceiveBuffer(64 * kKiB);
        c.sendAll("GET /known?67108864 HTTP/1.1\r\nHost: t\r\n\r\n");
        ASSERT_TRUE(eventually([&] { return read_->load() > 0; }));
    }  // disconnect after a little was sent
    // The source holds `read_`; once the connection is gone only the fixture should.
    EXPECT_TRUE(eventually([&] { return read_.use_count() == 1; }));
    EXPECT_LT(read_->load(), 64 * kMiB);
}

INSTANTIATE_TEST_SUITE_P(InlineAndWorkers, Streaming, ::testing::Values(0U, 2U),
                         [](const auto& p) { return p.param == 0 ? "Inline" : "Workers"; });

}  // namespace
}  // namespace hs::http
