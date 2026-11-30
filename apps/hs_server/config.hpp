#pragma once

// hs_server configuration: built-in defaults, overridden by a TOML file, overridden by
// command-line flags. See config/server.example.toml and docs/CLI.md.

#include "hs/monitoring/logger.hpp"
#include "hs/networking/endpoint.hpp"

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace hs::app {

/// A configuration that can't be used. The message says where and why, e.g.
/// "server.toml:12:1: static.root: expected a string".
class ConfigError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct TlsConfig {
    std::filesystem::path certificate;  // PEM chain, leaf first
    std::filesystem::path privateKey;   // PEM, unencrypted
    bool requireTls13 = false;

    bool operator==(const TlsConfig&) const = default;
};

struct ServerConfig {
    // [server]
    net::Endpoint listen{"0.0.0.0", 8080};
    std::size_t ioThreads = 0;      // 0: one per CPU core
    std::size_t workerThreads = 0;  // 0: handlers run on the I/O threads
    std::size_t maxConnections = 10'000;
    std::size_t maxConnectionsPerIp = 0;  // 0: no per-address limit
    std::chrono::seconds idleTimeout{60};
    std::chrono::seconds headerTimeout{10};
    std::chrono::seconds bodyTimeout{30};
    std::size_t maxBodyBytes = std::size_t{1024} * 1024;
    std::chrono::seconds shutdownGrace{10};  // drain time on SIGTERM

    // [tls]
    std::optional<TlsConfig> tls;

    // [static]
    std::filesystem::path root;  // required
    std::string mount = "/";     // URL prefix the files are served under
    std::string indexFile = "index.html";
    bool directoryListing = false;
    std::string cacheControl = "no-cache";
    bool cache = false;
    std::size_t cacheMaxBytes = std::size_t{64} * 1024 * 1024;
    std::size_t cacheMaxFileBytes = std::size_t{64} * 1024;

    // [rate_limit]
    bool rateLimit = false;
    double rateLimitPerSecond = 50;
    double rateLimitBurst = 100;

    // [metrics]
    bool metrics = false;  // off by default: it reveals traffic and load
    std::string metricsPath = "/metrics";

    // [health]
    std::string healthPath = "/healthz";  // empty: no health endpoint

    // [log]
    bool accessLog = true;
    monitoring::LogLevel logLevel = monitoring::LogLevel::Info;

    // [headers]
    std::chrono::seconds hstsMaxAge{0};  // only meaningful with TLS
    std::string contentSecurityPolicy =
        "default-src 'self'; frame-ancestors 'none'; base-uri 'self'; form-action 'self'";

    bool operator==(const ServerConfig&) const = default;
};

/// Parses TOML text over `base`. Unknown tables or keys, wrong types and
/// out-of-range values are errors; `source` names the text in messages.
[[nodiscard]] ServerConfig parseConfig(std::string_view text, std::string_view source,
                                       ServerConfig base = {});

/// Reads and parses a TOML file.
[[nodiscard]] ServerConfig loadConfigFile(const std::filesystem::path& path,
                                          ServerConfig base = {});

/// Checks what parsing can't: that the static root exists, the TLS files are
/// readable, and the settings agree with each other (e.g. HSTS needs TLS).
void validate(const ServerConfig& config);

/// "0.0.0.0:8080", "[::]:8443", "localhost:80". Throws ConfigError.
[[nodiscard]] net::Endpoint parseListenAddress(std::string_view text);

// ---- command line ----------------------------------------------------------------------

struct CommandLine {
    std::optional<std::filesystem::path> configFile;
    bool checkOnly = false;  // --check-config: validate and exit
    bool help = false;
    bool version = false;
    /// Flags other than the above, applied in order over the configuration.
    std::vector<std::pair<std::string, std::string>> overrides;
};

/// Throws ConfigError on an unknown flag or a missing value.
[[nodiscard]] CommandLine parseCommandLine(const std::vector<std::string_view>& args);

/// Applies CommandLine::overrides. Throws ConfigError on a bad value.
void applyOverrides(ServerConfig& config, const CommandLine& cli);

[[nodiscard]] std::string usage();

}  // namespace hs::app
