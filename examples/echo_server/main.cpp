// TCP echo server built on hs::net::TcpServer. Runs on Linux and Windows.
//
//   echo_server [port=9000] [io-threads=hardware]
//   printf 'hello\n' | nc -q1 127.0.0.1 9000
//
// Ctrl+C triggers a graceful shutdown: stop accepting, flush, close.

#include "hs/networking/tcp_server.hpp"

#include "example_support.hpp"
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <system_error>

int main(int argc, char** argv) {
    std::uint16_t port = 9000;
    std::size_t threads = 0;
    if ((argc > 1 && !hs::examples::parseNumber(argv[1], port)) ||
        (argc > 2 && !hs::examples::parseNumber(argv[2], threads))) {
        std::cerr << "usage: echo_server [port] [io-threads]\n";
        return EXIT_FAILURE;
    }
    hs::examples::prepareShutdownSignal();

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

    hs::examples::waitForShutdownSignal();
    std::cout << "\nshutting down...\n" << std::flush;
    server.stop();

    const auto stats = server.stats();
    std::cout << "accepted " << stats.accepted << ", rejected " << stats.rejected << '\n';
    return EXIT_SUCCESS;
}
