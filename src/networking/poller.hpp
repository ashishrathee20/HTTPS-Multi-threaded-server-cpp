#pragma once

// Private: the OS readiness-notification backend behind EventLoop.
//
// Exactly one implementation is compiled per platform:
//   platform/epoll_poller.cpp   (Linux)
//   platform/wsapoll_poller.cpp (Windows)
// It's a concrete class chosen at build time rather than a virtual interface,
// because a binary never contains more than one backend. The OS-specific state
// sits behind a pimpl, so this header has no platform includes.

#include "hs/networking/socket.hpp"

#include <cstdint>
#include <memory>
#include <vector>

namespace hs::net::detail {

struct PollEvent {
    std::uint64_t token;  ///< value passed to add()/modify()
    unsigned events;      ///< io::kRead / io::kWrite bits
};

class Poller {
public:
    Poller();
    ~Poller();
    Poller(const Poller&) = delete;
    Poller& operator=(const Poller&) = delete;
    Poller(Poller&&) = delete;
    Poller& operator=(Poller&&) = delete;

    /// Throw std::system_error on failure.
    void add(NativeSocket socket, std::uint64_t token, unsigned interest);
    void modify(NativeSocket socket, std::uint64_t token, unsigned interest);
    void remove(NativeSocket socket) noexcept;

    /// Wait up to `timeoutMs` (-1 = forever) and append ready events to `out`.
    /// Returns early, with no events, when wakeup() is called.
    void wait(int timeoutMs, std::vector<PollEvent>& out);

    /// Interrupt a concurrent or future wait(). Thread-safe.
    void wakeup() noexcept;

private:
    struct State;
    std::unique_ptr<State> state_;
};

}  // namespace hs::net::detail
