// Minimal HTTP/1.1 server on hs::http::HttpServer. Runs on Linux and Windows.
//
//   http_hello [port=8080] [workers=0]
//   curl -i http://127.0.0.1:8080/hello?name=you
//   curl -i -d 'some data' http://127.0.0.1:8080/echo
//
// workers=0 runs handlers on the I/O threads; workers>0 uses a worker pool (and
// answers 503 when it's saturated). Ctrl+C shuts down gracefully.

#include "hs/http/server.hpp"

#include "example_support.hpp"
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <system_error>

namespace {

void handle(const hs::http::Request& req, hs::http::Response& res) {
    using hs::http::Method;
    using hs::http::StatusCode;

    if (req.path == "/hello" && (req.methodId == Method::Get || req.methodId == Method::Head)) {
        std::string name = "world";
        if (const auto query = hs::http::parseQuery(req.query)) {
            for (const auto& [key, value] : *query) {
                if (key == "name" && !value.empty()) name = value;
            }
        }
        // Plain text: the name is echoed back, so never as HTML.
        res.setHeader("Content-Type", "text/plain; charset=utf-8");
        res.setBody("hello, " + name + "\n");
        return;
    }
    if (req.path == "/echo" && req.methodId == Method::Post) {
        res.setHeader("Content-Type", "application/octet-stream");
        res.setBody(req.body);
        return;
    }
    res.setStatus(StatusCode::NotFound);
    res.setHeader("Content-Type", "text/plain; charset=utf-8");
    res.setBody("not found\n");
}

}  // namespace

int main(int argc, char** argv) {
    std::uint16_t port = 8080;
    std::size_t workers = 0;
    if ((argc > 1 && !hs::examples::parseNumber(argv[1], port)) ||
        (argc > 2 && !hs::examples::parseNumber(argv[2], workers))) {
        std::cerr << "usage: http_hello [port] [workers]\n";
        return EXIT_FAILURE;
    }
    hs::examples::prepareShutdownSignal();

    hs::http::HttpServerOptions options;
    options.tcp.bind = {"127.0.0.1", port};
    options.tcp.ioThreads = 0;  // one per core
    options.workerThreads = workers;

    hs::http::HttpServer server(options, handle);
    try {
        server.start();
    } catch (const std::system_error& e) {
        std::cerr << "error: " << e.what() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "listening on http://" << hs::net::toString(server.localEndpoint())
              << " (Ctrl+C to stop)\n"
              << std::flush;

    hs::examples::waitForShutdownSignal();
    std::cout << "\nshutting down...\n" << std::flush;
    server.stop();

    const auto s = server.stats();
    std::cout << "requests " << s.requests << ", malformed " << s.parseErrors << ", timeouts "
              << s.timeouts << ", busy " << s.rejectedBusy << ", handler errors " << s.handlerErrors
              << '\n';
    return EXIT_SUCCESS;
}
