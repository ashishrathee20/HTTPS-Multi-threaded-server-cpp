// Linux backend for detail::Poller: level-triggered epoll plus an eventfd for wakeups.
//
// Level-triggered rather than edge-triggered: a connection that stops reading part
// way through (for fairness, or because of backpressure) is simply reported again
// on the next wait. Edge-triggered mode would require draining every socket to
// EAGAIN on every event, or risk losing wakeups.

#include "hs/networking/event_loop.hpp"

#include "networking/poller.hpp"
#include <array>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <span>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <system_error>
#include <unistd.h>

namespace hs::net::detail {

namespace {

// WatchIds start at 1, so the maximum value can never collide with one.
constexpr std::uint64_t kWakeToken = std::numeric_limits<std::uint64_t>::max();

constexpr std::uint32_t kIn = EPOLLIN;
constexpr std::uint32_t kOut = EPOLLOUT;
constexpr std::uint32_t kRdHup = EPOLLRDHUP;
constexpr std::uint32_t kHup = EPOLLHUP;
constexpr std::uint32_t kErr = EPOLLERR;

[[noreturn]] void throwErrno(int error, const char* what) {
    throw std::system_error(error, std::generic_category(), what);
}

std::uint32_t toEpoll(unsigned interest) noexcept {
    std::uint32_t mask = 0;
    if ((interest & io::kRead) != 0) mask |= kIn | kRdHup;
    if ((interest & io::kWrite) != 0) mask |= kOut;
    return mask;
}

unsigned fromEpoll(std::uint32_t mask) noexcept {
    unsigned events = 0;
    // HUP/ERR are reported in both directions so whichever I/O call runs next
    // observes the failure and closes the connection.
    if ((mask & (kIn | kRdHup | kHup | kErr)) != 0) events |= io::kRead;
    if ((mask & (kOut | kHup | kErr)) != 0) events |= io::kWrite;
    return events;
}

}  // namespace

struct Poller::State {
    int pollFd = -1;
    int wakeFd = -1;

    State() = default;
    State(const State&) = delete;
    State& operator=(const State&) = delete;
    State(State&&) = delete;
    State& operator=(State&&) = delete;
    ~State() {
        if (wakeFd >= 0) ::close(wakeFd);
        if (pollFd >= 0) ::close(pollFd);
    }
};

Poller::Poller() : state_(std::make_unique<State>()) {
    state_->pollFd = ::epoll_create1(EPOLL_CLOEXEC);
    if (state_->pollFd < 0) throwErrno(errno, "epoll_create1");

    state_->wakeFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (state_->wakeFd < 0) throwErrno(errno, "eventfd");

    epoll_event ev{};
    ev.events = kIn;
    ev.data.u64 = kWakeToken;
    if (::epoll_ctl(state_->pollFd, EPOLL_CTL_ADD, state_->wakeFd, &ev) != 0) {
        throwErrno(errno, "epoll_ctl(eventfd)");
    }
}

Poller::~Poller() = default;

void Poller::add(NativeSocket socket, std::uint64_t token, unsigned interest) {
    epoll_event ev{};
    ev.events = toEpoll(interest);
    ev.data.u64 = token;
    if (::epoll_ctl(state_->pollFd, EPOLL_CTL_ADD, socket, &ev) != 0) {
        throwErrno(errno, "epoll_ctl(ADD)");
    }
}

void Poller::modify(NativeSocket socket, std::uint64_t token, unsigned interest) {
    epoll_event ev{};
    ev.events = toEpoll(interest);
    ev.data.u64 = token;
    if (::epoll_ctl(state_->pollFd, EPOLL_CTL_MOD, socket, &ev) != 0) {
        throwErrno(errno, "epoll_ctl(MOD)");
    }
}

void Poller::remove(NativeSocket socket) noexcept {
    // Can only fail if the socket is already closed, which deregisters it anyway.
    ::epoll_ctl(state_->pollFd, EPOLL_CTL_DEL, socket, nullptr);
}

void Poller::wait(int timeoutMs, std::vector<PollEvent>& out) {
    std::array<epoll_event, 256> ready{};
    const int count =
        ::epoll_wait(state_->pollFd, ready.data(), static_cast<int>(ready.size()), timeoutMs);
    if (count < 0) {
        if (errno == EINTR) return;
        throwErrno(errno, "epoll_wait");
    }
    for (const epoll_event& ev : std::span(ready.data(), static_cast<std::size_t>(count))) {
        if (ev.data.u64 == kWakeToken) {
            std::uint64_t counter = 0;
            // Resets the eventfd counter; EAGAIN just means another wait already drained it.
            [[maybe_unused]] const auto drained = ::read(state_->wakeFd, &counter, sizeof counter);
            continue;
        }
        out.push_back(PollEvent{ev.data.u64, fromEpoll(ev.events)});
    }
}

void Poller::wakeup() noexcept {
    const std::uint64_t one = 1;
    // Only fails with EAGAIN if the counter would overflow, in which case a wakeup is already
    // pending.
    [[maybe_unused]] const auto written = ::write(state_->wakeFd, &one, sizeof one);
}

}  // namespace hs::net::detail
