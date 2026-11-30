// Metrics and structured logs: the built-in HTTP metrics plus your own business
// metrics, served in the Prometheus text format, and one log line per request.
//
//   metrics [port=8080]
//   curl -i -X POST 'http://127.0.0.1:8080/orders?result=ok'
//   curl -i -X POST 'http://127.0.0.1:8080/orders?result=declined'
//   curl http://127.0.0.1:8080/metrics
//
// Prometheus would scrape /metrics every few seconds. Expose it only on a trusted
// network: it reveals traffic and load. Logs go to stderr as logfmt (key=value).

#include "hs/http/server.hpp"
#include "hs/middleware/middleware.hpp"
#include "hs/monitoring/logger.hpp"
#include "hs/monitoring/metrics.hpp"
#include "hs/monitoring/server_metrics.hpp"
#include "hs/networking/endpoint.hpp"
#include "hs/routing/router.hpp"

#include "example_support.hpp"
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <system_error>

int main(int argc, char** argv) {
    std::uint16_t port = 8080;
    if (argc > 1 && !hs::examples::parseNumber(argv[1], port)) {
        std::cerr << "usage: metrics [port]\n";
        return EXIT_FAILURE;
    }
    hs::examples::prepareShutdownSignal();

    // Declared first: everything below holds references into it.
    hs::monitoring::Registry registry;
    auto logger = std::make_shared<hs::monitoring::Logger>(hs::monitoring::Logger::Options{});

    // Business metrics. Label values must come from a small fixed set: a label made of
    // user input (an email, a URL) would create unbounded series and leak data.
    auto& orders = registry.counterFamily("shop_orders_total", "Orders by result", {"result"});
    auto& checkout = registry.histogram("shop_checkout_seconds", "Time to process an order",
                                        hs::monitoring::Histogram::latencyBuckets());
    std::atomic<int> openCarts{3};  // read only when Prometheus scrapes
    registry.callback("shop_open_carts", "Carts not checked out", hs::monitoring::MetricType::Gauge,
                      [&openCarts] { return static_cast<double>(openCarts.load()); });

    hs::routing::Router router;
    router.use(hs::middleware::requestId());
    router.use(hs::middleware::accessLog(logger));      // never logs the query string
    router.use(hs::middleware::httpMetrics(registry));  // requests, latency, in-flight
    router.post("/orders", [&](hs::http::Request& req, hs::http::Response& res) {
        const auto start = std::chrono::steady_clock::now();
        const bool ok = req.query != "result=declined";
        orders.with({ok ? "ok" : "declined"}).inc();
        if (ok && openCarts.load() > 0) --openCarts;
        checkout.observe(
            std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
        logger->info("order",
                     {{"result", ok ? "ok" : "declined"},
                      {"request_id", std::string(req.attribute("request_id").value_or(""))}});
        // A declined payment is a business result, not a protocol error: 200 with the outcome.
        res.setStatus(ok ? hs::http::StatusCode::Created : hs::http::StatusCode::Ok);
        res.setHeader("Content-Type", "text/plain; charset=utf-8");
        res.setBody(ok ? "order accepted\n" : "payment declined\n");
    });
    router.get("/metrics", hs::middleware::metricsHandler(registry));

    hs::http::HttpServerOptions options;
    options.tcp.bind = {"127.0.0.1", port};
    hs::http::HttpServer server(options, router.handler());
    hs::monitoring::registerServerMetrics(registry, server);  // connections, errors, queue depth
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
