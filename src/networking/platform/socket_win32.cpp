// Windows (Winsock 2) implementation of Socket and the accept helpers.

#include "hs/networking/socket.hpp"

#include "networking/accept_helpers.hpp"
#include "networking/platform/winsock.hpp"
#include <algorithm>
#include <array>
#include <climits>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>

namespace hs::net {

static_assert(std::is_same_v<NativeSocket, SOCKET>, "NativeSocket must match Winsock's SOCKET");

namespace detail {

namespace {

struct WinsockSession {
    WinsockSession() {
        WSADATA data{};
        const int rc = ::WSAStartup(MAKEWORD(2, 2), &data);
        if (rc != 0) throw std::system_error(rc, std::system_category(), "WSAStartup");
    }
    ~WinsockSession() { ::WSACleanup(); }
    WinsockSession(const WinsockSession&) = delete;
    WinsockSession& operator=(const WinsockSession&) = delete;
    WinsockSession(WinsockSession&&) = delete;
    WinsockSession& operator=(WinsockSession&&) = delete;
};

}  // namespace

void ensureWinsock() {
    static const WinsockSession session;  // C++11 guarantees thread-safe initialisation
}

namespace {

class WinsockCategory final : public std::error_category {
public:
    [[nodiscard]] const char* name() const noexcept override { return "winsock"; }

    [[nodiscard]] std::string message(int code) const override {
        return std::system_category().message(code);
    }

    [[nodiscard]] std::error_condition default_error_condition(int code) const noexcept override {
        switch (code) {
            case WSAEADDRINUSE:
                return std::errc::address_in_use;
            case WSAEADDRNOTAVAIL:
                return std::errc::address_not_available;
            case WSAEAFNOSUPPORT:
                return std::errc::address_family_not_supported;
            case WSAEACCES:
                return std::errc::permission_denied;
            case WSAECONNABORTED:
                return std::errc::connection_aborted;
            case WSAECONNREFUSED:
                return std::errc::connection_refused;
            case WSAECONNRESET:
                return std::errc::connection_reset;
            case WSAEHOSTUNREACH:
                return std::errc::host_unreachable;
            case WSAEINTR:
                return std::errc::interrupted;
            case WSAEINVAL:
                return std::errc::invalid_argument;
            case WSAEMFILE:
                return std::errc::too_many_files_open;
            case WSAENETDOWN:
                return std::errc::network_down;
            case WSAENETUNREACH:
                return std::errc::network_unreachable;
            case WSAENOBUFS:
                return std::errc::no_buffer_space;
            case WSAENOTCONN:
                return std::errc::not_connected;
            case WSAENOTSOCK:
                return std::errc::not_a_socket;
            case WSAETIMEDOUT:
                return std::errc::timed_out;
            case WSAEWOULDBLOCK:
                return std::errc::operation_would_block;
            default:
                return {code, *this};
        }
    }
};

}  // namespace

const std::error_category& winsockCategory() noexcept {
    static const WinsockCategory category;
    return category;
}

std::system_error lastSocketError(const char* what) {
    return {::WSAGetLastError(), winsockCategory(), what};
}

}  // namespace detail

namespace {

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

bool setNonBlocking(SOCKET s) noexcept {
    u_long on = 1;
    return ::ioctlsocket(s, static_cast<long>(FIONBIO), &on) == 0;
}

// recv/send take an int length; clamp so huge spans can't overflow it.
int clampLength(std::size_t n) noexcept {
    return static_cast<int>(std::min<std::size_t>(n, INT_MAX));
}

}  // namespace

void Socket::close() noexcept {
    if (valid()) {
        ::closesocket(handle_);
        handle_ = kInvalidSocket;
    }
}

Socket Socket::listen(const Endpoint& endpoint, int backlog) {
    detail::ensureWinsock();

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
                                 std::system_category().message(rc));
    }
    const std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> guard(results, &::freeaddrinfo);

    int lastError = WSAEADDRNOTAVAIL;
    for (const addrinfo* ai = results; ai != nullptr; ai = ai->ai_next) {
        // WSA_FLAG_NO_HANDLE_INHERIT: the Windows equivalent of close-on-exec.
        Socket sock(::WSASocketW(ai->ai_family, ai->ai_socktype, ai->ai_protocol, nullptr, 0,
                                 WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT));
        if (!sock.valid() || !setNonBlocking(sock.native())) {
            lastError = ::WSAGetLastError();
            continue;
        }
        // SO_EXCLUSIVEADDRUSE, *not* SO_REUSEADDR: on Windows SO_REUSEADDR lets another
        // process bind the same port and steal connections ("port hijacking").
        const BOOL on = TRUE;
        ::setsockopt(sock.native(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                     reinterpret_cast<const char*>(&on), sizeof on);
        if (ai->ai_family == AF_INET6) {
            const DWORD off = 0;  // dual-stack
            ::setsockopt(sock.native(), IPPROTO_IPV6, IPV6_V6ONLY,
                         reinterpret_cast<const char*>(&off), sizeof off);
        }
        if (::bind(sock.native(), ai->ai_addr, static_cast<int>(ai->ai_addrlen)) != 0 ||
            ::listen(sock.native(), backlog) != 0) {
            lastError = ::WSAGetLastError();
            continue;
        }
        return sock;
    }
    throw std::system_error(lastError, detail::winsockCategory(),
                            "cannot listen on " + toString(endpoint));
}

AcceptResult Socket::accept() noexcept {
    const SOCKET s = ::accept(handle_, nullptr, nullptr);
    if (s == INVALID_SOCKET) {
        const int err = ::WSAGetLastError();
        if (err == WSAEWOULDBLOCK) return AcceptResult{Socket(), IoStatus::WouldBlock, 0};
        return AcceptResult{Socket(), IoStatus::Error, err};
    }
    Socket accepted(s);
    // Accepted sockets inherit the listener's mode, but being explicit costs nothing.
    if (!setNonBlocking(s)) return AcceptResult{Socket(), IoStatus::Error, ::WSAGetLastError()};
    return AcceptResult{std::move(accepted), IoStatus::Ok, 0};
}

IoResult Socket::read(std::span<char> buffer) noexcept {
    const int n = ::recv(handle_, buffer.data(), clampLength(buffer.size()), 0);
    if (n > 0) return IoResult{IoStatus::Ok, static_cast<std::size_t>(n), 0};
    if (n == 0) return IoResult{IoStatus::Closed, 0, 0};
    const int err = ::WSAGetLastError();
    if (err == WSAEWOULDBLOCK) return IoResult{IoStatus::WouldBlock, 0, 0};
    return IoResult{IoStatus::Error, 0, err};
}

IoResult Socket::write(std::span<const char> data) noexcept {
    // Windows has no SIGPIPE; a write to a reset connection just fails.
    const int n = ::send(handle_, data.data(), clampLength(data.size()), 0);
    if (n >= 0) return IoResult{IoStatus::Ok, static_cast<std::size_t>(n), 0};
    const int err = ::WSAGetLastError();
    if (err == WSAEWOULDBLOCK) return IoResult{IoStatus::WouldBlock, 0, 0};
    return IoResult{IoStatus::Error, 0, err};
}

void Socket::shutdownWrite() noexcept {
    ::shutdown(handle_, SD_SEND);
}

void Socket::setNoDelay(bool enabled) noexcept {
    const BOOL value = enabled ? TRUE : FALSE;
    ::setsockopt(handle_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&value),
                 sizeof value);
}

Endpoint Socket::localEndpoint() const noexcept {
    sockaddr_storage storage{};
    int len = sizeof storage;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): required by the sockets API
    if (::getsockname(handle_, reinterpret_cast<sockaddr*>(&storage), &len) != 0) return {};
    return fromSockaddr(storage);
}

Endpoint Socket::peerEndpoint() const noexcept {
    sockaddr_storage storage{};
    int len = sizeof storage;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): required by the sockets API
    if (::getpeername(handle_, reinterpret_cast<sockaddr*>(&storage), &len) != 0) return {};
    return fromSockaddr(storage);
}

// ---- accept helpers ---------------------------------------------------------------

namespace detail {

DescriptorReserve::DescriptorReserve() noexcept = default;
DescriptorReserve::~DescriptorReserve() = default;

void DescriptorReserve::shedOne(Socket& listener) noexcept {
    const AcceptResult dropped = listener.accept();  // closed when it goes out of scope
}

bool isDescriptorExhaustion(int error) noexcept {
    return error == WSAEMFILE || error == WSAENOBUFS;
}

bool isTransientAcceptError(int error) noexcept {
    switch (error) {
        case WSAECONNRESET:  // client reset before we accepted
        case WSAECONNABORTED:
        case WSAEINTR:
        case WSAENETDOWN:
        case WSAEHOSTUNREACH:
        case WSAENETUNREACH:
            return true;
        default:
            return false;
    }
}

std::string describeSocketError(int error) {
    return std::system_category().message(error);
}

}  // namespace detail

}  // namespace hs::net
