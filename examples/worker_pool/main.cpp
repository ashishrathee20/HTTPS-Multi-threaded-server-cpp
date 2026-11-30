// Handlers that block (slow disk, password hashing, calls to other services) belong on
// a worker pool, so the event-loop threads keep accepting and reading meanwhile.
//
//   worker_pool [port=8080] [workers=4] [queue=64]
//   curl -i 'http://127.0.0.1:8080/slow?ms=500'
//   for i in $(seq 8); do curl -s 'http://127.0.0.1:8080/slow?ms=500' & done; wait
//       # 4 workers: the 8 requests finish in two waves (~1 s), not one by one (~4 s)
//
// The queue in front of the workers is bounded. When it's full, new requests get
// "503 Service Unavailable" with Retry-After at once, instead of queueing forever and
// timing out: overload stays visible and cheap.

#include "hs/http/server.hpp"
#include "hs/networking/endpoint.hpp"
#include "hs/routing/router.hpp"

#include "example_support.hpp"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

int main(int argc, char** argv) {
    std::uint16_t port = 8080;
    std::size_t workers = 4;
    std::size_t queue = 64;
    if ((argc > 1 && !hs::examples::parseNumber(argv[1], port)) ||
        (argc > 2 && (!hs::examples::parseNumber(argv[2], workers) || workers == 0)) ||
        (argc > 3 && (!hs::examples::parseNumber(argv[3], queue) || queue == 0))) {
        std::cerr << "usage: worker_pool [port] [workers>0] [queue>0]\n";
        return EXIT_FAILURE;
    }
    hs::examples::prepareShutdownSignal();

    hs::routing::Router router;
    // Simulated blocking work: sleeps on a worker thread, never on an I/O thread.
    router.get("/slow", [](hs::http::Request& req, hs::http::Response& res) {
        int ms = 200;
        if (req.query.starts_with("ms=") &&
            !hs::examples::parseNumber(std::string_view(req.query).substr(3), ms)) {
            ms = 200;
        }
        ms = std::clamp(ms, 0, 5000);
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        res.setHeader("Content-Type", "text/plain; charset=utf-8");
        res.setBody("slept " + std::to_string(ms) + " ms\n");
    });

    hs::http::HttpServerOptions options;
    options.tcp.bind = {"127.0.0.1", port};
    options.workerThreads = workers;      // > 0: every handler runs on the pool
    options.workerQueueCapacity = queue;  // full -> 503 + Retry-After
    hs::http::HttpServer server(options, router.handler());
    try {
        server.start();
    } catch (const std::system_error& e) {
        std::cerr << "error: " << e.what() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "listening on http://" << hs::net::toString(server.localEndpoint())
              << " (workers=" << workers << ", queue=" << queue << ")\n"
              << std::flush;

    hs::examples::waitForShutdownSignal();
    server.stop();
    const auto s = server.stats();
    std::cout << "served " << s.requests << ", refused busy (503) " << s.rejectedBusy << '\n';
    return EXIT_SUCCESS;
}
