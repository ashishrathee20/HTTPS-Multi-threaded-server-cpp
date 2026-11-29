// End-to-end tests for TcpServer over real loopback sockets.

#include "hs/networking/tcp_server.hpp"

#include <gtest/gtest.h>

#include "test_client.hpp"
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace hs::net {
namespace {

using test::eventually;
using test::TestClient;

constexpr std::size_t kKiB = 1024;
constexpr std::size_t kMiB = 1024 * kKiB;

ConnectionHandler echoHandler() {
    ConnectionHandler h;
    h.onData = [](const ConnectionPtr& conn, std::string& input) {
        conn->send(input);
        input.clear();
    };
    return h;
}

TcpServerOptions localOptions() {
    TcpServerOptions o;
    o.bind = {"127.0.0.1", 0};  // ephemeral port: tests never collide
    o.ioThreads = 2;
    return o;
}

std::string pseudoRandomBytes(std::size_t n, unsigned seed) {
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> byte(0, 255);
    std::string out(n, '\0');
    for (char& c : out) c = static_cast<char>(byte(rng));
    return out;
}

// ---- basic data path ------------------------------------------------------------

TEST(TcpServer, EchoesASingleMessage) {
    TcpServer server(localOptions(), echoHandler());
    server.start();

    TestClient client(server.localEndpoint());
    client.sendAll("hello, server");
    EXPECT_EQ(client.recvExactly(13), "hello, server");
}

TEST(TcpServer, HandlesInputArrivingOneByteAtATime) {
    // A protocol layer must never assume one read() == one message.
    TcpServer server(localOptions(), echoHandler());
    server.start();

    TestClient client(server.localEndpoint());
    const std::string message = "fragmented across many TCP segments";
    for (const char c : message) {
        client.sendAll(std::string(1, c));
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_EQ(client.recvExactly(message.size()), message);
}

TEST(TcpServer, HandlerCanKeepPartialInputForLater) {
    // Line protocol: only complete lines are answered; the rest stays buffered.
    ConnectionHandler h;
    h.onData = [](const ConnectionPtr& conn, std::string& input) {
        std::size_t nl = 0;
        while ((nl = input.find('\n')) != std::string::npos) {
            conn->send("line:" + input.substr(0, nl + 1));
            input.erase(0, nl + 1);
        }
    };
    TcpServer server(localOptions(), h);
    server.start();

    TestClient client(server.localEndpoint());
    client.sendAll("abc");
    std::this_thread::sleep_for(30ms);
    client.sendAll("def\nxy");
    EXPECT_EQ(client.recvExactly(12), "line:abcdef\n");
    client.sendAll("z\n");
    EXPECT_EQ(client.recvExactly(9), "line:xyz\n");
}

TEST(TcpServer, LargePayloadWithSlowReaderArrivesIntact) {
    // 16 MiB through a 256 KiB output limit: exercises partial writes, write
    // readiness, and pausing reads while output is backed up.
    TcpServerOptions options = localOptions();
    options.connection.maxBufferedOutput = 256 * kKiB;
    TcpServer server(options, echoHandler());
    server.start();

    const std::string payload = pseudoRandomBytes(16 * kMiB, 7);
    TestClient client(server.localEndpoint());
    std::thread sender([&] { client.sendAll(payload); });

    std::string received;
    received.reserve(payload.size());
    while (received.size() < payload.size()) {
        const std::string chunk = client.recvExactly(
            std::min<std::size_t>(64 * kKiB, payload.size() - received.size()), 10s);
        if (chunk.empty()) break;
        received += chunk;
        if (received.size() < 2 * kMiB) std::this_thread::sleep_for(1ms);  // slow start
    }
    sender.join();
    ASSERT_EQ(received.size(), payload.size());
    EXPECT_TRUE(received == payload);
}

TEST(TcpServer, OutputBackpressureBoundsServerMemory) {
    // A client that sends but never reads must not make the server buffer without
    // limit: once pending output exceeds the limit, the server stops reading.
    constexpr std::size_t kLimit = 256 * kKiB;
    TcpServerOptions options = localOptions();
    options.connection.maxBufferedOutput = kLimit;

    std::atomic<std::size_t> peakBuffered{0};
    ConnectionHandler h;
    h.onData = [&](const ConnectionPtr& conn, std::string& input) {
        conn->send(input);
        input.clear();
        const std::size_t now = conn->bufferedOutput();
        std::size_t prev = peakBuffered.load();
        while (now > prev && !peakBuffered.compare_exchange_weak(prev, now)) {
        }
    };
    TcpServer server(options, h);
    server.start();

    const std::string payload(32 * kMiB, 'b');
    TestClient client(server.localEndpoint());
    std::thread sender([&] { client.sendAll(payload); });  // blocks once the server pauses
    std::this_thread::sleep_for(500ms);

    // At most one read batch (4 × 16 KiB) can land after the limit is crossed.
    EXPECT_LE(peakBuffered.load(), kLimit + (64 * kKiB));
    EXPECT_GT(peakBuffered.load(), kLimit / 2) << "test didn't reach the backpressure regime";

    // Now drain everything so the sender can finish.
    const std::string received = client.recvExactly(payload.size(), 20s);
    sender.join();
    EXPECT_EQ(received.size(), payload.size());
}

TEST(TcpServer, ServesManyConcurrentClients) {
    TcpServerOptions options = localOptions();
    options.ioThreads = 4;
    TcpServer server(options, echoHandler());
    server.start();

    constexpr int kClients = 64;
    constexpr int kRoundTrips = 20;
    std::atomic<int> succeeded{0};
    std::vector<std::thread> clients;
    clients.reserve(kClients);
    for (int c = 0; c < kClients; ++c) {
        clients.emplace_back([&, c] {
            TestClient client(server.localEndpoint());
            for (int i = 0; i < kRoundTrips; ++i) {
                const std::string msg =
                    "client " + std::to_string(c) + " msg " + std::to_string(i) + ";";
                client.sendAll(msg);
                if (client.recvExactly(msg.size()) != msg) return;
            }
            ++succeeded;
        });
    }
    for (auto& t : clients) t.join();

    EXPECT_EQ(succeeded.load(), kClients);
    EXPECT_EQ(server.stats().accepted, static_cast<std::uint64_t>(kClients));
    EXPECT_TRUE(eventually([&] { return server.stats().active == 0; }));
}

TEST(TcpServer, SendFromAnotherThreadIsDelivered) {
    std::mutex m;
    ConnectionPtr captured;
    ConnectionHandler h;
    h.onOpen = [&](const ConnectionPtr& conn) {
        const std::scoped_lock lock(m);
        captured = conn;
    };
    TcpServer server(localOptions(), h);
    server.start();

    TestClient client(server.localEndpoint());
    ASSERT_TRUE(eventually([&] {
        const std::scoped_lock lock(m);
        return captured != nullptr;
    }));
    {
        const std::scoped_lock lock(m);
        captured->send("pushed from a non-I/O thread");
    }
    EXPECT_EQ(client.recvExactly(28), "pushed from a non-I/O thread");
    {
        const std::scoped_lock lock(m);
        captured.reset();
    }
}

// ---- lifecycle callbacks ----------------------------------------------------------

TEST(TcpServer, OpenAndCloseCallbacksRunExactlyOncePerConnection) {
    std::atomic<int> opened{0};
    std::atomic<int> closed{0};
    ConnectionHandler h = echoHandler();
    h.onOpen = [&](const ConnectionPtr&) { ++opened; };
    h.onClose = [&](const ConnectionPtr&) { ++closed; };
    TcpServer server(localOptions(), h);
    server.start();

    for (int i = 0; i < 10; ++i) {
        TestClient client(server.localEndpoint());
        client.sendAll("x");
        ASSERT_EQ(client.recvExactly(1), "x");
    }
    EXPECT_TRUE(eventually([&] { return closed.load() == 10; }));
    EXPECT_EQ(opened.load(), 10);
}

TEST(TcpServer, ThrowingHandlerClosesOnlyThatConnection) {
    ConnectionHandler h;
    h.onData = [](const ConnectionPtr& conn, std::string& input) {
        if (input.find("boom") != std::string::npos) throw std::runtime_error("handler failure");
        conn->send(input);
        input.clear();
    };
    TcpServer server(localOptions(), h);
    server.start();

    TestClient bad(server.localEndpoint());
    TestClient good(server.localEndpoint());
    bad.sendAll("boom");
    EXPECT_TRUE(bad.waitForClose());
    good.sendAll("still fine");
    EXPECT_EQ(good.recvExactly(10), "still fine");
}

// ---- limits and timeouts ------------------------------------------------------------

TEST(TcpServer, ConnectionsBeyondTheLimitAreRejected) {
    TcpServerOptions options = localOptions();
    options.maxConnections = 2;
    TcpServer server(options, echoHandler());
    server.start();

    TestClient a(server.localEndpoint());
    TestClient b(server.localEndpoint());
    a.sendAll("a");
    b.sendAll("b");
    ASSERT_EQ(a.recvExactly(1), "a");  // both admitted
    ASSERT_EQ(b.recvExactly(1), "b");

    TestClient c(server.localEndpoint());  // TCP handshake completes in the kernel...
    EXPECT_TRUE(c.waitForClose(2s));       // ...then the server closes it
    EXPECT_EQ(server.stats().rejected, 1U);

    a.sendAll("still served");
    EXPECT_EQ(a.recvExactly(12), "still served");
}

TEST(TcpServer, IdleConnectionsAreClosed) {
    TcpServerOptions options = localOptions();
    options.connection.idleTimeout = 150ms;
    TcpServer server(options, echoHandler());
    server.start();

    TestClient client(server.localEndpoint());
    const auto start = std::chrono::steady_clock::now();
    EXPECT_TRUE(client.waitForClose(3s));
    EXPECT_GE(std::chrono::steady_clock::now() - start, 140ms);
    EXPECT_TRUE(eventually([&] { return server.stats().active == 0; }));
}

TEST(TcpServer, ActivityKeepsAConnectionAlive) {
    TcpServerOptions options = localOptions();
    options.connection.idleTimeout = 200ms;
    TcpServer server(options, echoHandler());
    server.start();

    TestClient client(server.localEndpoint());
    for (int i = 0; i < 10; ++i) {  // 10 × 60 ms = 600 ms, well past one idle period
        client.sendAll("p");
        ASSERT_EQ(client.recvExactly(1), "p") << "closed after " << i << " pings";
        std::this_thread::sleep_for(60ms);
    }
}

TEST(TcpServer, UnconsumedInputBeyondTheLimitClosesTheConnection) {
    TcpServerOptions options = localOptions();
    options.connection.maxBufferedInput = 1024;
    ConnectionHandler h;
    h.onData = [](const ConnectionPtr&, std::string&) {};  // never consumes
    TcpServer server(options, h);
    server.start();

    TestClient client(server.localEndpoint());
    client.sendAll(std::string(8 * kKiB, 'x'));
    EXPECT_TRUE(client.waitForClose());
}

// ---- disconnects ----------------------------------------------------------------------

TEST(TcpServer, ClientResetIsCleanedUp) {
    std::atomic<int> closed{0};
    ConnectionHandler h = echoHandler();
    h.onClose = [&](const ConnectionPtr&) { ++closed; };
    TcpServer server(localOptions(), h);
    server.start();

    TestClient client(server.localEndpoint());
    client.sendAll("x");
    ASSERT_EQ(client.recvExactly(1), "x");
    client.resetAndClose();

    EXPECT_TRUE(eventually([&] { return closed.load() == 1; }));
    EXPECT_EQ(server.stats().active, 0U);
}

TEST(TcpServer, ClientHalfCloseStillReceivesTheResponse) {
    TcpServer server(localOptions(), echoHandler());
    server.start();

    TestClient client(server.localEndpoint());
    client.sendAll("last words");
    client.shutdownWrite();  // FIN after the request
    EXPECT_EQ(client.recvExactly(10), "last words");
    EXPECT_TRUE(client.waitForClose());
}

// ---- shutdown ---------------------------------------------------------------------------

TEST(TcpServer, GracefulStopFlushesPendingOutput) {
    // 32 MiB is more than the loopback socket buffers on both sides can absorb, so
    // most of it is still in the server's output buffer when stop() begins.
    const std::string response = pseudoRandomBytes(32 * kMiB, 11);
    ConnectionHandler h;
    std::atomic<bool> queued{false};
    h.onData = [&](const ConnectionPtr& conn, std::string& input) {
        input.clear();
        conn->send(response);
        queued = true;
    };
    TcpServer server(localOptions(), h);
    server.start();

    TestClient client(server.localEndpoint());
    client.sendAll("go");
    ASSERT_TRUE(eventually([&] { return queued.load(); }));

    std::thread stopper([&] { server.stop(20s); });
    std::this_thread::sleep_for(100ms);  // drain is in progress before we read anything
    const std::string received = client.recvExactly(response.size(), 20s);
    EXPECT_TRUE(client.waitForClose());  // FIN only after the last byte
    client.close();                      // completes the server's lingering close
    stopper.join();

    ASSERT_EQ(received.size(), response.size());
    EXPECT_TRUE(received == response);
}

TEST(TcpServer, StopForceClosesWhenTheDrainTimeoutExpires) {
    ConnectionHandler h;
    h.onData = [](const ConnectionPtr& conn, std::string& input) {
        input.clear();
        conn->send(std::string(32 * kMiB, 'z'));  // the client will never read this
    };
    TcpServer server(localOptions(), h);
    server.start();

    TestClient client(server.localEndpoint());
    client.setReceiveBuffer(16 * kKiB);
    client.sendAll("go");
    std::this_thread::sleep_for(50ms);

    const auto start = std::chrono::steady_clock::now();
    server.stop(200ms);
    const auto took = std::chrono::steady_clock::now() - start;
    EXPECT_GE(took, 190ms);
    EXPECT_LT(took, 3s);
    EXPECT_EQ(server.stats().active, 0U);
}

TEST(TcpServer, StopIsIdempotentAndDestructorStops) {
    {
        TcpServer server(localOptions(), echoHandler());
        server.start();
        EXPECT_TRUE(server.running());
        server.stop();
        server.stop();
        EXPECT_FALSE(server.running());
    }
    {
        TcpServer server(localOptions(), echoHandler());
        server.start();
        const TestClient client(server.localEndpoint());
        // destructor must shut down cleanly with a client still connected
    }
    SUCCEED();
}

TEST(TcpServer, StopBeforeStartIsANoOp) {
    TcpServer server(localOptions(), echoHandler());
    server.stop();
    EXPECT_FALSE(server.running());
}

TEST(TcpServer, StartTwiceThrows) {
    TcpServer server(localOptions(), echoHandler());
    server.start();
    EXPECT_THROW(server.start(), std::logic_error);
}

TEST(TcpServer, StartOnAPortInUseThrowsAndLeavesNoThreads) {
    TcpServer first(localOptions(), echoHandler());
    first.start();

    TcpServerOptions clash = localOptions();
    clash.bind = first.localEndpoint();
    TcpServer second(clash, echoHandler());
    EXPECT_THROW(second.start(), std::system_error);
    EXPECT_FALSE(second.running());
}

TEST(TcpServer, ListensOnIpv6Loopback) {
    TcpServerOptions options = localOptions();
    options.bind = {"::1", 0};
    TcpServer server(options, echoHandler());
    try {
        server.start();
    } catch (const std::system_error& e) {
        GTEST_SKIP() << "IPv6 unavailable here: " << e.what();
    }
    TestClient client(server.localEndpoint());
    client.sendAll("v6");
    EXPECT_EQ(client.recvExactly(2), "v6");
}

// ---- application flow control ------------------------------------------------------

TEST(TcpServer, PauseReadingKeepsInputAndResumeRedeliversItWithoutNewBytes) {
    // What the HTTP layer relies on for pipelining: stop consuming while a request is
    // being handled, then get the already-buffered requests offered again.
    std::atomic<int> calls{0};
    std::atomic<bool> redelivered{false};
    ConnectionHandler h;
    h.onData = [&](const ConnectionPtr& conn, std::string& input) {
        if (++calls == 1) {
            conn->pauseReading();  // leave `input` untouched
            const std::weak_ptr<Connection> weak = conn;
            conn->loop().runAfter(50ms, [weak] {
                if (auto c = weak.lock()) c->resumeReading();
            });
            return;
        }
        redelivered = input == "two requests";
        conn->send(input);
        input.clear();
    };
    TcpServer server(localOptions(), h);
    server.start();

    TestClient client(server.localEndpoint());
    client.sendAll("two requests");
    EXPECT_EQ(client.recvExactly(12, 2s), "two requests");
    EXPECT_TRUE(redelivered.load());
    EXPECT_EQ(calls.load(), 2);
}

TEST(TcpServer, PausedConnectionDoesNotReadFurtherInput) {
    std::atomic<std::size_t> seen{0};
    ConnectionHandler h;
    h.onData = [&](const ConnectionPtr& conn, std::string& input) {
        seen = input.size();
        conn->pauseReading();
    };
    TcpServerOptions o = localOptions();
    o.connection.maxBufferedInput = 64 * kKiB;
    TcpServer server(o, h);
    server.start();

    TestClient client(server.localEndpoint());
    client.sendAll("x");
    ASSERT_TRUE(eventually([&] { return seen.load() == 1; }));
    // Far more than maxBufferedInput: a connection still reading would hit the input
    // limit and close. Paused, the bytes stay in kernel buffers.
    client.sendAll(std::string(32 * kKiB, 'y'));
    std::this_thread::sleep_for(100ms);
    EXPECT_EQ(seen.load(), 1U);
    EXPECT_EQ(server.stats().active, 1U);
}

// If the per-connection transform (TLS) can't be created, that connection is dropped and
// its slot is given back: a leak here would lock the client (or everyone) out.
TEST(TcpServer, AFailingTransformDropsThatConnectionAndReleasesItsSlot) {
    TcpServerOptions options = localOptions();
    options.maxConnections = 1;
    options.maxConnectionsPerIp = 1;
    std::atomic<int> calls{0};
    options.transform = [&calls]() -> std::unique_ptr<StreamTransform> {
        if (calls.fetch_add(1) == 0) throw std::runtime_error("no TLS context");
        return nullptr;  // plain TCP from then on
    };
    TcpServer server(options, echoHandler());
    server.start();
    {
        TestClient first(server.localEndpoint());
        EXPECT_TRUE(first.waitForClose(2s));
    }
    EXPECT_TRUE(eventually([&] { return server.stats().active == 0; }));

    TestClient second(server.localEndpoint());
    second.sendAll("ok");
    EXPECT_EQ(second.recvExactly(2), "ok");
    EXPECT_EQ(server.stats().rejected, 0U);
}

}  // namespace
}  // namespace hs::net
