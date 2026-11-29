#pragma once

// Test-only networking helpers. Deliberately *blocking* and written against the raw
// OS socket API (not hs::net::Socket), so they stay independent of the code under test.
// Portable across POSIX and Windows.

#include "hs/networking/endpoint.hpp"
#include "hs/networking/socket.hpp"

#include "sync.hpp"  // eventually(), Gate
#include <chrono>
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>

namespace hs::test {

using namespace std::chrono_literals;

class TestClient {
public:
    /// Connect or throw std::system_error.
    explicit TestClient(const net::Endpoint& server);
    ~TestClient();
    TestClient(const TestClient&) = delete;
    TestClient& operator=(const TestClient&) = delete;
    TestClient(TestClient&&) = delete;
    TestClient& operator=(TestClient&&) = delete;

    /// Send every byte (blocks while the server isn't reading). Throws on error.
    void sendAll(std::string_view data);

    /// Read until `n` bytes arrive, the peer closes, or `timeout` expires.
    [[nodiscard]] std::string recvExactly(std::size_t n, std::chrono::milliseconds timeout = 5s);

    /// Wait up to `timeout` and return whatever arrives (at most `maxBytes`). An empty
    /// result means timeout or peer close; `closed` (if given) says which.
    [[nodiscard]] std::string recvSome(std::size_t maxBytes, std::chrono::milliseconds timeout,
                                       bool* closed = nullptr);

    /// Wait for the server to close the connection (EOF or reset), discarding any data.
    [[nodiscard]] bool waitForClose(std::chrono::milliseconds timeout = 5s);

    /// Shrink the kernel receive buffer so a non-reading client applies backpressure quickly.
    void setReceiveBuffer(int bytes);

    void shutdownWrite();
    /// Orderly close (FIN).
    void close();
    /// Close with SO_LINGER{on, 0}: the kernel sends RST instead of FIN.
    void resetAndClose();

private:
    net::NativeSocket fd_ = net::kInvalidSocket;
};

/// Two connected, non-blocking TCP sockets over loopback (a portable socketpair()).
class SocketPair {
public:
    SocketPair();
    ~SocketPair();
    SocketPair(const SocketPair&) = delete;
    SocketPair& operator=(const SocketPair&) = delete;
    SocketPair(SocketPair&&) = delete;
    SocketPair& operator=(SocketPair&&) = delete;

    [[nodiscard]] net::NativeSocket a() const noexcept { return a_; }
    [[nodiscard]] net::NativeSocket b() const noexcept { return b_; }

    /// Send one byte from b to a (blocking until accepted by the kernel).
    void sendByteToA() const;

private:
    net::NativeSocket a_ = net::kInvalidSocket;
    net::NativeSocket b_ = net::kInvalidSocket;
};

/// True if `s` still refers to an open socket in this process.
[[nodiscard]] bool isOpenSocket(net::NativeSocket s);

/// Poll `predicate` until it returns true or `timeout` expires.
}  // namespace hs::test
