// Stress: connection churn across several I/O threads, then shutdown under load.
// Most valuable under the tsan and asan-ubsan presets, where races and lifetime
// bugs in the connection hand-off and close paths become visible.

#include "hs/networking/tcp_server.hpp"

#include <gtest/gtest.h>

#include "test_client.hpp"
#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace hs::net {
namespace {

ConnectionHandler echoHandler() {
    ConnectionHandler h;
    h.onData = [](const ConnectionPtr& conn, std::string& input) {
        conn->send(input);
        input.clear();
    };
    return h;
}

TEST(TcpServerStress, ConnectionChurnThenStopUnderLoad) {
    TcpServerOptions options;
    options.bind = {"127.0.0.1", 0};
    options.ioThreads = 4;
    options.maxConnections = 64;  // lower than peak demand: rejections are part of the test
    TcpServer server(options, echoHandler());
    server.start();
    const Endpoint endpoint = server.localEndpoint();

    std::atomic<bool> running{true};
    std::atomic<std::uint64_t> roundTrips{0};
    std::vector<std::thread> clients;
    clients.reserve(32);
    for (int t = 0; t < 32; ++t) {
        clients.emplace_back([&, t] {
            int iteration = 0;
            while (running.load()) {
                try {
                    test::TestClient client(endpoint);
                    const std::string msg = std::to_string(t) + ":" + std::to_string(iteration++);
                    client.sendAll(msg);
                    if (client.recvExactly(msg.size(), 2s) == msg) ++roundTrips;
                    if (iteration % 3 == 0) client.resetAndClose();  // mix in abrupt resets
                } catch (const std::exception&) {                    // NOLINT(bugprone-empty-catch)
                    // Connection refused once the server stops: expected.
                }
            }
        });
    }

    std::this_thread::sleep_for(1500ms);
    server.stop(1s);  // shut down while clients are still hammering it
    running = false;
    for (auto& c : clients) c.join();

    const auto stats = server.stats();
    EXPECT_GT(roundTrips.load(), 100U) << "server made too little progress under load";
    EXPECT_EQ(stats.active, 0U);
    EXPECT_GE(stats.accepted, roundTrips.load());
}

}  // namespace
}  // namespace hs::net
