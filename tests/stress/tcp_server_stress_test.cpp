// Stress: connection churn across several I/O threads, then shutdown under load.
// Most valuable under the tsan and asan-ubsan presets, where races and lifetime
// bugs in the connection hand-off and close paths become visible.
//
// It opens ~24 000 connections in 1.5 s. On Windows (16 384 ephemeral ports, closed
// ones held in TIME_WAIT for about two minutes), running it again within that time
// runs out of ports and it fails for lack of progress: wait, or run it once.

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

// Each byte with one bit flipped. The server answers with this rather than an echo, so
// the test can tell a real reply from a TCP self-connection: once the server has stopped,
// a client whose ephemeral source port happens to equal the server's old (also
// ephemeral) port connects to itself and reads back its own bytes. Seen once on a
// Windows CI runner, as one more "round trip" than accepted connections.
std::string flipped(std::string s) {
    for (char& c : s) c = static_cast<char>(c ^ 0x20);
    return s;
}

ConnectionHandler flipHandler() {
    ConnectionHandler h;
    h.onData = [](const ConnectionPtr& conn, std::string& input) {
        conn->send(flipped(input));  // byte by byte, so any chunking gives the same reply
        input.clear();
    };
    return h;
}

TEST(TcpServerStress, ConnectionChurnThenStopUnderLoad) {
    TcpServerOptions options;
    options.bind = {"127.0.0.1", 0};
    options.ioThreads = 4;
    options.maxConnections = 64;  // lower than peak demand: rejections are part of the test
    TcpServer server(options, flipHandler());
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
                    if (client.recvExactly(msg.size(), 2s) == flipped(msg)) ++roundTrips;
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
