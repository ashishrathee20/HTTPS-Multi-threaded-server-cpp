// Middleware: code that runs around every handler. Write your own, and combine it
// with the built-ins. Order matters: each one wraps everything registered after it.
//
//   middleware [port=8080] [api-key=dev-key]
//   curl -i http://127.0.0.1:8080/public                     # Server-Timing, X-Request-Id
//   curl -i http://127.0.0.1:8080/admin/stats                # 401: no key
//   curl -i -H 'X-Api-Key: dev-key' http://127.0.0.1:8080/admin/stats
//   curl -i -H 'Origin: https://app.example' http://127.0.0.1:8080/public   # CORS headers
//
// A middleware is `void(Request&, Response&, const Next&)`. It may change the request,
// call next() exactly once to run the rest, change the response afterwards, or answer
// itself without calling next() (short-circuit).

#include "hs/http/server.hpp"
#include "hs/middleware/middleware.hpp"
#include "hs/networking/endpoint.hpp"
#include "hs/routing/router.hpp"
#include "hs/security/rate_limiter.hpp"

#include "example_support.hpp"
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <system_error>

namespace {

using hs::http::Request;
using hs::http::Response;

// Adds "Server-Timing: app;dur=<ms>" so browser dev tools show the handler's time.
hs::routing::Middleware serverTiming() {
    return [](Request&, Response& res, const hs::routing::Next& next) {
        const auto start = std::chrono::steady_clock::now();
        next();  // the rest of the chain, including the handler
        const std::chrono::duration<double, std::milli> took =
            std::chrono::steady_clock::now() - start;
        res.setHeader("Server-Timing", "app;dur=" + std::to_string(took.count()));
    };
}

// Comparing secrets with == stops at the first different byte, which leaks how much of a
// guess was right through timing. This compares every byte. (With OpenSSL available,
// hs::security::constantTimeEquals does the same.)
bool sameSecret(std::string_view a, std::string_view b) {
    unsigned char diff = a.size() == b.size() ? 0 : 1;
    for (std::size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i] ^ (i < b.size() ? b[i] : 0));
    }
    return diff == 0;
}

// Requests under /admin/ need "X-Api-Key: <key>"; others pass straight through.
hs::routing::Middleware requireApiKey(std::string key) {
    return [key = std::move(key)](Request& req, Response& res, const hs::routing::Next& next) {
        if (!req.path.starts_with("/admin/")) {
            next();
            return;
        }
        if (!sameSecret(req.headers.get("x-api-key").value_or(""), key)) {
            res = Response(hs::http::StatusCode::Unauthorized, "missing or wrong X-Api-Key\n",
                           "text/plain; charset=utf-8");
            return;  // short-circuit: the handler never runs
        }
        req.setAttribute("caller", "admin");  // later middleware and handlers can read this
        next();
    };
}

}  // namespace

int main(int argc, char** argv) {
    std::uint16_t port = 8080;
    if (argc > 1 && !hs::examples::parseNumber(argv[1], port)) {
        std::cerr << "usage: middleware [port] [api-key]\n";
        return EXIT_FAILURE;
    }
    const std::string apiKey = argc > 2 ? argv[2] : "dev-key";
    hs::examples::prepareShutdownSignal();

    hs::routing::Router router;
    // Outermost first. The request ID comes first so everything after it, including
    // 401s and 429s, carries one.
    router.use(hs::middleware::requestId());
    router.use(serverTiming());
    router.use(hs::middleware::securityHeaders());
    router.use(hs::middleware::cors({.allowOrigins = {"https://app.example"}}));
    // 20 requests at once per client address, refilling 5 per second; over: 429.
    router.use(hs::middleware::rateLimit(std::make_shared<hs::security::RateLimiter>(
        hs::security::RateLimit{.capacity = 20, .refillPerSecond = 5})));
    router.use(requireApiKey(apiKey));

    router.get("/public", [](Request&, Response& res) {
        res.setHeader("Content-Type", "text/plain; charset=utf-8");
        res.setBody("anyone can read this\n");
    });
    router.get("/admin/stats", [](Request& req, Response& res) {
        res.setHeader("Content-Type", "text/plain; charset=utf-8");
        res.setBody("caller: " + std::string(req.attribute("caller").value_or("?")) + "\n");
    });

    hs::http::HttpServerOptions options;
    options.tcp.bind = {"127.0.0.1", port};
    hs::http::HttpServer server(options, router.handler());
    try {
        server.start();
    } catch (const std::system_error& e) {
        std::cerr << "error: " << e.what() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "listening on http://" << hs::net::toString(server.localEndpoint()) << '\n'
              << std::flush;

    hs::examples::waitForShutdownSignal();
    server.stop();
    return EXIT_SUCCESS;
}
