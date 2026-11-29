// HTTP/1.1 server with routing and middleware. Runs on Linux and Windows.
//
//   http_hello [port=8080] [workers=0] [static-dir]
//   curl -i 'http://127.0.0.1:8080/hello?name=you'
//   curl -i http://127.0.0.1:8080/api/users/42
//   curl -i --data-binary 'some data' http://127.0.0.1:8080/echo
//   curl -i -X DELETE http://127.0.0.1:8080/hello      # 405 with Allow
//   curl -i http://127.0.0.1:8080/static/              # files from static-dir, if given
//
// workers=0 runs handlers on the I/O threads; workers>0 uses a worker pool (and
// answers 503 when it's saturated). Ctrl+C shuts down gracefully.

#include "hs/filesystem/static_files.hpp"
#include "hs/http/server.hpp"
#include "hs/middleware/middleware.hpp"
#include "hs/routing/router.hpp"
#include "hs/utils/json.hpp"

#include "example_support.hpp"
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>

namespace {

using hs::http::Request;
using hs::http::Response;

hs::routing::Router makeRouter(const char* staticDir) {
    hs::routing::Router router;
    router.use(hs::middleware::requestLogger());
    router.use(hs::middleware::securityHeaders());

    router.get("/hello", [](Request& req, Response& res) {
        std::string name = "world";
        if (const auto query = hs::http::parseQuery(req.query)) {
            for (const auto& [key, value] : *query) {
                if (key == "name" && !value.empty()) name = value;
            }
        }
        // Plain text: the name is echoed back, so never as HTML.
        res.setHeader("Content-Type", "text/plain; charset=utf-8");
        res.setBody("hello, " + name + "\n");
    });

    router.get("/api/users/:id", [](Request& req, Response& res) {
        hs::utils::JsonWriter json;
        json.beginObject().key("id").value(req.param("id").value_or("")).endObject();
        res.setJson(json.str());
    });

    router.post("/echo", [](Request& req, Response& res) {
        res.setHeader("Content-Type", "application/octet-stream");
        res.setBody(req.body);
    });

    if (staticDir != nullptr) {
        router.get("/static/*path",
                   hs::filesystem::staticFiles({.root = staticDir, .directoryListing = true}));
    }
    return router;
}

}  // namespace

int main(int argc, char** argv) {
    std::uint16_t port = 8080;
    std::size_t workers = 0;
    if ((argc > 1 && !hs::examples::parseNumber(argv[1], port)) ||
        (argc > 2 && !hs::examples::parseNumber(argv[2], workers))) {
        std::cerr << "usage: http_hello [port] [workers] [static-dir]\n";
        return EXIT_FAILURE;
    }
    hs::examples::prepareShutdownSignal();

    const char* staticDir = argc > 3 ? argv[3] : nullptr;
    std::optional<hs::routing::Router> built;
    try {
        built.emplace(makeRouter(staticDir));
    } catch (const std::invalid_argument& e) {
        std::cerr << "error: " << e.what() << '\n';
        return EXIT_FAILURE;
    }
    const hs::routing::Router& router = *built;  // must outlive the server

    hs::http::HttpServerOptions options;
    options.tcp.bind = {"127.0.0.1", port};
    options.tcp.ioThreads = 0;  // one per core
    options.workerThreads = workers;

    hs::http::HttpServer server(options, router.handler());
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
