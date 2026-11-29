// POSIX implementation of Socket and DescriptorReserve.

#include "hs/networking/socket.hpp"

#include "networking/accept_helpers.hpp"
#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <system_error>
#include <unistd.h>

namespace hs::net {

namespace {

// EAGAIN and EWOULDBLOCK are the same value on Linux but not on every POSIX
// system; comparing against both directly trips -Wlogical-op where they're equal.
bool isWouldBlock(int error) noexcept {
#if EWOULDBLOCK == EAGAIN
    return error == EAGAIN;
#else
    return error == EAGAIN || error == EWOULDBLOCK;
#endif
}

Endpoint fromSockaddr(const sockaddr_storage& storage) noexcept {
    std::array<char, INET6_ADDRSTRLEN> text{};
    if (storage.ss_family == AF_INET) {
        sockaddr_in addr{};
        std::memcpy(&addr, &storage, sizeof addr);
        if (::inet_ntop(AF_INET, &addr.sin_addr, text.data(), text.size()) == nullptr) return {};
        return Endpoint{text.data(), ntohs(addr.sin_port)};
    }
    if (storage.ss_family == AF_INET6) {
        sockaddr_in6 addr{};
        std::memcpy(&addr, &storage, sizeof addr);
        if (::inet_ntop(AF_INET6, &addr.sin6_addr, text.data(), text.size()) == nullptr) return {};
        return Endpoint{text.data(), ntohs(addr.sin6_port)};
    }
    return {};
}

}  // namespace

void Socket::close() noexcept {
    if (valid()) {
        // Never retry close() on EINTR on Linux: the descriptor is already released.
        ::close(handle_);
        handle_ = kInvalidSocket;
    }
}

Socket Socket::listen(const Endpoint& endpoint, int backlog) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE | AI_NUMERICSERV;

    const std::string port = std::to_string(endpoint.port);
    addrinfo* results = nullptr;
    const int rc = ::getaddrinfo(endpoint.host.empty() ? nullptr : endpoint.host.c_str(),
                                 port.c_str(), &hints, &results);
    if (rc != 0) {
        throw std::runtime_error("cannot resolve " + toString(endpoint) + ": " +
                                 ::gai_strerror(rc));
    }
    const std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> guard(results, &::freeaddrinfo);

    int lastError = EADDRNOTAVAIL;
    for (const addrinfo* ai = results; ai != nullptr; ai = ai->ai_next) {
        Socket sock(::socket(ai->ai_family, ai->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC,
                             ai->ai_protocol));
        if (!sock.valid()) {
            lastError = errno;
            continue;
        }
        const int on = 1;
        // Allows an immediate restart while old connections sit in TIME_WAIT. On Linux
        // it does *not* let two live listeners share a port (that would be SO_REUSEPORT).
        ::setsockopt(sock.native(), SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
        if (ai->ai_family == AF_INET6) {
            const int off = 0;  // dual-stack: "::" also accepts IPv4-mapped clients
            ::setsockopt(sock.native(), IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof off);
        }
        if (::bind(sock.native(), ai->ai_addr, ai->ai_addrlen) != 0 ||
            ::listen(sock.native(), backlog) != 0) {
            lastError = errno;
            continue;
        }
        return sock;
    }
    throw std::system_error(lastError, std::generic_category(),
                            "cannot listen on " + toString(endpoint));
}

AcceptResult Socket::accept() noexcept {
    for (;;) {
        const int fd = ::accept4(handle_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd >= 0) return AcceptResult{Socket(fd), IoStatus::Ok, 0};
        const int err = errno;
        if (err == EINTR) continue;
        if (isWouldBlock(err)) return AcceptResult{Socket(), IoStatus::WouldBlock, 0};
        return AcceptResult{Socket(), IoStatus::Error, err};
    }
}

IoResult Socket::read(std::span<char> buffer) noexcept {
    for (;;) {
        const ssize_t n = ::recv(handle_, buffer.data(), buffer.size(), 0);
        if (n > 0) return IoResult{IoStatus::Ok, static_cast<std::size_t>(n), 0};
        if (n == 0) return IoResult{IoStatus::Closed, 0, 0};
        const int err = errno;
        if (err == EINTR) continue;
        if (isWouldBlock(err)) return IoResult{IoStatus::WouldBlock, 0, 0};
        return IoResult{IoStatus::Error, 0, err};
    }
}

IoResult Socket::write(std::span<const char> data) noexcept {
    for (;;) {
        // MSG_NOSIGNAL: a write to a reset connection returns EPIPE instead of killing
        // the process with SIGPIPE.
        const ssize_t n = ::send(handle_, data.data(), data.size(), MSG_NOSIGNAL);
        if (n >= 0) return IoResult{IoStatus::Ok, static_cast<std::size_t>(n), 0};
        const int err = errno;
        if (err == EINTR) continue;
        if (isWouldBlock(err)) return IoResult{IoStatus::WouldBlock, 0, 0};
        return IoResult{IoStatus::Error, 0, err};
    }
}

void Socket::shutdownWrite() noexcept {
    ::shutdown(handle_, SHUT_WR);
}

void Socket::setNoDelay(bool enabled) noexcept {
    const int value = enabled ? 1 : 0;
    ::setsockopt(handle_, IPPROTO_TCP, TCP_NODELAY, &value, sizeof value);
}

Endpoint Socket::localEndpoint() const noexcept {
    sockaddr_storage storage{};
    socklen_t len = sizeof storage;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): required by the sockets API
    if (::getsockname(handle_, reinterpret_cast<sockaddr*>(&storage), &len) != 0) return {};
    return fromSockaddr(storage);
}

Endpoint Socket::peerEndpoint() const noexcept {
    sockaddr_storage storage{};
    socklen_t len = sizeof storage;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): required by the sockets API
    if (::getpeername(handle_, reinterpret_cast<sockaddr*>(&storage), &len) != 0) return {};
    return fromSockaddr(storage);
}

// ---- DescriptorReserve -------------------------------------------------------

namespace detail {

namespace {
int openSpare() noexcept {
    return ::open("/dev/null",
                  O_RDONLY | O_CLOEXEC);  // NOLINT(cppcoreguidelines-pro-type-vararg): POSIX API
}
}  // namespace

DescriptorReserve::DescriptorReserve() noexcept : spare_(openSpare()) {}

DescriptorReserve::~DescriptorReserve() {
    if (spare_ >= 0) ::close(spare_);
}

void DescriptorReserve::shedOne(Socket& listener) noexcept {
    if (spare_ >= 0) {
        ::close(spare_);
        spare_ = -1;
    }
    {
        const AcceptResult dropped = listener.accept();  // closed when it goes out of scope
    }
    spare_ = openSpare();
}

bool isDescriptorExhaustion(int error) noexcept {
    return error == EMFILE || error == ENFILE || error == ENOBUFS || error == ENOMEM;
}

bool isTransientAcceptError(int error) noexcept {
    // Linux reports pending network errors on the new socket through accept().
    switch (error) {
        case ECONNABORTED:
        case EPROTO:
        case ENETDOWN:
        case ENOPROTOOPT:
        case EHOSTDOWN:
        case ENONET:
        case EHOSTUNREACH:
        case EOPNOTSUPP:
        case ENETUNREACH:
        case EPERM:  // firewall rules
            return true;
        default:
            return false;
    }
}

std::string describeSocketError(int error) {
    return std::generic_category().message(error);
}

}  // namespace detail

}  // namespace hs::net
