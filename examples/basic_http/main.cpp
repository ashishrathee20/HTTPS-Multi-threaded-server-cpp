// The smallest useful server: a router, two routes, start, wait for Ctrl+C, stop.
//
//   basic_http [port=8080]
//   curl -i http://127.0.0.1:8080/
//   curl -i http://127.0.0.1:8080/greet/Ada
//   curl -i -X POST http://127.0.0.1:8080/      # 405 Method Not Allowed, with Allow
//
// Handlers run on the event-loop threads here (the default), so they must not block;
// see worker_pool for handlers that do.

#include "hs/http/server.hpp"
#include "hs/networking/endpoint.hpp"
#include "hs/routing/router.hpp"

#include "example_support.hpp"
#include <cstdlib>
#include <iostream>
#include <string>
#include <system_error>

int main(int argc, char** argv) {
    std::uint16_t port = 8080;
    if (argc > 1 && !hs::examples::parseNumber(argv[1], port)) {
        std::cerr << "usage: basic_http [port]\n";
        return EXIT_FAILURE;
    }
    hs::examples::prepareShutdownSignal();  // before any thread starts

    hs::routing::Router router;
    router.get("/", [](hs::http::Request&, hs::http::Response& res) {
        res.setHeader("Content-Type", "text/plain; charset=utf-8");
        res.setBody("Hello, world!\n");
    });
    // ":name" captures one path segment, already percent-decoded.
    router.get("/greet/:name", [](hs::http::Request& req, hs::http::Response& res) {
        res.setHeader("Content-Type",
                      "text/plain; charset=utf-8");  // plain text: no HTML injection
        res.setBody("Hello, " + std::string(req.param("name").value_or("stranger")) + "!\n");
    });

    hs::http::HttpServerOptions options;
    options.tcp.bind = {"127.0.0.1", port};  // loopback only; "0.0.0.0" to accept from the network
    hs::http::HttpServer server(options, router.handler());  // the router must outlive the server
    try {
        server.start();
    } catch (const std::system_error& e) {
        std::cerr << "error: " << e.what() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "listening on http://" << hs::net::toString(server.localEndpoint()) << '\n'
              << std::flush;

    hs::examples::waitForShutdownSignal();
    server.stop();  // stop accepting, let in-flight responses finish
    return EXIT_SUCCESS;
}
