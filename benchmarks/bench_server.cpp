// The new engine, configured for load tests. Same routes as threaded_server.cpp, so
// the two differ only in their I/O model.
//
//   hs_bench_server <port> <ioThreads> <workers> <staticDir> [cache] [metrics]
//
//   workers = 0  handlers run on the I/O threads (pure event loop)
//   workers > 0  handlers run on a pool of that many threads
//   cache        serve small files from the in-memory cache
//   metrics      add the production metrics middleware
//
// Routes: GET /plaintext ("Hello, World!") and GET /static/*path (files under staticDir).

#include "hs/http/server.hpp"
#include "hs/monitoring/metrics.hpp"
#include "hs/networking/endpoint.hpp"

#include "bench_routes.hpp"
#include "example_support.hpp"
#include <cstdlib>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <system_error>

int main(int argc, char** argv) {
    std::uint16_t port = 0;
    std::size_t ioThreads = 0;
    std::size_t workers = 0;
    bool cache = false;
    bool metrics = false;
    bool ok = argc >= 5 && hs::examples::parseNumber(argv[1], port) &&
              hs::examples::parseNumber(argv[2], ioThreads) &&
              hs::examples::parseNumber(argv[3], workers);
    for (int i = 5; ok && i < argc; ++i) {
        const std::string_view flag = argv[i];
        if (flag == "cache") {
            cache = true;
        } else if (flag == "metrics") {
            metrics = true;
        } else {
            ok = false;
        }
    }
    if (!ok) {
        std::cerr << "usage: hs_bench_server <port> <ioThreads> <workers> <staticDir> [cache] "
                     "[metrics]\n";
        return EXIT_FAILURE;
    }

    hs::examples::prepareShutdownSignal();
    hs::monitoring::Registry registry;  // outlives the router and the server
    std::optional<hs::routing::Router> built;
    try {
        built.emplace(hs::bench::makeRouter(argv[4], cache, metrics ? &registry : nullptr));
    } catch (const std::invalid_argument& e) {  // e.g. the static directory is missing
        std::cerr << "error: " << e.what() << '\n';
        return EXIT_FAILURE;
    }
    const hs::routing::Router& router = *built;

    hs::http::HttpServerOptions options;
    options.tcp.bind = {"127.0.0.1", port};
    options.tcp.ioThreads = ioThreads;
    options.tcp.maxConnections = 100'000;  // the load generator decides the concurrency
    options.workerThreads = workers;
    options.workerQueueCapacity = 65'536;  // measure throughput, not admission control

    hs::http::HttpServer server(options, router.handler());
    try {
        server.start();
    } catch (const std::system_error& e) {
        std::cerr << "error: " << e.what() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "hs_bench_server on " << hs::net::toString(server.localEndpoint())
              << " io=" << ioThreads << " workers=" << workers << (cache ? " cache" : "")
              << (metrics ? " metrics" : "") << '\n'
              << std::flush;

    hs::examples::waitForShutdownSignal();
    server.stop();
    const auto s = server.stats();
    std::cout << "requests " << s.requests << ", busy " << s.rejectedBusy << ", errors "
              << s.handlerErrors + s.parseErrors << '\n';
    return EXIT_SUCCESS;
}
