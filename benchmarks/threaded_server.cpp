// COMPARISON BASELINE ONLY: the classic blocking thread-per-connection design that the
// event-loop engine replaces. It uses the same parser, router, handlers and serializer
// as hs_bench_server, so a difference between the two is the I/O model and nothing else.
//
//   hs_threaded_server <port> <maxThreads> <staticDir> [cache]
//
// One thread per open connection, at most maxThreads at once; connections beyond that
// are closed at accept. Deliberately not production code: no timeouts (an idle or slow
// client holds a thread forever), no TLS, and no graceful shutdown (the process exits
// on SIGINT/SIGTERM). POSIX only.

#include "hs/http/parser.hpp"
#include "hs/http/response.hpp"

#include "bench_routes.hpp"
#include "example_support.hpp"
#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <system_error>
#include <thread>
#include <unistd.h>

namespace {

using hs::http::Method;
using hs::http::Response;
using hs::http::StatusCode;

struct Counters {
    std::atomic<std::uint64_t> requests{0};
    std::atomic<std::uint64_t> rejected{0};
};

bool sendAll(int fd, std::string_view data) {
    while (!data.empty()) {
        const ssize_t n = ::send(fd, data.data(), data.size(), MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        data.remove_prefix(static_cast<std::size_t>(n));
    }
    return true;
}

bool sendBody(int fd, hs::http::BodySource& source) {
    std::array<char, std::size_t{64} * 1024> buf{};
    for (;;) {
        const std::size_t n = source.read(buf);
        if (n == 0) return true;
        if (!sendAll(fd, {buf.data(), n})) return false;
    }
}

// Serves one connection until the client closes it or asks to.
void serve(int fd, const hs::routing::Router& router, Counters& counters) {
    hs::http::Parser parser;
    std::string buffer;
    std::array<char, std::size_t{16} * 1024> chunk{};
    for (;;) {
        buffer.erase(0, parser.feed(buffer));
        if (parser.failed()) {
            const Response bad(parser.error().status, "bad request\n", "text/plain");
            (void)sendAll(fd, hs::http::serialize(bad, {.keepAlive = false}));
            break;
        }
        if (parser.complete()) {
            hs::http::Request req = parser.takeRequest();
            parser.reset();
            const bool keepAlive = req.keepAlive();
            const bool head = req.methodId == Method::Head;
            Response res;
            try {
                router.handle(req, res);
            } catch (...) {
                res = Response(StatusCode::InternalServerError, "internal error\n", "text/plain");
            }
            if (res.bodySource() && !res.bodySource()->size()) {
                std::cerr << "unknown-length bodies are not supported by this baseline\n";
                break;  // no route here produces one
            }
            counters.requests.fetch_add(1, std::memory_order_relaxed);
            const std::string date = hs::http::httpDate(std::chrono::system_clock::now());
            const std::string head_bytes =
                hs::http::serialize(res, {.headRequest = head,
                                          .keepAlive = keepAlive,
                                          .http10Client = req.version.minor == 0,
                                          .date = date});
            if (!sendAll(fd, head_bytes)) break;
            if (!head && res.bodySource() && !sendBody(fd, *res.bodySource())) break;
            if (!keepAlive || res.closeRequested()) break;
            continue;  // a pipelined request may already be buffered
        }
        const ssize_t n = ::recv(fd, chunk.data(), chunk.size(), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        buffer.append(chunk.data(), static_cast<std::size_t>(n));
    }
    ::close(fd);
}

int listenOn(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) throw std::system_error(errno, std::generic_category(), "socket");
    const int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): the sockets API
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) != 0 ||
        ::listen(fd, 4096) != 0) {
        const int err = errno;
        ::close(fd);
        throw std::system_error(err, std::generic_category(), "bind/listen");
    }
    return fd;
}

}  // namespace

int main(int argc, char** argv) {
    std::uint16_t port = 0;
    std::ptrdiff_t maxThreads = 0;
    if (argc < 4 || !hs::examples::parseNumber(argv[1], port) ||
        !hs::examples::parseNumber(argv[2], maxThreads) || maxThreads <= 0 ||
        (argc > 4 && std::string_view(argv[4]) != "cache")) {
        std::cerr << "usage: hs_threaded_server <port> <maxThreads> <staticDir> [cache]\n";
        return EXIT_FAILURE;
    }

    hs::examples::prepareShutdownSignal();
    std::optional<hs::routing::Router> built;
    try {
        built.emplace(hs::bench::makeRouter(argv[3], argc > 4));
    } catch (const std::invalid_argument& e) {  // e.g. the static directory is missing
        std::cerr << "error: " << e.what() << '\n';
        return EXIT_FAILURE;
    }
    const hs::routing::Router& router = *built;
    int listener = -1;
    try {
        listener = listenOn(port);
    } catch (const std::system_error& e) {
        std::cerr << "error: " << e.what() << '\n';
        return EXIT_FAILURE;
    }

    Counters counters;
    std::counting_semaphore<1'000'000> slots(maxThreads);
    std::thread([&] {
        for (;;) {
            const int fd = ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
            if (fd < 0) {
                if (errno == EMFILE || errno == ENFILE) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                continue;
            }
            if (!slots.try_acquire()) {
                counters.rejected.fetch_add(1, std::memory_order_relaxed);
                ::close(fd);
                continue;
            }
            const int one = 1;
            ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
            try {
                std::thread([fd, &router, &slots, &counters] {
                    serve(fd, router, counters);
                    slots.release();
                }).detach();
            } catch (const std::system_error&) {  // out of threads
                counters.rejected.fetch_add(1, std::memory_order_relaxed);
                ::close(fd);
                slots.release();
            }
        }
    }).detach();

    std::cout << "hs_threaded_server on 127.0.0.1:" << port << " maxThreads=" << maxThreads
              << (argc > 4 ? " cache" : "") << '\n'
              << std::flush;
    hs::examples::waitForShutdownSignal();
    std::cout << "requests " << counters.requests.load() << ", rejected "
              << counters.rejected.load() << '\n'
              << std::flush;
    std::_Exit(EXIT_SUCCESS);  // connection threads are still blocked in recv()
}
