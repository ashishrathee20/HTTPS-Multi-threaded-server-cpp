#include "config.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <toml++/toml.hpp>

namespace hs::app {
namespace {

namespace fs = std::filesystem;

// "server.toml:12:5: static.root"
struct Where {
    std::string text;
};

Where where(std::string_view source, const toml::node& node, std::string_view table,
            std::string_view key) {
    const auto& begin = node.source().begin;
    return {std::string(source) + ":" + std::to_string(begin.line) + ":" +
            std::to_string(begin.column) + ": " + std::string(table) + "." + std::string(key)};
}

[[noreturn]] void fail(const Where& at, std::string_view message) {
    throw ConfigError(at.text + ": " + std::string(message));
}

std::string getString(const toml::node& n, const Where& at) {
    if (const auto v = n.value_exact<std::string>()) return *v;
    fail(at, "expected a string");
}

bool getBool(const toml::node& n, const Where& at) {
    if (const auto v = n.value_exact<bool>()) return *v;
    fail(at, "expected true or false");
}

std::int64_t getInt(const toml::node& n, const Where& at, std::int64_t min, std::int64_t max) {
    const auto v = n.value_exact<std::int64_t>();
    if (!v) fail(at, "expected an integer");
    if (*v < min || *v > max) {
        fail(at, "must be between " + std::to_string(min) + " and " + std::to_string(max));
    }
    return *v;
}

std::size_t getSize(const toml::node& n, const Where& at, std::int64_t min, std::int64_t max) {
    return static_cast<std::size_t>(getInt(n, at, min, max));
}

std::chrono::seconds getSeconds(const toml::node& n, const Where& at, std::int64_t min,
                                std::int64_t max) {
    return std::chrono::seconds(getInt(n, at, min, max));
}

double getNumber(const toml::node& n, const Where& at, double min, double max) {
    if (!n.is_number()) fail(at, "expected a number");
    const double v = n.value<double>().value_or(0);
    if (!std::isfinite(v) || v < min || v > max) {
        std::ostringstream m;
        m << "must be between " << min << " and " << max;
        fail(at, m.str());
    }
    return v;
}

// A URL path the router can take literally: "/", or "/seg/seg" with unreserved
// characters only (no parameters, wildcards, dot segments or encoding).
bool isPlainUrlPath(std::string_view path) {
    if (path.empty() || path.front() != '/') return false;
    if (path == "/") return true;
    if (path.back() == '/') return false;
    std::size_t segmentStart = 1;
    for (std::size_t i = 1; i <= path.size(); ++i) {
        if (i == path.size() || path[i] == '/') {
            const std::string_view seg = path.substr(segmentStart, i - segmentStart);
            if (seg.empty() || seg == "." || seg == "..") return false;
            segmentStart = i + 1;
            continue;
        }
        const char c = path[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~';
        if (!ok) return false;
    }
    return true;
}

std::string getUrlPath(const toml::node& n, const Where& at, bool allowEmpty) {
    std::string p = getString(n, at);
    if (allowEmpty && p.empty()) return p;
    if (p.size() > 1 && p.back() == '/') p.pop_back();  // "/files/" means "/files"
    if (!isPlainUrlPath(p)) {
        fail(at, R"(expected a path like "/" or "/files" (letters, digits, - . _ ~))");
    }
    return p;
}

monitoring::LogLevel parseLevel(std::string_view s, const Where& at) {
    if (s == "debug") return monitoring::LogLevel::Debug;
    if (s == "info") return monitoring::LogLevel::Info;
    if (s == "warn") return monitoring::LogLevel::Warn;
    if (s == "error") return monitoring::LogLevel::Error;
    fail(at, R"(expected "debug", "info", "warn" or "error")");
}

// Parsing state beyond ServerConfig: [tls] is assembled, then checked as a whole.
struct Pending {
    bool tlsEnabled = false;
    TlsConfig tls;
    bool tlsSeen = false;
};

using Setter = std::function<void(ServerConfig&, Pending&, const toml::node&, const Where&)>;
using Table = std::map<std::string, Setter, std::less<>>;

constexpr std::int64_t kMaxThreads = 1024;
constexpr std::int64_t kDay = 86'400;
constexpr std::int64_t kGiB = std::int64_t{1024} * 1024 * 1024;

const std::map<std::string, Table, std::less<>>& schema() {
    static const std::map<std::string, Table, std::less<>> tables = {
        {"server",
         {
             {"listen",
              [](ServerConfig& c, Pending&, const toml::node& n, const Where& at) {
                  try {
                      c.listen = parseListenAddress(getString(n, at));
                  } catch (const ConfigError& e) {
                      fail(at, e.what());
                  }
              }},
             {"io_threads", [](ServerConfig& c, Pending&, const toml::node& n,
                               const Where& at) { c.ioThreads = getSize(n, at, 0, kMaxThreads); }},
             {"worker_threads",
              [](ServerConfig& c, Pending&, const toml::node& n, const Where& at) {
                  c.workerThreads = getSize(n, at, 0, kMaxThreads);
              }},
             {"max_connections",
              [](ServerConfig& c, Pending&, const toml::node& n, const Where& at) {
                  c.maxConnections = getSize(n, at, 1, 1'000'000);
              }},
             {"max_connections_per_ip",
              [](ServerConfig& c, Pending&, const toml::node& n, const Where& at) {
                  c.maxConnectionsPerIp = getSize(n, at, 0, 1'000'000);
              }},
             {"idle_timeout_seconds",
              [](ServerConfig& c, Pending&, const toml::node& n, const Where& at) {
                  c.idleTimeout = getSeconds(n, at, 0, kDay);
              }},
             {"header_timeout_seconds",
              [](ServerConfig& c, Pending&, const toml::node& n, const Where& at) {
                  c.headerTimeout = getSeconds(n, at, 1, 3600);
              }},
             {"body_timeout_seconds",
              [](ServerConfig& c, Pending&, const toml::node& n, const Where& at) {
                  c.bodyTimeout = getSeconds(n, at, 1, kDay);
              }},
             {"max_body_bytes", [](ServerConfig& c, Pending&, const toml::node& n,
                                   const Where& at) { c.maxBodyBytes = getSize(n, at, 0, kGiB); }},
             {"shutdown_grace_seconds",
              [](ServerConfig& c, Pending&, const toml::node& n, const Where& at) {
                  c.shutdownGrace = getSeconds(n, at, 0, 3600);
              }},
         }},
        {"tls",
         {
             {"enabled",
              [](ServerConfig&, Pending& p, const toml::node& n, const Where& at) {
                  p.tlsEnabled = getBool(n, at);
                  p.tlsSeen = true;
              }},
             {"certificate", [](ServerConfig&, Pending& p, const toml::node& n,
                                const Where& at) { p.tls.certificate = getString(n, at); }},
             {"private_key", [](ServerConfig&, Pending& p, const toml::node& n,
                                const Where& at) { p.tls.privateKey = getString(n, at); }},
             {"require_tls13", [](ServerConfig&, Pending& p, const toml::node& n,
                                  const Where& at) { p.tls.requireTls13 = getBool(n, at); }},
         }},
        {"static",
         {
             {"root", [](ServerConfig& c, Pending&, const toml::node& n,
                         const Where& at) { c.root = getString(n, at); }},
             {"mount", [](ServerConfig& c, Pending&, const toml::node& n,
                          const Where& at) { c.mount = getUrlPath(n, at, false); }},
             {"index",
              [](ServerConfig& c, Pending&, const toml::node& n, const Where& at) {
                  c.indexFile = getString(n, at);
                  if (c.indexFile.find_first_of("/\\") != std::string::npos) {
                      fail(at, "must be a file name, not a path");
                  }
              }},
             {"directory_listing", [](ServerConfig& c, Pending&, const toml::node& n,
                                      const Where& at) { c.directoryListing = getBool(n, at); }},
             {"cache_control", [](ServerConfig& c, Pending&, const toml::node& n,
                                  const Where& at) { c.cacheControl = getString(n, at); }},
             {"cache", [](ServerConfig& c, Pending&, const toml::node& n,
                          const Where& at) { c.cache = getBool(n, at); }},
             {"cache_max_bytes",
              [](ServerConfig& c, Pending&, const toml::node& n, const Where& at) {
                  c.cacheMaxBytes = getSize(n, at, std::int64_t{1024} * 1024, 64 * kGiB);
              }},
             {"cache_max_file_bytes",
              [](ServerConfig& c, Pending&, const toml::node& n, const Where& at) {
                  c.cacheMaxFileBytes = getSize(n, at, 1, kGiB);
              }},
         }},
        {"rate_limit",
         {
             {"enabled", [](ServerConfig& c, Pending&, const toml::node& n,
                            const Where& at) { c.rateLimit = getBool(n, at); }},
             {"requests_per_second",
              [](ServerConfig& c, Pending&, const toml::node& n, const Where& at) {
                  c.rateLimitPerSecond = getNumber(n, at, 0.001, 1e6);
              }},
             {"burst", [](ServerConfig& c, Pending&, const toml::node& n,
                          const Where& at) { c.rateLimitBurst = getNumber(n, at, 1, 1e6); }},
         }},
        {"metrics",
         {
             {"enabled", [](ServerConfig& c, Pending&, const toml::node& n,
                            const Where& at) { c.metrics = getBool(n, at); }},
             {"path", [](ServerConfig& c, Pending&, const toml::node& n,
                         const Where& at) { c.metricsPath = getUrlPath(n, at, false); }},
         }},
        {"health",
         {
             {"path", [](ServerConfig& c, Pending&, const toml::node& n,
                         const Where& at) { c.healthPath = getUrlPath(n, at, true); }},
         }},
        {"log",
         {
             {"access_log", [](ServerConfig& c, Pending&, const toml::node& n,
                               const Where& at) { c.accessLog = getBool(n, at); }},
             {"level", [](ServerConfig& c, Pending&, const toml::node& n,
                          const Where& at) { c.logLevel = parseLevel(getString(n, at), at); }},
         }},
        {"headers",
         {
             {"hsts_max_age_seconds",
              [](ServerConfig& c, Pending&, const toml::node& n, const Where& at) {
                  c.hstsMaxAge = getSeconds(n, at, 0, std::int64_t{2} * 365 * kDay);
              }},
             {"content_security_policy",
              [](ServerConfig& c, Pending&, const toml::node& n, const Where& at) {
                  c.contentSecurityPolicy = getString(n, at);
              }},
         }},
    };
    return tables;
}

std::string positionOf(std::string_view source, const toml::node& n) {
    const auto& b = n.source().begin;
    return std::string(source) + ":" + std::to_string(b.line) + ":" + std::to_string(b.column);
}

}  // namespace

net::Endpoint parseListenAddress(std::string_view text) {
    const auto bad = [&](std::string_view why) {
        return ConfigError("invalid listen address \"" + std::string(text) +
                           "\": " + std::string(why) +
                           " (expected host:port, e.g. 0.0.0.0:8080 or [::]:8443)");
    };
    std::string host;
    std::string_view portText;
    if (!text.empty() && text.front() == '[') {
        const auto close = text.find(']');
        if (close == std::string_view::npos || close + 1 >= text.size() || text[close + 1] != ':') {
            throw bad("unterminated IPv6 address");
        }
        host = std::string(text.substr(1, close - 1));
        portText = text.substr(close + 2);
    } else {
        const auto colon = text.rfind(':');
        if (colon == std::string_view::npos) throw bad("missing port");
        host = std::string(text.substr(0, colon));
        if (host.find(':') != std::string::npos) throw bad("put IPv6 addresses in brackets");
        portText = text.substr(colon + 1);
    }
    if (host.empty()) throw bad("missing host");
    if (portText.empty() || portText.size() > 5 ||
        !std::ranges::all_of(portText, [](char c) { return c >= '0' && c <= '9'; })) {
        throw bad("port must be a number");
    }
    const unsigned long port = std::stoul(std::string(portText));
    if (port > 65535) throw bad("port must be at most 65535");
    return {host, static_cast<std::uint16_t>(port)};
}

ServerConfig parseConfig(std::string_view text, std::string_view source, ServerConfig base) {
    toml::table root;
    try {
        root = toml::parse(text, std::string(source));
    } catch (const toml::parse_error& e) {
        const auto& b = e.source().begin;
        throw ConfigError(std::string(source) + ":" + std::to_string(b.line) + ":" +
                          std::to_string(b.column) + ": " + std::string(e.description()));
    }

    Pending pending;
    if (base.tls) {
        pending.tlsEnabled = true;
        pending.tls = *base.tls;
    }
    const auto& tables = schema();
    for (const auto& [tableKey, tableNode] : root) {
        const std::string_view tableName = tableKey.str();
        const auto t = tables.find(tableName);
        if (t == tables.end()) {
            throw ConfigError(positionOf(source, tableNode) + ": unknown section [" +
                              std::string(tableName) + "]");
        }
        const toml::table* table = tableNode.as_table();
        if (table == nullptr) {
            throw ConfigError(positionOf(source, tableNode) + ": " + std::string(tableName) +
                              " must be a section ([" + std::string(tableName) + "])");
        }
        for (const auto& [key, node] : *table) {
            const auto setter = t->second.find(key.str());
            if (setter == t->second.end()) {
                throw ConfigError(positionOf(source, node) + ": unknown key " +
                                  std::string(tableName) + "." + std::string(key.str()));
            }
            setter->second(base, pending, node, where(source, node, tableName, key.str()));
        }
    }

    if (pending.tlsEnabled) {
        if (pending.tls.certificate.empty() || pending.tls.privateKey.empty()) {
            throw ConfigError(std::string(source) +
                              ": tls: enabled = true needs both certificate and private_key");
        }
        base.tls = pending.tls;
    } else if (pending.tlsSeen) {
        base.tls.reset();  // explicitly disabled
    }
    return base;
}

ServerConfig loadConfigFile(const fs::path& path, ServerConfig base) {
    const std::ifstream in(path, std::ios::binary);
    if (!in) throw ConfigError(path.string() + ": cannot open the configuration file");
    std::ostringstream text;
    text << in.rdbuf();
    return parseConfig(text.str(), path.string(), std::move(base));
}

void validate(const ServerConfig& c) {
    std::error_code ec;
    if (c.root.empty()) {
        throw ConfigError("static.root is required (in the config file or with --root)");
    }
    if (!fs::is_directory(c.root, ec)) {
        throw ConfigError("static.root: \"" + c.root.string() + "\" is not a directory");
    }
    if (c.tls) {
        for (const auto& [name, file] : {std::pair{"tls.certificate", c.tls->certificate},
                                         {"tls.private_key", c.tls->privateKey}}) {
            if (!std::ifstream(file, std::ios::binary)) {
                throw ConfigError(std::string(name) + ": cannot read \"" + file.string() + "\"");
            }
        }
    }
    if (c.hstsMaxAge.count() > 0 && !c.tls) {
        throw ConfigError(
            "headers.hsts_max_age_seconds needs TLS: browsers ignore HSTS over plain HTTP, and "
            "it would lock clients out of a server that has no HTTPS");
    }
    if (c.metrics && !c.healthPath.empty() && c.metricsPath == c.healthPath) {
        throw ConfigError("metrics.path and health.path must differ");
    }
    if (c.cache && c.cacheMaxFileBytes > c.cacheMaxBytes) {
        throw ConfigError("static.cache_max_file_bytes is larger than static.cache_max_bytes");
    }
}

// ---- command line ----------------------------------------------------------------------

namespace {

// Flags that take no value.
bool isSwitch(std::string_view flag) {
    return flag == "--metrics" || flag == "--no-access-log" || flag == "--directory-listing" ||
           flag == "--cache";
}

bool isValueFlag(std::string_view flag) {
    return flag == "--listen" || flag == "--root" || flag == "--io-threads" ||
           flag == "--workers" || flag == "--tls-cert" || flag == "--tls-key" ||
           flag == "--log-level";
}

std::size_t parseCount(std::string_view flag, std::string_view value, std::size_t max) {
    std::size_t n = 0;
    const bool digits = !value.empty() && value.size() <= 7 &&
                        std::ranges::all_of(value, [](char c) { return c >= '0' && c <= '9'; });
    if (digits) n = std::stoul(std::string(value));
    if (!digits || n > max) {
        throw ConfigError(std::string(flag) + ": expected a number from 0 to " +
                          std::to_string(max));
    }
    return n;
}

}  // namespace

CommandLine parseCommandLine(const std::vector<std::string_view>& args) {
    CommandLine cli;
    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view flag = args[i];
        std::optional<std::string_view> inlineValue;
        if (const auto eq = flag.find('=');
            flag.starts_with("--") && eq != std::string_view::npos) {
            inlineValue = flag.substr(eq + 1);
            flag = flag.substr(0, eq);
        }
        const auto value = [&]() -> std::string_view {
            if (inlineValue) return *inlineValue;
            if (i + 1 >= args.size()) throw ConfigError(std::string(flag) + " needs a value");
            return args[++i];
        };
        if (flag == "-h" || flag == "--help") {
            cli.help = true;
        } else if (flag == "--version") {
            cli.version = true;
        } else if (flag == "--check-config") {
            cli.checkOnly = true;
        } else if (flag == "-c" || flag == "--config") {
            cli.configFile = fs::path(value());
        } else if (isSwitch(flag)) {
            if (inlineValue) throw ConfigError(std::string(flag) + " takes no value");
            cli.overrides.emplace_back(flag, "");
        } else if (isValueFlag(flag)) {
            cli.overrides.emplace_back(flag, value());
        } else {
            throw ConfigError("unknown option " + std::string(args[i]) + " (see --help)");
        }
    }
    return cli;
}

void applyOverrides(ServerConfig& c, const CommandLine& cli) {
    for (const auto& [flag, value] : cli.overrides) {
        if (flag == "--listen") {
            c.listen = parseListenAddress(value);
        } else if (flag == "--root") {
            c.root = value;
        } else if (flag == "--io-threads") {
            c.ioThreads = parseCount(flag, value, kMaxThreads);
        } else if (flag == "--workers") {
            c.workerThreads = parseCount(flag, value, kMaxThreads);
        } else if (flag == "--tls-cert" || flag == "--tls-key") {
            if (!c.tls) c.tls = TlsConfig{};
            (flag == "--tls-cert" ? c.tls->certificate : c.tls->privateKey) = value;
        } else if (flag == "--log-level") {
            c.logLevel = parseLevel(value, {"--log-level"});
        } else if (flag == "--metrics") {
            c.metrics = true;
        } else if (flag == "--no-access-log") {
            c.accessLog = false;
        } else if (flag == "--directory-listing") {
            c.directoryListing = true;
        } else if (flag == "--cache") {
            c.cache = true;
        }
    }
    if (c.tls && (c.tls->certificate.empty() || c.tls->privateKey.empty())) {
        throw ConfigError(
            "TLS needs both a certificate and a private key (--tls-cert and --tls-key)");
    }
}

std::string usage() {
    return R"(usage: hs_server [options]

Serves the files under a directory over HTTP or HTTPS.

  -c, --config FILE        read settings from a TOML file (see server.example.toml)
      --check-config       validate the configuration, print it, and exit
      --listen HOST:PORT   address to listen on       (default 0.0.0.0:8080)
      --root DIR           directory to serve          (required)
      --io-threads N       event-loop threads, 0 = one per core (default 0)
      --workers N          handler threads, 0 = run on the I/O threads (default 0)
      --tls-cert FILE      PEM certificate chain; with --tls-key, serve HTTPS
      --tls-key FILE       PEM private key
      --metrics            expose Prometheus metrics at /metrics
      --cache              keep small files in memory
      --directory-listing  list directories that have no index.html
      --no-access-log      don't log one line per request
      --log-level LEVEL    debug, info, warn or error (default info)
      --version            print the version and exit
  -h, --help               print this help and exit

Command-line flags override the config file. Exit status: 0 on a clean shutdown,
1 on a runtime error, 2 on a bad configuration or command line.
)";
}

}  // namespace hs::app
