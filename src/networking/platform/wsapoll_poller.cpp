// Windows backend for detail::Poller: WSAPoll plus a self-connected UDP socket for wakeups.
//
// Scalability note: like poll(), WSAPoll scans every registered socket on each
// call, so the cost is O(n) per wakeup. That's fine for hundreds or a few thousand
// connections. High-connection-count Windows deployments need IOCP, which is on the
// roadmap as a separate backend. The memory-BIO TLS design keeps that possible.
//
// Historic caveat: before Windows 10 2004, WSAPoll didn't report a failed
// *outbound* connect(). This server never connects out, so it doesn't apply.

#include "hs/networking/event_loop.hpp"

#include "networking/platform/winsock.hpp"
#include "networking/poller.hpp"
#include <array>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace hs::net::detail {

namespace {

// WSAPoll rejects POLLPRI/POLLRDBAND in `events`, so use the *NORM flags only.
SHORT toEvents(unsigned interest) noexcept {
    SHORT events = 0;
    if ((interest & io::kRead) != 0) events = static_cast<SHORT>(events | POLLRDNORM);
    if ((interest & io::kWrite) != 0) events = static_cast<SHORT>(events | POLLWRNORM);
    return events;
}

unsigned fromRevents(SHORT revents) noexcept {
    unsigned events = 0;
    if ((revents & (POLLRDNORM | POLLHUP | POLLERR | POLLNVAL)) != 0) events |= io::kRead;
    if ((revents & (POLLWRNORM | POLLHUP | POLLERR)) != 0) events |= io::kWrite;
    return events;
}

}  // namespace

struct Poller::State {
    // Slot 0 is always the wake socket. Parallel arrays keep `fds` contiguous for WSAPoll.
    std::vector<WSAPOLLFD> fds;
    std::vector<std::uint64_t> tokens;
    std::unordered_map<SOCKET, std::size_t> slotOf;
    SOCKET wake = INVALID_SOCKET;

    State() = default;
    State(const State&) = delete;
    State& operator=(const State&) = delete;
    State(State&&) = delete;
    State& operator=(State&&) = delete;
    ~State() {
        if (wake != INVALID_SOCKET) ::closesocket(wake);
    }
};

Poller::Poller() : state_(std::make_unique<State>()) {
    ensureWinsock();

    // A UDP socket bound to an ephemeral loopback port and connected to itself:
    // wakeup() sends one datagram to it, wait() sees it readable and drains it.
    //
    // WSA_FLAG_OVERLAPPED is essential. Without it the socket is a *synchronous*
    // handle, and Windows serialises I/O on synchronous handles: wakeup()'s send()
    // from another thread would block behind the WSAPoll() already waiting on this
    // same socket, so the wakeup could never arrive. (socket() sets the flag
    // implicitly; WSASocketW() doesn't.) Found with a standalone probe.
    SOCKET s = ::WSASocketW(AF_INET, SOCK_DGRAM, IPPROTO_UDP, nullptr, 0,
                            WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (s == INVALID_SOCKET) throw lastSocketError("wake socket");
    state_->wake = s;

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    int len = sizeof addr;
    u_long nonBlocking = 1;
    // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast): sockets API
    if (::bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) != 0 ||
        ::getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len) != 0 ||
        ::connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) != 0 ||
        ::ioctlsocket(s, static_cast<long>(FIONBIO), &nonBlocking) != 0) {
        throw lastSocketError("wake socket setup");
    }
    // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)

    state_->fds.push_back(WSAPOLLFD{s, POLLRDNORM, 0});
    state_->tokens.push_back(0);
}

Poller::~Poller() = default;

void Poller::add(NativeSocket socket, std::uint64_t token, unsigned interest) {
    if (state_->slotOf.contains(socket)) {
        throw std::system_error(WSAEINVAL, std::system_category(),
                                "WSAPoll add: already registered");
    }
    state_->slotOf.emplace(socket, state_->fds.size());
    state_->fds.push_back(WSAPOLLFD{socket, toEvents(interest), 0});
    state_->tokens.push_back(token);
}

void Poller::modify(NativeSocket socket, std::uint64_t token, unsigned interest) {
    const auto it = state_->slotOf.find(socket);
    if (it == state_->slotOf.end()) {
        throw std::system_error(WSAENOTSOCK, std::system_category(),
                                "WSAPoll modify: not registered");
    }
    state_->fds[it->second].events = toEvents(interest);
    state_->tokens[it->second] = token;
}

void Poller::remove(NativeSocket socket) noexcept {
    const auto it = state_->slotOf.find(socket);
    if (it == state_->slotOf.end()) return;
    // Swap-and-pop keeps the array dense: O(1), and no invalid entries for WSAPoll to trip on.
    const std::size_t slot = it->second;
    const std::size_t last = state_->fds.size() - 1;
    if (slot != last) {
        state_->fds[slot] = state_->fds[last];
        state_->tokens[slot] = state_->tokens[last];
        state_->slotOf[state_->fds[slot].fd] = slot;
    }
    state_->fds.pop_back();
    state_->tokens.pop_back();
    state_->slotOf.erase(it);
}

void Poller::wait(int timeoutMs, std::vector<PollEvent>& out) {
    for (WSAPOLLFD& pfd : state_->fds) pfd.revents = 0;
    const int count =
        ::WSAPoll(state_->fds.data(), static_cast<ULONG>(state_->fds.size()), timeoutMs);
    if (count == SOCKET_ERROR) {
        if (::WSAGetLastError() != WSAENOTSOCK) throw lastSocketError("WSAPoll");
        // A registered socket was closed without being removed first, which breaks the
        // "socket must outlive its watch" contract. epoll silently drops closed
        // descriptors, but WSAPoll fails the *whole* call, which would take down every
        // connection on this loop. Degrade like epoll instead: report each dead entry
        // to its owner as an error (its next I/O call fails and it closes) and drop it.
        for (std::size_t i = state_->fds.size(); i-- > 1;) {
            int type = 0;
            int len = sizeof type;
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): sockets API
            if (::getsockopt(state_->fds[i].fd, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&type),
                             &len) != 0) {
                out.push_back(PollEvent{state_->tokens[i], io::kRead | io::kWrite});
                remove(state_->fds[i].fd);
            }
        }
        return;
    }
    if (count == 0) return;

    if (state_->fds[0].revents != 0) {
        std::array<char, 64> sink{};
        while (::recv(state_->wake, sink.data(), static_cast<int>(sink.size()), 0) > 0) {
        }
    }
    std::vector<SOCKET> invalid;
    for (std::size_t i = 1; i < state_->fds.size(); ++i) {
        const SHORT revents = state_->fds[i].revents;
        if (revents == 0) continue;
        out.push_back(PollEvent{state_->tokens[i], fromRevents(revents)});
        // POLLNVAL: the socket was closed while registered. Report it once (above) and
        // drop it, as epoll does, instead of reporting it on every wait forever.
        if ((revents & POLLNVAL) != 0) invalid.push_back(state_->fds[i].fd);
    }
    for (const SOCKET s : invalid) remove(s);
}

void Poller::wakeup() noexcept {
    const char byte = 1;
    // WSAEWOULDBLOCK means the buffer is full of earlier wakeups: one is already pending.
    ::send(state_->wake, &byte, 1, 0);
}

}  // namespace hs::net::detail
