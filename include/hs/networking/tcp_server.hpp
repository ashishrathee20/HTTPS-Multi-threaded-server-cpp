#pragma once

// Multi-threaded, event-driven TCP server.
//
//   I/O thread 0 : accepts connections (and serves its share of them)
//   I/O thread k : serves the connections handed to it round-robin
//
// A connection is owned by one loop for its whole life, so per-connection
// state needs no locking. The protocol is supplied as a ConnectionHandler.

#include "hs/networking/connection.hpp"
#include "hs/networking/endpoint.hpp"
#include "hs/networking/event_loop.hpp"
#include "hs/networking/socket.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace hs::net {

namespace detail {
class DescriptorReserve;
}

struct TcpServerOptions {
    Endpoint bind{"127.0.0.1", 8080};
    int backlog = 1024;
    /// Number of event-loop threads. 0 means std::thread::hardware_concurrency().
    std::size_t ioThreads = 1;
    /// Connections beyond this are accepted and closed immediately.
    std::size_t maxConnections = 10'000;
    /// Per client address (see clientAddress()); 0 = no per-address limit. Stops one
    /// host from taking every connection slot.
    std::size_t maxConnectionsPerIp = 0;
    ConnectionLimits connection;
    /// Optional per-connection transform (TLS). Null: plain TCP.
    TransformFactory transform;
};

class TcpServer {
public:
    struct Stats {
        std::uint64_t accepted = 0;  ///< connections handed to a loop
        std::uint64_t rejected = 0;  ///< closed at accept time (limit / fd exhaustion)
        std::uint64_t active = 0;    ///< currently open
    };

    TcpServer(TcpServerOptions options, ConnectionHandler handler);
    /// Calls stop() if still running.
    ~TcpServer();
    TcpServer(const TcpServer&) = delete;
    TcpServer& operator=(const TcpServer&) = delete;
    TcpServer(TcpServer&&) = delete;
    TcpServer& operator=(TcpServer&&) = delete;

    /// Bind, listen and start the I/O threads. Returns once the server is accepting.
    /// Throws std::system_error if the address can't be bound; std::logic_error if
    /// called twice.
    void start();

    /// Graceful shutdown:
    ///   1. stop accepting,
    ///   2. let every connection flush its pending output and close,
    ///   3. after `drainTimeout`, force-close whatever is left,
    ///   4. stop and join the I/O threads.
    /// Idempotent. Must not be called from an I/O thread (throws std::logic_error).
    void stop(std::chrono::milliseconds drainTimeout = std::chrono::seconds(5));

    /// The address actually bound (useful when the configured port is 0).
    [[nodiscard]] Endpoint localEndpoint() const;
    [[nodiscard]] Stats stats() const noexcept;
    [[nodiscard]] bool running() const noexcept { return state_.load() == State::Running; }

private:
    struct Worker;
    enum class State { Idle, Running, Stopped };

    void onAcceptable();
    void adopt(Worker& worker, Socket socket, const Endpoint& peer, const std::string& address);
    void releaseAddress(const std::string& address);
    void shutdownWorkers() noexcept;

    const TcpServerOptions options_;
    const std::shared_ptr<const ConnectionHandler> handler_;

    std::mutex lifecycleMutex_;  // serialises start()/stop()
    std::atomic<State> state_{State::Idle};

    Socket listener_;  // owned by worker 0's loop once running
    EventLoop::WatchId listenWatch_ = 0;
    Endpoint localEndpoint_;
    std::unique_ptr<detail::DescriptorReserve> reserve_;
    std::vector<std::unique_ptr<Worker>> workers_;
    std::size_t nextWorker_ = 0;  // acceptor loop only

    std::atomic<std::uint64_t> nextConnectionId_{1};
    std::atomic<std::uint64_t> accepted_{0};
    std::atomic<std::uint64_t> rejected_{0};
    std::mutex perIpMutex_;
    std::unordered_map<std::string, std::size_t> perIp_;  // open connections per address
    std::atomic<std::uint64_t> active_{0};
};

}  // namespace hs::net
