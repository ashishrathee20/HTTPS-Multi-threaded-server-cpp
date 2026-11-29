// TCP echo server built on hs::net::TcpServer. Runs on Linux and Windows.
//
//   echo_server [port=9000] [io-threads=hardware]
//   printf 'hello\n' | nc -q1 127.0.0.1 9000
//
// Ctrl+C triggers a graceful shutdown: stop accepting, flush, close.

#include "hs/networking/tcp_server.hpp"

#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <system_error>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <condition_variable>
#include <mutex>
#include <windows.h>
#else
#include <csignal>
#include <pthread.h>
#endif

namespace {

template <typename T>
bool parseNumber(std::string_view text, T& out) {
    const auto* end = text.data() + text.size();
    // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage): bounded by `end`
    const auto [ptr, ec] = std::from_chars(text.data(), end, out);
    return ec == std::errc() && ptr == end;
}

// ---- wait for Ctrl+C, platform by platform ---------------------------------------
#ifdef _WIN32
// A console control handler is a plain C callback: shared state has to be global.
// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables)
std::mutex gSignalMutex;
std::condition_variable gSignalled;
bool gStopRequested = false;
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

BOOL WINAPI onConsoleEvent(DWORD /*type*/) {
    {
        const std::scoped_lock lock(gSignalMutex);
        gStopRequested = true;
    }
    gSignalled.notify_all();
    return TRUE;  // handled: don't terminate the process before we shut down cleanly
}

void prepareShutdownSignal() {
    SetConsoleCtrlHandler(onConsoleEvent, TRUE);
}

void waitForShutdownSignal() {
    std::unique_lock lock(gSignalMutex);
    gSignalled.wait(lock, [] { return gStopRequested; });
}
#else
sigset_t gSignals;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables): set once, before
                    // threads start

// Block SIGINT/SIGTERM *before* any thread starts, so every I/O thread inherits the
// mask and the signals are only delivered to sigwait() in the main thread.
void prepareShutdownSignal() {
    sigemptyset(&gSignals);
    sigaddset(&gSignals, SIGINT);
    sigaddset(&gSignals, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &gSignals, nullptr);
}

void waitForShutdownSignal() {
    int received = 0;
    sigwait(&gSignals, &received);
}
#endif

}  // namespace

int main(int argc, char** argv) {
    std::uint16_t port = 9000;
    std::size_t threads = 0;
    if ((argc > 1 && !parseNumber(argv[1], port)) || (argc > 2 && !parseNumber(argv[2], threads))) {
        std::cerr << "usage: echo_server [port] [io-threads]\n";
        return EXIT_FAILURE;
    }
    prepareShutdownSignal();

    hs::net::TcpServerOptions options;
    options.bind = {"127.0.0.1", port};
    options.ioThreads = threads;

    hs::net::ConnectionHandler handler;
    handler.onData = [](const hs::net::ConnectionPtr& conn, std::string& input) {
        conn->send(input);
        input.clear();
    };

    hs::net::TcpServer server(options, handler);
    try {
        server.start();
    } catch (const std::system_error& e) {
        std::cerr << "error: " << e.what() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "echo server listening on " << hs::net::toString(server.localEndpoint())
              << " (Ctrl+C to stop)\n"
              << std::flush;

    waitForShutdownSignal();
    std::cout << "\nshutting down...\n" << std::flush;
    server.stop();

    const auto stats = server.stats();
    std::cout << "accepted " << stats.accepted << ", rejected " << stats.rejected << '\n';
    return EXIT_SUCCESS;
}
