// Event loop <-> thread pool hand-off over real loopback TCP.
//
// A tiny line protocol stands in for HTTP (which arrives in Phase 5):
//   "ping\n"    -> "pong\n"        answered inline on the I/O thread
//   "work N\n"  -> "done N\n"      run on a pool worker, which replies via Connection::send
//               -> "busy N\n"      if the pool is saturated (HTTP will send 503 here)

#include "hs/concurrency/thread_pool.hpp"
#include "hs/networking/tcp_server.hpp"

#include <gtest/gtest.h>

#include "test_client.hpp"
#include <atomic>
#include <chrono>
#include <string>

using namespace std::chrono_literals;

namespace hs {
namespace {

using concurrency::SubmitStatus;
using concurrency::ThreadPool;
using concurrency::ThreadPoolOptions;
using net::ConnectionHandler;
using net::ConnectionPtr;
using net::TcpServer;
using net::TcpServerOptions;
using test::eventually;
using test::Gate;
using test::TestClient;

TcpServerOptions localOptions() {
    TcpServerOptions o;
    o.bind = {"127.0.0.1", 0};
    o.ioThreads = 2;
    return o;
}

// Owns everything in the order the lifetime rule requires: the pool is built before
// the server (the handler refers to it) and shut down before the server stops.
class Harness {
public:
    explicit Harness(ThreadPoolOptions poolOptions)
        : pool(poolOptions), server(localOptions(), makeHandler()) {
        server.start();
    }
    ~Harness() {
        gate.open();      // never leave a worker parked
        pool.shutdown();  // 1. finish tasks while the loops still exist
        server.stop();    // 2. then stop the loops
    }
    Harness(const Harness&) = delete;
    Harness& operator=(const Harness&) = delete;
    Harness(Harness&&) = delete;
    Harness& operator=(Harness&&) = delete;

    // NOLINTBEGIN(misc-non-private-member-variables-in-classes): test fixture state
    Gate gate;                        // workers wait on this before replying
    std::atomic<int> ranOnWorker{0};  // tasks that observed isWorkerThread()
    std::atomic<int> sentWhileClosed{0};
    ThreadPool pool;
    TcpServer server;
    // NOLINTEND(misc-non-private-member-variables-in-classes)

private:
    ConnectionHandler makeHandler() {
        ConnectionHandler h;
        h.onData = [this](const ConnectionPtr& conn, std::string& input) {
            for (auto nl = input.find('\n'); nl != std::string::npos; nl = input.find('\n')) {
                const std::string line = input.substr(0, nl);
                input.erase(0, nl + 1);

                if (line == "ping") {
                    conn->send("pong\n");
                } else if (line.starts_with("work ")) {
                    const std::string tag = line.substr(5);
                    // A strong capture on purpose: it exercises sending to a connection
                    // that closed while the task waited. Real handlers should prefer
                    // weak_ptr (see thread_pool.hpp).
                    const auto status = pool.trySubmit([this, conn, tag] {
                        if (pool.isWorkerThread()) ++ranOnWorker;
                        gate.wait();
                        if (conn->isClosed()) ++sentWhileClosed;
                        conn->send("done " + tag + "\n");  // posts to conn's loop
                    });
                    if (status != SubmitStatus::Accepted) conn->send("busy " + tag + "\n");
                }
            }
        };
        return h;
    }
};

TEST(Offload, WorkerRepliesThroughTheConnectionsLoop) {
    Harness h({.threads = 2, .queueCapacity = 8});
    h.gate.open();

    TestClient client(h.server.localEndpoint());
    client.sendAll("work 1\nwork 2\n");
    const std::string replies = client.recvExactly(14);
    // Two workers: either order is legitimate.
    EXPECT_TRUE(replies == "done 1\ndone 2\n" || replies == "done 2\ndone 1\n") << replies;
    EXPECT_EQ(h.ranOnWorker.load(), 2);
    EXPECT_EQ(h.sentWhileClosed.load(), 0);  // isClosed() is false while the client is there
}

TEST(Offload, EventLoopStaysResponsiveWhileEveryWorkerIsBlocked) {
    // The reason the pool exists: slow work must not stall the I/O threads.
    Harness h({.threads = 1, .queueCapacity = 4});

    TestClient slow(h.server.localEndpoint());
    slow.sendAll("work 1\n");
    ASSERT_TRUE(eventually([&] { return h.pool.stats().busy == 1; }));

    TestClient fast(h.server.localEndpoint());
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 20; ++i) {
        fast.sendAll("ping\n");
        ASSERT_EQ(fast.recvExactly(5, 2s), "pong\n");
    }
    EXPECT_LT(std::chrono::steady_clock::now() - start, 2s);

    h.gate.open();
    EXPECT_EQ(slow.recvExactly(7), "done 1\n");
}

TEST(Offload, SaturatedPoolShedsLoadImmediately) {
    Harness h({.threads = 1, .queueCapacity = 1});

    TestClient a(h.server.localEndpoint());
    a.sendAll("work A\n");
    ASSERT_TRUE(eventually([&] { return h.pool.stats().busy == 1; }));  // A is running

    TestClient b(h.server.localEndpoint());
    b.sendAll("work B\n");
    ASSERT_TRUE(eventually([&] { return h.pool.stats().queued == 1; }));  // B is waiting

    TestClient c(h.server.localEndpoint());
    c.sendAll("work C\n");
    // No room: C is refused at once rather than queued behind A and B.
    EXPECT_EQ(c.recvExactly(7, 2s), "busy C\n");
    EXPECT_EQ(h.pool.stats().rejected, 1U);

    h.gate.open();
    EXPECT_EQ(a.recvExactly(7), "done A\n");
    EXPECT_EQ(b.recvExactly(7), "done B\n");
}

TEST(Offload, ReplyToAConnectionThatClosedMeanwhileIsDroppedSafely) {
    Harness h({.threads = 1, .queueCapacity = 4});
    {
        TestClient client(h.server.localEndpoint());
        client.sendAll("work 1\n");
        ASSERT_TRUE(eventually([&] { return h.pool.stats().busy == 1; }));
    }  // client disconnects while its task is parked in the worker
    ASSERT_TRUE(eventually([&] { return h.server.stats().active == 0; }));

    h.gate.open();
    ASSERT_TRUE(eventually([&] { return h.pool.stats().completed == 1; }));
    EXPECT_EQ(h.sentWhileClosed.load(), 1);
    EXPECT_EQ(h.pool.stats().failed, 0U);
    // Under ASan this also proves the posted send didn't touch freed memory.
}

TEST(Offload, ShuttingThePoolDownFirstDeliversEveryPendingReply) {
    Harness h({.threads = 1, .queueCapacity = 8});
    TestClient c1(h.server.localEndpoint());
    TestClient c2(h.server.localEndpoint());
    TestClient c3(h.server.localEndpoint());
    c1.sendAll("work 1\n");
    c2.sendAll("work 2\n");
    c3.sendAll("work 3\n");
    ASSERT_TRUE(eventually([&] {
        const auto s = h.pool.stats();
        return s.busy + s.queued == 3;
    }));

    h.gate.open();
    h.pool.shutdown();  // Finish: all three run; their sends are posted to live loops
    EXPECT_EQ(c1.recvExactly(7), "done 1\n");
    EXPECT_EQ(c2.recvExactly(7), "done 2\n");
    EXPECT_EQ(c3.recvExactly(7), "done 3\n");

    // After the pool is down the handler still answers, by shedding.
    c1.sendAll("work 4\n");
    EXPECT_EQ(c1.recvExactly(7), "busy 4\n");
}

}  // namespace
}  // namespace hs
