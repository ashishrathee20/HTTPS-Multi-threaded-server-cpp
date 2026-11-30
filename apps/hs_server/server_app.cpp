#include "server_app.hpp"

#include "hs/filesystem/static_files.hpp"
#include "hs/middleware/middleware.hpp"
#include "hs/monitoring/server_metrics.hpp"
#include "hs/networking/endpoint.hpp"
#include "hs/security/rate_limiter.hpp"

#ifdef HS_HAS_TLS
#include "hs/security/tls.hpp"
#endif

#include <chrono>
#include <sstream>
#include <utility>

namespace hs::app {

ServerApp::ServerApp(ServerConfig config, monitoring::Logger::Sink logSink)
    : config_(std::move(config)) {
    validate(config_);
    logger_ = std::make_shared<monitoring::Logger>(
        monitoring::Logger::Options{.minLevel = config_.logLevel, .sink = std::move(logSink)});
    router_ = std::make_unique<routing::Router>(buildRouter());

    http::HttpServerOptions options;
    options.tcp.bind = config_.listen;
    options.tcp.ioThreads = config_.ioThreads;  // 0: one per core
    options.tcp.maxConnections = config_.maxConnections;
    options.tcp.maxConnectionsPerIp = config_.maxConnectionsPerIp;
    options.tcp.connection.idleTimeout =
        std::chrono::duration_cast<std::chrono::milliseconds>(config_.idleTimeout);
    options.limits.maxBodySize = config_.maxBodyBytes;
    options.workerThreads = config_.workerThreads;
    options.headerTimeout = config_.headerTimeout;
    options.bodyTimeout = config_.bodyTimeout;

    if (config_.tls) {
#ifdef HS_HAS_TLS
        const auto context =
            security::TlsContext::create({.certificateChain = config_.tls->certificate,
                                          .privateKey = config_.tls->privateKey,
                                          .requireTls13 = config_.tls->requireTls13});
        options.tcp.transform = context->factory();  // keeps the context alive
#else
        throw ConfigError("this build has no TLS support (built without OpenSSL)");
#endif
    }

    server_ = std::make_unique<http::HttpServer>(options, router_->handler());
    if (config_.metrics) monitoring::registerServerMetrics(metrics_, *server_);
}

ServerApp::~ServerApp() {
    stop();
}

routing::Router ServerApp::buildRouter() {
    routing::Router r;
    r.use(middleware::requestId());
    if (config_.accessLog) r.use(middleware::accessLog(logger_));
    if (config_.metrics) r.use(middleware::httpMetrics(metrics_));
    r.use(middleware::securityHeaders({.contentSecurityPolicy = config_.contentSecurityPolicy,
                                       .hstsMaxAge = config_.hstsMaxAge}));
    if (config_.rateLimit) {
        r.use(middleware::rateLimit(std::make_shared<security::RateLimiter>(security::RateLimit{
            .capacity = config_.rateLimitBurst, .refillPerSecond = config_.rateLimitPerSecond})));
    }

    if (!config_.healthPath.empty()) {
        r.get(config_.healthPath, [](http::Request&, http::Response& res) {
            res.setHeader("Content-Type", "text/plain; charset=utf-8");
            res.setHeader("Cache-Control", "no-store");
            res.setBody("ok\n");
        });
    }
    if (config_.metrics) r.get(config_.metricsPath, middleware::metricsHandler(metrics_));

    filesystem::StaticFilesOptions files{.root = config_.root,
                                         .indexFile = config_.indexFile,
                                         .directoryListing = config_.directoryListing,
                                         .cacheControl = config_.cacheControl};
    if (config_.cache) {
        files.cache = filesystem::makeFileCache({.maxBytes = config_.cacheMaxBytes});
        files.maxCachedFileBytes = config_.cacheMaxFileBytes;
        if (config_.metrics) {
            monitoring::registerCacheMetrics(metrics_, "hs_file_cache",
                                             [cache = files.cache] { return cache->stats(); });
        }
    }
    const std::string pattern = config_.mount == "/" ? "/*path" : config_.mount + "/*path";
    r.get(pattern, filesystem::staticFiles(files));
    return r;
}

void ServerApp::start() {
    server_->start();
    running_ = true;
    logger_->info("listening", {{"address", net::toString(server_->localEndpoint())},
                                {"tls", config_.tls ? "on" : "off"},
                                {"root", config_.root.string()},
                                {"metrics", config_.metrics ? config_.metricsPath : "off"}});
}

void ServerApp::stop() {
    if (!running_) return;
    running_ = false;
    logger_->info("shutting down",
                  {{"grace_seconds", std::to_string(config_.shutdownGrace.count())}});
    server_->stop(std::chrono::duration_cast<std::chrono::milliseconds>(config_.shutdownGrace));
    const auto s = server_->stats();
    logger_->info("stopped", {{"requests", std::to_string(s.requests)},
                              {"timeouts", std::to_string(s.timeouts)},
                              {"rejected_busy", std::to_string(s.rejectedBusy)}});
}

net::Endpoint ServerApp::localEndpoint() const {
    return server_->localEndpoint();
}

std::string describe(const ServerConfig& c) {
    std::ostringstream out;
    const auto onOff = [](bool b) { return b ? "on" : "off"; };
    out << "listen        " << (c.tls ? "https://" : "http://") << net::toString(c.listen) << '\n'
        << "root          " << c.root.string() << " (mounted at " << c.mount << ")\n"
        << "threads       io=" << c.ioThreads << (c.ioThreads == 0 ? " (one per core)" : "")
        << " workers=" << c.workerThreads << '\n'
        << "connections   max " << c.maxConnections << ", per address "
        << (c.maxConnectionsPerIp == 0 ? std::string("unlimited")
                                       : std::to_string(c.maxConnectionsPerIp))
        << '\n'
        << "tls           "
        << (c.tls ? c.tls->certificate.string() + (c.tls->requireTls13 ? " (TLS 1.3 only)" : "")
                  : std::string("off"))
        << '\n'
        << "cache         " << onOff(c.cache) << ", listing " << onOff(c.directoryListing) << '\n'
        << "rate limit    ";
    if (c.rateLimit) {
        out << c.rateLimitPerSecond << "/s per address, burst " << c.rateLimitBurst;
    } else {
        out << "off";
    }
    out << '\n'
        << "metrics       " << (c.metrics ? c.metricsPath : std::string("off")) << '\n'
        << "health        " << (c.healthPath.empty() ? std::string("off") : c.healthPath) << '\n'
        << "access log    " << onOff(c.accessLog) << '\n';
    return out.str();
}

}  // namespace hs::app
