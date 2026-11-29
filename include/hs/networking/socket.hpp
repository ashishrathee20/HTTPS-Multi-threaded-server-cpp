#pragma once

// RAII wrapper around a native TCP socket handle.
//
// This is the only public header that knows the native handle type. All
// platform-specific calls live in src/networking/platform/socket_<platform>.cpp.

#include "hs/networking/endpoint.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>

namespace hs::net {

#ifdef _WIN32
using NativeSocket = std::uintptr_t;  // SOCKET
inline constexpr NativeSocket kInvalidSocket = ~NativeSocket{0};
#else
using NativeSocket = int;
inline constexpr NativeSocket kInvalidSocket = -1;
#endif

/// Outcome of a non-blocking I/O call.
enum class IoStatus {
    Ok,          ///< `bytes` were transferred (always > 0)
    WouldBlock,  ///< nothing to do right now; wait for readiness
    Closed,      ///< orderly shutdown by the peer (read returned 0)
    Error,       ///< `error` holds errno / WSAGetLastError()
};

struct IoResult {
    IoStatus status = IoStatus::Ok;
    std::size_t bytes = 0;
    int error = 0;
};

struct AcceptResult;

/// Move-only owner of a socket handle. The destructor closes the handle.
/// All sockets created by this class are non-blocking and close-on-exec.
class Socket {
public:
    Socket() noexcept = default;
    explicit Socket(NativeSocket handle) noexcept : handle_(handle) {}
    ~Socket() { close(); }

    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    Socket(Socket&& other) noexcept : handle_(std::exchange(other.handle_, kInvalidSocket)) {}
    Socket& operator=(Socket&& other) noexcept {
        if (this != &other) {
            close();
            handle_ = std::exchange(other.handle_, kInvalidSocket);
        }
        return *this;
    }

    [[nodiscard]] bool valid() const noexcept { return handle_ != kInvalidSocket; }
    [[nodiscard]] NativeSocket native() const noexcept { return handle_; }

    /// Give up ownership without closing.
    [[nodiscard]] NativeSocket release() noexcept { return std::exchange(handle_, kInvalidSocket); }

    /// Close the handle (idempotent).
    void close() noexcept;

    /// Create a listening TCP socket bound to `endpoint`. IPv6 sockets are dual-stack.
    /// Port 0 picks an ephemeral port; read it back with localEndpoint().
    /// Throws std::system_error (bind/listen failure) or std::runtime_error (resolution).
    [[nodiscard]] static Socket listen(const Endpoint& endpoint, int backlog);

    /// Accept one pending connection from a listening socket.
    [[nodiscard]] AcceptResult accept() noexcept;

    /// Non-blocking receive / send. `write` never raises SIGPIPE.
    [[nodiscard]] IoResult read(std::span<char> buffer) noexcept;
    [[nodiscard]] IoResult write(std::span<const char> data) noexcept;

    /// Send FIN: no more data will be written; reading is still possible.
    void shutdownWrite() noexcept;

    /// Disable Nagle's algorithm (lower latency for request/response protocols).
    void setNoDelay(bool enabled) noexcept;

    /// Locally bound / remote address. Returns an empty Endpoint on failure.
    [[nodiscard]] Endpoint localEndpoint() const noexcept;
    [[nodiscard]] Endpoint peerEndpoint() const noexcept;

private:
    NativeSocket handle_ = kInvalidSocket;
};

struct AcceptResult {
    Socket socket;  ///< valid only when status == Ok
    IoStatus status = IoStatus::Ok;
    int error = 0;
};

}  // namespace hs::net
