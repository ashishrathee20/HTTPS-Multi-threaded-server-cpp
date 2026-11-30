#pragma once

// hs_server assembled from a ServerConfig. main() and the integration tests both use
// this, so the tests exercise exactly what ships.

#include "hs/http/server.hpp"
#include "hs/monitoring/logger.hpp"
#include "hs/monitoring/metrics.hpp"
#include "hs/routing/router.hpp"

#include "config.hpp"
#include <memory>
#include <string>

namespace hs::app {

class ServerApp {
public:
    /// Validates the configuration and loads the TLS certificate; nothing listens yet.
    /// Throws ConfigError for unusable settings, security::TlsError for a certificate
    /// or key OpenSSL rejects. `logSink` empty: log to stderr.
    explicit ServerApp(ServerConfig config, monitoring::Logger::Sink logSink = {});
    ~ServerApp();  // stops if still running
    ServerApp(const ServerApp&) = delete;
    ServerApp& operator=(const ServerApp&) = delete;
    ServerApp(ServerApp&&) = delete;
    ServerApp& operator=(ServerApp&&) = delete;

    /// Binds and starts serving. Throws std::system_error if the address is taken.
    void start();
    /// Stops accepting, lets in-flight responses finish for up to shutdown_grace.
    void stop();

    [[nodiscard]] net::Endpoint localEndpoint() const;
    [[nodiscard]] const ServerConfig& config() const noexcept { return config_; }
    [[nodiscard]] monitoring::Logger& logger() noexcept { return *logger_; }

private:
    [[nodiscard]] routing::Router buildRouter();

    // Declaration order is destruction order in reverse: the server goes first, then
    // the router its handler points into, then what the middleware holds.
    ServerConfig config_;
    monitoring::Registry metrics_;
    std::shared_ptr<monitoring::Logger> logger_;
    std::unique_ptr<routing::Router> router_;
    std::unique_ptr<http::HttpServer> server_;
    bool running_ = false;
};

/// The effective settings in a few readable lines (for --check-config and startup).
[[nodiscard]] std::string describe(const ServerConfig& config);

}  // namespace hs::app
