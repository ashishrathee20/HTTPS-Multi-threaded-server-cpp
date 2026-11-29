#include "test_client.hpp"

#include <algorithm>
#include <array>
#include <memory>
#include <stdexcept>
#include <system_error>
#include <thread>

// ---- tiny portability shim -------------------------------------------------------
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

namespace {
using SockLen = int;
using IoLen = int;
constexpr int kNoSignal = 0;
constexpr int kShutWrite = SD_SEND;
int lastError() {
    return ::WSAGetLastError();
}
bool interrupted(int /*err*/) {
    return false;
}
void closeSocket(hs::net::NativeSocket s) {
    ::closesocket(s);
}
int pollOne(hs::net::NativeSocket s, short events, int timeoutMs) {
    WSAPOLLFD pfd{s, events, 0};
    return ::WSAPoll(&pfd, 1, timeoutMs);
}
void setNonBlocking(hs::net::NativeSocket s) {
    u_long on = 1;
    ::ioctlsocket(s, static_cast<long>(FIONBIO), &on);
}
const std::error_category& socketCategory() {
    return std::system_category();
}
void ensureNetworking() {
    static const bool started = [] {
        WSADATA data{};
        return ::WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    if (!started) throw std::runtime_error("WSAStartup failed");
}
}  // namespace
#else
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {
using SockLen = socklen_t;
using IoLen = std::size_t;
constexpr int kNoSignal = MSG_NOSIGNAL;
constexpr int kShutWrite = SHUT_WR;
int lastError() {
    return errno;
}
bool interrupted(int err) {
    return err == EINTR;
}
void closeSocket(hs::net::NativeSocket s) {
    ::close(s);
}
int pollOne(hs::net::NativeSocket s, short events, int timeoutMs) {
    pollfd pfd{s, events, 0};
    return ::poll(&pfd, 1, timeoutMs);
}
void setNonBlocking(hs::net::NativeSocket s) {
    ::fcntl(s, F_SETFL, ::fcntl(s, F_GETFL) | O_NONBLOCK);
}
const std::error_category& socketCategory() {
    return std::generic_category();
}
void ensureNetworking() {}
}  // namespace
#endif

namespace hs::test {

namespace {

[[noreturn]] void throwLast(const char* what) {
    throw std::system_error(lastError(), socketCategory(), what);
}

bool waitReadable(net::NativeSocket fd, std::chrono::milliseconds timeout) {
    return pollOne(fd, POLLIN, static_cast<int>(timeout.count())) > 0;
}

IoLen ioLen(std::size_t n) {
    return static_cast<IoLen>(std::min<std::size_t>(n, std::size_t{1} << 30));
}

template <typename T>
const char* optval(const T& v) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): setsockopt takes const char*
    return reinterpret_cast<const char*>(&v);
}

net::NativeSocket connectTo(const net::Endpoint& server) {
    ensureNetworking();
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV;
    addrinfo* results = nullptr;
    const std::string port = std::to_string(server.port);
    if (::getaddrinfo(server.host.c_str(), port.c_str(), &hints, &results) != 0) {
        throw std::runtime_error("test client: cannot resolve " + net::toString(server));
    }
    const std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> guard(results, &::freeaddrinfo);

    const net::NativeSocket fd = ::socket(results->ai_family, SOCK_STREAM, 0);
    if (fd == net::kInvalidSocket) throwLast("socket");
    if (::connect(fd, results->ai_addr, static_cast<SockLen>(results->ai_addrlen)) != 0) {
        const int err = lastError();
        closeSocket(fd);
        throw std::system_error(err, socketCategory(), "connect");
    }
    return fd;
}

}  // namespace

// ---- TestClient ------------------------------------------------------------------------

TestClient::TestClient(const net::Endpoint& server) : fd_(connectTo(server)) {}

TestClient::~TestClient() {
    close();
}

void TestClient::sendAll(std::string_view data) {
    while (!data.empty()) {
        const auto n = ::send(fd_, data.data(), ioLen(data.size()), kNoSignal);
        if (n < 0) {
            if (interrupted(lastError())) continue;
            throwLast("send");
        }
        data.remove_prefix(static_cast<std::size_t>(n));
    }
}

std::string TestClient::recvExactly(std::size_t n, std::chrono::milliseconds timeout) {
    std::string out;
    std::array<char, 65536> buf{};
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (out.size() < n) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0 || !waitReadable(fd_, left)) break;
        const auto got = ::recv(fd_, buf.data(), ioLen(std::min(buf.size(), n - out.size())), 0);
        if (got <= 0) break;
        out.append(buf.data(), static_cast<std::size_t>(got));
    }
    return out;
}

std::string TestClient::recvSome(std::size_t maxBytes, std::chrono::milliseconds timeout,
                                 bool* closed) {
    if (closed != nullptr) *closed = false;
    if (!waitReadable(fd_, timeout)) return {};
    std::string out(std::min<std::size_t>(maxBytes, 65536), '\0');
    const auto got = ::recv(fd_, out.data(), ioLen(out.size()), 0);
    if (got <= 0) {
        if (closed != nullptr) *closed = true;
        return {};
    }
    out.resize(static_cast<std::size_t>(got));
    return out;
}

bool TestClient::waitForClose(std::chrono::milliseconds timeout) {
    std::array<char, 65536> buf{};
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0 || !waitReadable(fd_, left)) return false;
        const auto got = ::recv(fd_, buf.data(), ioLen(buf.size()), 0);
        if (got == 0) return true;                      // FIN
        if (got < 0) return !interrupted(lastError());  // RST counts as closed
    }
}

void TestClient::setReceiveBuffer(int bytes) {
    ::setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, optval(bytes), sizeof bytes);
}

void TestClient::shutdownWrite() {
    ::shutdown(fd_, kShutWrite);
}

void TestClient::close() {
    if (fd_ != net::kInvalidSocket) closeSocket(fd_);
    fd_ = net::kInvalidSocket;
}

void TestClient::resetAndClose() {
    const linger lg{1, 0};
    ::setsockopt(fd_, SOL_SOCKET, SO_LINGER, optval(lg), sizeof lg);
    close();
}

// ---- SocketPair ------------------------------------------------------------------------

SocketPair::SocketPair() {
    ensureNetworking();
    const net::NativeSocket listener = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listener == net::kInvalidSocket) throwLast("socket");

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    SockLen len = sizeof addr;
    // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast): sockets API
    if (::bind(listener, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) != 0 ||
        ::listen(listener, 1) != 0 ||
        ::getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        closeSocket(listener);
        throwLast("socket pair listener");
    }
    b_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (b_ == net::kInvalidSocket ||
        ::connect(b_, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) != 0) {
        closeSocket(listener);
        throwLast("socket pair connect");
    }
    // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
    a_ = ::accept(listener, nullptr, nullptr);
    closeSocket(listener);
    if (a_ == net::kInvalidSocket) throwLast("socket pair accept");
    setNonBlocking(a_);
}

SocketPair::~SocketPair() {
    if (a_ != net::kInvalidSocket) closeSocket(a_);
    if (b_ != net::kInvalidSocket) closeSocket(b_);
}

void SocketPair::sendByteToA() const {
    const char byte = 'x';
    if (::send(b_, &byte, 1, kNoSignal) != 1) throwLast("send");
}

// ---- misc ------------------------------------------------------------------------------

bool isOpenSocket(net::NativeSocket s) {
    int type = 0;
    SockLen len = sizeof type;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): sockets API
    return ::getsockopt(s, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&type), &len) == 0;
}

}  // namespace hs::test
