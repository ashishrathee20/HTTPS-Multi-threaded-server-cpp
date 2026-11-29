// HttpServer end to end over loopback TCP, driven by a raw socket client so every
// byte on the wire is under the test's control.

#include "hs/http/server.hpp"

#include <gtest/gtest.h>

#include "test_client.hpp"
#include <atomic>
#include <chrono>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace hs::http {
namespace {

using test::eventually;
using test::Gate;
using test::TestClient;

struct Reply {
    int status = 0;
    std::string head;
    std::string body;

    [[nodiscard]] bool hasHeader(std::string_view line) const {
        return head.find("\r\n" + std::string(line) + "\r\n") != std::string::npos;
    }
};

// Reads one response: head byte by byte up to the blank line, then Content-Length bytes.
Reply readReply(TestClient& c, bool headRequest = false) {
    Reply r;
    while (r.head.find("\r\n\r\n") == std::string::npos) {
        const std::string b = c.recvExactly(1, 5s);
        if (b.empty()) throw std::runtime_error("connection closed mid-response: " + r.head);
        r.head += b;
    }
    r.status = std::stoi(r.head.substr(9, 3));
    const std::size_t cl = r.head.find("Content-Length: ");
    if (cl != std::string::npos && !headRequest) {
        const std::size_t len = std::stoul(r.head.substr(cl + 16));
        r.body = c.recvExactly(len, 10s);
    }
    return r;
}

HttpServerOptions options(std::size_t workers = 0) {
    HttpServerOptions o;
    o.tcp.bind = {"127.0.0.1", 0};
    o.tcp.ioThreads = 2;
    o.workerThreads = workers;
    return o;
}

// Answers "<METHOD> <path>[?query][:body]".
void echoHandler(const Request& req, Response& res) {
    std::string text = req.method + " " + req.path;
    if (!req.query.empty()) text += "?" + req.query;
    if (!req.body.empty()) text += ":" + req.body;
    res.setHeader("Content-Type", "text/plain");
    res.setBody(std::move(text));
}

std::string get(std::string_view path, std::string_view extra = "") {
    return "GET " + std::string(path) + " HTTP/1.1\r\nHost: test\r\n" + std::string(extra) + "\r\n";
}

// ---- basics -------------------------------------------------------------------------

TEST(HttpServer, AnswersAGet) {
    HttpServer server(options(), echoHandler);
    server.start();
    TestClient c(server.localEndpoint());
    c.sendAll(get("/hello?x=1"));
    const Reply r = readReply(c);
    EXPECT_EQ(r.status, 200);
    EXPECT_EQ(r.body, "GET /hello?x=1");
    EXPECT_TRUE(r.hasHeader("Content-Type: text/plain"));
    EXPECT_NE(r.head.find("\r\nDate: "), std::string::npos);
    EXPECT_EQ(server.stats().requests, 1U);
}

TEST(HttpServer, KeepsTheConnectionAliveAcrossRequests) {
    HttpServer server(options(), echoHandler);
    server.start();
    TestClient c(server.localEndpoint());
    for (int i = 0; i < 20; ++i) {
        c.sendAll(get("/n" + std::to_string(i)));
        EXPECT_EQ(readReply(c).body, "GET /n" + std::to_string(i));
    }
    EXPECT_EQ(server.connectionStats().accepted, 1U);
}

TEST(HttpServer, ConnectionCloseEndsTheConnectionAfterTheResponse) {
    HttpServer server(options(), echoHandler);
    server.start();
    TestClient c(server.localEndpoint());
    c.sendAll(get("/bye", "Connection: close\r\n"));
    const Reply r = readReply(c);
    EXPECT_EQ(r.status, 200);
    EXPECT_TRUE(r.hasHeader("Connection: close"));
    EXPECT_TRUE(c.waitForClose());
}

TEST(HttpServer, Http10ClosesUnlessKeepAliveIsAsked) {
    HttpServer server(options(), echoHandler);
    server.start();
    {
        TestClient c(server.localEndpoint());
        c.sendAll("GET /old HTTP/1.0\r\n\r\n");
        EXPECT_TRUE(readReply(c).hasHeader("Connection: close"));
        EXPECT_TRUE(c.waitForClose());
    }
    TestClient c(server.localEndpoint());
    for (int i = 0; i < 2; ++i) {
        c.sendAll("GET /old HTTP/1.0\r\nConnection: keep-alive\r\n\r\n");
        EXPECT_TRUE(readReply(c).hasHeader("Connection: keep-alive"));
    }
}

TEST(HttpServer, HandlesARequestArrivingOneByteAtATime) {
    HttpServer server(options(), echoHandler);
    server.start();
    TestClient c(server.localEndpoint());
    const std::string req = "POST /drip HTTP/1.1\r\nHost: t\r\nContent-Length: 4\r\n\r\nbody";
    for (const char ch : req) c.sendAll(std::string(1, ch));
    EXPECT_EQ(readReply(c).body, "POST /drip:body");
}

TEST(HttpServer, DecodesChunkedRequestBodies) {
    HttpServer server(options(), echoHandler);
    server.start();
    TestClient c(server.localEndpoint());
    c.sendAll(
        "PUT /c HTTP/1.1\r\nHost: t\r\nTransfer-Encoding: chunked\r\n\r\n"
        "3\r\nabc\r\n4\r\ndefg\r\n0\r\n\r\n");
    EXPECT_EQ(readReply(c).body, "PUT /c:abcdefg");
}

TEST(HttpServer, HeadGetsHeadersButNoBodyAndFramingStaysIntact) {
    HttpServer server(options(), echoHandler);
    server.start();
    TestClient c(server.localEndpoint());
    c.sendAll("HEAD /h HTTP/1.1\r\nHost: t\r\n\r\n" + get("/after"));
    const Reply head = readReply(c, /*headRequest=*/true);
    EXPECT_EQ(head.status, 200);
    EXPECT_TRUE(head.hasHeader("Content-Length: 7"));  // length of "HEAD /h"
    // If a body had been sent, it would be misread as the start of this response.
    EXPECT_EQ(readReply(c).body, "GET /after");
}

TEST(HttpServer, OptionsAsteriskListsTheSupportedMethods) {
    HttpServer server(options(), echoHandler);
    server.start();
    TestClient c(server.localEndpoint());
    c.sendAll("OPTIONS * HTTP/1.1\r\nHost: t\r\n\r\n");
    const Reply r = readReply(c);
    EXPECT_EQ(r.status, 204);
    EXPECT_TRUE(r.hasHeader("Allow: GET, HEAD, POST, PUT, DELETE, OPTIONS, PATCH"));
}

// ---- pipelining -------------------------------------------------------------------

void expectPipelinedInOrder(std::size_t workers) {
    // With workers, handlers sleep random amounts: if responses could overtake each
    // other, this would catch it.
    std::atomic<unsigned> seed{1};
    HttpServer server(options(workers), [&](const Request& req, Response& res) {
        if (workers > 0) {
            std::mt19937 rng(seed++);
            std::this_thread::sleep_for(std::chrono::milliseconds(rng() % 5));
        }
        echoHandler(req, res);
    });
    server.start();
    TestClient c(server.localEndpoint());
    std::string batch;
    for (int i = 0; i < 30; ++i) batch += get("/p" + std::to_string(i));
    c.sendAll(batch);  // one write, many requests
    for (int i = 0; i < 30; ++i) EXPECT_EQ(readReply(c).body, "GET /p" + std::to_string(i));
}

TEST(HttpServer, PipelinedRequestsAreAnsweredInOrderInline) {
    expectPipelinedInOrder(0);
}
TEST(HttpServer, PipelinedRequestsAreAnsweredInOrderWithWorkers) {
    expectPipelinedInOrder(4);
}

TEST(HttpServer, PipeliningClientThatDoesNotReadCannotGrowServerMemory) {
    // 200 pipelined requests for 256 KiB responses = 50 MiB, while the client reads
    // nothing. The server must stop producing once its output buffer is full, then
    // resume as the client reads, without losing or reordering anything.
    constexpr std::size_t kResponse = std::size_t{256} * 1024;
    constexpr int kRequests = 200;
    std::atomic<int> handled{0};
    HttpServerOptions o = options();
    o.tcp.connection.maxBufferedOutput = std::size_t{1024} * 1024;
    HttpServer server(o, [&](const Request& req, Response& res) {
        ++handled;
        res.setBody(req.path + std::string(kResponse - req.path.size(), '.'));
    });
    server.start();

    TestClient c(server.localEndpoint());
    c.setReceiveBuffer(64 * 1024);
    std::string batch;
    for (int i = 0; i < kRequests; ++i) batch += get("/" + std::to_string(i));
    c.sendAll(batch);
    std::this_thread::sleep_for(300ms);
    EXPECT_LT(handled.load(), kRequests / 2) << "server kept producing for a client not reading";

    for (int i = 0; i < kRequests; ++i) {
        const Reply r = readReply(c);
        ASSERT_EQ(r.body.size(), kResponse);
        ASSERT_EQ(r.body.substr(0, r.body.find('.')), "/" + std::to_string(i));
    }
    EXPECT_EQ(handled.load(), kRequests);
}

// ---- errors -------------------------------------------------------------------------

// Sends `raw`, expects `status` with Connection: close, then the connection closing.
void expectRejected(HttpServer& server, const std::string& raw, int status) {
    TestClient c(server.localEndpoint());
    c.sendAll(raw);
    const Reply r = readReply(c);
    EXPECT_EQ(r.status, status) << raw.substr(0, 60);
    EXPECT_TRUE(r.hasHeader("Connection: close"));
    EXPECT_TRUE(c.waitForClose());
}

TEST(HttpServer, MalformedRequestsGetTheMatchingStatusAndAClose) {
    HttpServerOptions o = options();
    o.limits.maxRequestLine = 128;
    o.limits.maxHeaderBytes = 512;
    o.limits.maxBodySize = 64;
    std::atomic<int> handled{0};
    HttpServer server(o, [&](const Request& req, Response& res) {
        ++handled;
        echoHandler(req, res);
    });
    server.start();

    expectRejected(server, "GET / HTTP/1.1\r\n\r\n", 400);  // no Host
    expectRejected(server,
                   "POST / HTTP/1.1\r\nHost: t\r\nContent-Length: 3\r\n"
                   "Transfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
                   400);
    expectRejected(server, get("/" + std::string(200, 'a')), 414);
    expectRejected(server, get("/", "X-Big: " + std::string(600, 'b') + "\r\n"), 431);
    expectRejected(server, "POST / HTTP/1.1\r\nHost: t\r\nContent-Length: 65\r\n\r\n", 413);
    expectRejected(server, "GET / HTTP/2.0\r\nHost: t\r\n\r\n", 505);
    expectRejected(server, "BREW /pot HTTP/1.1\r\nHost: t\r\n\r\n", 501);
    expectRejected(server, "CONNECT a:443 HTTP/1.1\r\nHost: a\r\n\r\n", 501);
    EXPECT_EQ(handled.load(), 0) << "no malformed request may reach the handler";
    EXPECT_GE(server.stats().parseErrors, 7U);
}

TEST(HttpServer, ErrorResponseArrivesEvenWithUnreadInputBehindIt) {
    // The bad request is followed by more bytes the server never reads. Without the
    // lingering close, closing with unread input sends RST and the client could lose
    // the 400.
    HttpServer server(options(), echoHandler);
    server.start();
    TestClient c(server.localEndpoint());
    c.sendAll("GET / HTTP/1.1\r\nHost: t\r\nBad Header: x\r\n\r\n" +
              std::string(std::size_t{64} * 1024, 'z'));
    EXPECT_EQ(readReply(c).status, 400);
}

TEST(HttpServer, ThrowingHandlerGives500WithoutLeakingTheMessage) {
    HttpServer server(options(), [](const Request& req, Response& res) {
        if (req.path == "/boom") throw std::runtime_error("secret internal detail");
        echoHandler(req, res);
    });
    server.start();
    TestClient c(server.localEndpoint());
    c.sendAll(get("/boom"));
    const Reply r = readReply(c);
    EXPECT_EQ(r.status, 500);
    EXPECT_EQ(r.body.find("secret"), std::string::npos);
    EXPECT_EQ(server.stats().handlerErrors, 1U);
    // Framing was never in doubt, so the connection stays usable.
    c.sendAll(get("/fine"));
    EXPECT_EQ(readReply(c).body, "GET /fine");
}

TEST(HttpServer, HandlerTryingHeaderInjectionGets500) {
    HttpServer server(options(), [](const Request& req, Response& res) {
        res.setHeader("X-Echo", req.query == "a" ? "ok" : "evil\r\nSet-Cookie: admin=1");
    });
    server.start();
    TestClient c(server.localEndpoint());
    c.sendAll(get("/?b"));
    const Reply r = readReply(c);
    EXPECT_EQ(r.status, 500);
    EXPECT_EQ(r.head.find("Set-Cookie"), std::string::npos);
}

// ---- Expect -------------------------------------------------------------------------

TEST(HttpServer, ExpectContinueGetsAnInterimResponseBeforeTheBody) {
    HttpServer server(options(), echoHandler);
    server.start();
    TestClient c(server.localEndpoint());
    c.sendAll("POST /up HTTP/1.1\r\nHost: t\r\nContent-Length: 5\r\nExpect: 100-continue\r\n\r\n");
    EXPECT_EQ(c.recvExactly(25, 2s), "HTTP/1.1 100 Continue\r\n\r\n");
    c.sendAll("hello");
    const Reply r = readReply(c);
    EXPECT_EQ(r.status, 200);
    EXPECT_EQ(r.body, "POST /up:hello");
}

TEST(HttpServer, UnknownExpectationGets417) {
    HttpServer server(options(), echoHandler);
    server.start();
    expectRejected(server, get("/", "Expect: teapot\r\n"), 417);
    expectRejected(
        server, "POST / HTTP/1.1\r\nHost: t\r\nContent-Length: 5\r\nExpect: teapot\r\n\r\n", 417);
}

// ---- timeouts -----------------------------------------------------------------------

TEST(HttpServer, SlowlorisDripFeedingHeadersGets408) {
    HttpServerOptions o = options();
    o.headerTimeout = 300ms;
    HttpServer server(o, echoHandler);
    server.start();
    TestClient c(server.localEndpoint());
    // One byte every 50 ms keeps the connection *active*, so an idle timeout alone
    // would never fire. The header deadline is absolute, so it does.
    const std::string partial = "GET / HTTP/1.1\r\nHost: t\r\nX-Slow: ";
    const auto start = std::chrono::steady_clock::now();
    std::size_t i = 0;
    for (; i < partial.size() && std::chrono::steady_clock::now() - start < 1s; ++i) {
        try {
            c.sendAll(std::string(1, partial[i]));
        } catch (const std::exception&) {
            break;  // server already closed
        }
        std::this_thread::sleep_for(50ms);
        if (std::chrono::steady_clock::now() - start > 400ms) break;
    }
    EXPECT_EQ(readReply(c).status, 408);
    EXPECT_EQ(server.stats().timeouts, 1U);
}

TEST(HttpServer, StalledBodyGets408) {
    HttpServerOptions o = options();
    o.bodyTimeout = 200ms;
    HttpServer server(o, echoHandler);
    server.start();
    TestClient c(server.localEndpoint());
    c.sendAll("POST / HTTP/1.1\r\nHost: t\r\nContent-Length: 100\r\n\r\nonly part");
    EXPECT_EQ(readReply(c).status, 408);
}

TEST(HttpServer, AnIdleKeepAliveConnectionIsNotSent408) {
    HttpServerOptions o = options();
    o.headerTimeout = 100ms;
    o.tcp.connection.idleTimeout = 400ms;
    HttpServer server(o, echoHandler);
    server.start();
    TestClient c(server.localEndpoint());
    c.sendAll(get("/once"));
    EXPECT_EQ(readReply(c).status, 200);
    // Nothing more is sent: no request is in progress, so no 408. The idle timeout
    // closes the connection silently instead.
    EXPECT_EQ(c.recvExactly(1, 300ms), "");
    EXPECT_TRUE(c.waitForClose(2s));
    EXPECT_EQ(server.stats().timeouts, 0U);
}

// ---- worker pool ------------------------------------------------------------------

TEST(HttpServer, FullWorkerQueueAnswers503WithRetryAfter) {
    Gate gate;
    HttpServerOptions o = options(1);
    o.workerQueueCapacity = 1;
    o.retryAfter = 7s;
    std::atomic<int> running{0};
    HttpServer server(o, [&](const Request& req, Response& res) {
        ++running;
        gate.wait();
        echoHandler(req, res);
    });
    server.start();

    TestClient a(server.localEndpoint());
    a.sendAll(get("/a"));
    // Wait until a worker has *taken* /a off the queue. (stats().requests counts at
    // dispatch, before the worker pops it: waiting on that let /b find the queue
    // still full and get a 503 under load.)
    ASSERT_TRUE(eventually([&] { return running.load() == 1; }));
    TestClient b(server.localEndpoint());
    b.sendAll(get("/b"));  // queued
    ASSERT_TRUE(eventually([&] { return server.stats().requests == 2; }));

    TestClient c(server.localEndpoint());
    c.sendAll(get("/c"));
    const Reply busy = readReply(c);
    EXPECT_EQ(busy.status, 503);
    EXPECT_TRUE(busy.hasHeader("Retry-After: 7"));
    EXPECT_EQ(server.stats().rejectedBusy, 1U);

    gate.open();
    EXPECT_EQ(readReply(a).body, "GET /a");
    EXPECT_EQ(readReply(b).body, "GET /b");
}

TEST(HttpServer, StopDeliversResponsesForRequestsAlreadyWithWorkers) {
    Gate entered;
    HttpServer server(options(2), [&](const Request& req, Response& res) {
        entered.open();
        std::this_thread::sleep_for(200ms);
        echoHandler(req, res);
    });
    server.start();
    TestClient c(server.localEndpoint());
    c.sendAll(get("/slow"));
    ASSERT_TRUE(entered.waitFor(2s));

    std::thread stopper([&] { server.stop(); });
    EXPECT_EQ(readReply(c).body, "GET /slow");
    stopper.join();
}

TEST(HttpServer, RejectsABufferTooSmallForTheLargestHead) {
    HttpServerOptions o = options();
    o.tcp.connection.maxBufferedInput = 1024;
    EXPECT_THROW(HttpServer(o, echoHandler), std::invalid_argument);
}

}  // namespace
}  // namespace hs::http
