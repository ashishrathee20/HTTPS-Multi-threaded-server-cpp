#pragma once

// Private: platform-specific details of accepting connections and reporting
// socket errors, so tcp_server.cpp stays portable.

#include "hs/networking/socket.hpp"

#include <string>

namespace hs::net::detail {

/// Graceful handling of descriptor exhaustion in accept().
///
/// When a POSIX process hits its descriptor limit, accept() fails with EMFILE but
/// the pending connection stays in the backlog. With level-triggered polling the
/// listener then stays readable forever, and the acceptor spins at 100% CPU.
/// Keeping one spare descriptor lets the server free it, accept the connection,
/// close it straight away (the client sees a clean close instead of a hang), and
/// take the spare back. On Windows there is no per-process descriptor limit to
/// reserve against, so shedOne() simply accepts and drops.
class DescriptorReserve {
public:
    DescriptorReserve() noexcept;
    ~DescriptorReserve();
    DescriptorReserve(const DescriptorReserve&) = delete;
    DescriptorReserve& operator=(const DescriptorReserve&) = delete;
    DescriptorReserve(DescriptorReserve&&) = delete;
    DescriptorReserve& operator=(DescriptorReserve&&) = delete;

    /// Release the spare, accept and drop one pending connection, re-acquire the spare.
    void shedOne(Socket& listener) noexcept;

private:
    [[maybe_unused]] int spare_ = -1;
};

/// True if `error` from accept() means "out of descriptors / buffers".
[[nodiscard]] bool isDescriptorExhaustion(int error) noexcept;

/// True if `error` from accept() affects only that one connection (the listener is fine).
[[nodiscard]] bool isTransientAcceptError(int error) noexcept;

/// Human-readable text for an error code returned in IoResult/AcceptResult.
[[nodiscard]] std::string describeSocketError(int error);

}  // namespace hs::net::detail
