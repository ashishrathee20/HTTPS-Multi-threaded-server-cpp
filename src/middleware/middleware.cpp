#include "hs/middleware/middleware.hpp"

#include "hs/http/status.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <iostream>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace hs::middleware {

using http::Request;
using http::Response;
using http::StatusCode;

namespace {

std::string join(const std::vector<std::string>& items) {
    std::string out;
    for (const auto& item : items) {
        if (!out.empty()) out += ", ";
        out += item;
    }
    return out;
}

void setIfAbsent(Response& res, std::string_view name, std::string_view value) {
    if (!value.empty() && !res.headers().contains(name)) res.setHeader(name, value);
}

void addVaryOrigin(Response& res) {
    const auto existing = res.headers().get("vary");
    if (!existing) {
        res.setHeader("Vary", "Origin");
    } else if (!res.headers().hasToken("vary", "origin")) {
        res.setHeader("Vary", std::string(*existing) + ", Origin");
    }
}

}  // namespace

// ---- security headers ----------------------------------------------------------------

routing::Middleware securityHeaders(SecurityHeadersOptions options) {
    std::string hsts;
    if (options.hstsMaxAge.count() > 0) {
        hsts = "max-age=" + std::to_string(options.hstsMaxAge.count());
        if (options.hstsIncludeSubdomains) hsts += "; includeSubDomains";
    }
    return [options = std::move(options), hsts = std::move(hsts)](Request&, Response& res,
                                                                  const routing::Next& next) {
        next();
        setIfAbsent(res, "X-Content-Type-Options", "nosniff");
        setIfAbsent(res, "Content-Security-Policy", options.contentSecurityPolicy);
        setIfAbsent(res, "Referrer-Policy", options.referrerPolicy);
        setIfAbsent(res, "Cross-Origin-Opener-Policy", "same-origin");
        if (options.denyFraming) setIfAbsent(res, "X-Frame-Options", "DENY");
        setIfAbsent(res, "Strict-Transport-Security", hsts);
    };
}

// ---- CORS ---------------------------------------------------------------------------

routing::Middleware cors(CorsOptions options) {
    if (options.allowOrigins.empty()) throw std::invalid_argument("cors: no allowed origins");
    const bool anyOrigin =
        std::ranges::find(options.allowOrigins, "*") != options.allowOrigins.end();
    if (anyOrigin && options.allowCredentials) {
        throw std::invalid_argument("cors: credentials cannot be combined with origin \"*\"");
    }

    struct Config {
        CorsOptions options;
        bool anyOrigin;
        std::string methods;
        std::string headers;
        std::string expose;
    };
    auto cfg = std::make_shared<const Config>(Config{.options = options,
                                                     .anyOrigin = anyOrigin,
                                                     .methods = join(options.allowMethods),
                                                     .headers = join(options.allowHeaders),
                                                     .expose = join(options.exposeHeaders)});

    return [cfg](Request& req, Response& res, const routing::Next& next) {
        const auto origin = req.headers.get("origin");
        if (!origin) {
            next();
            return;
        }
        const bool allowed =
            cfg->anyOrigin || std::ranges::find(cfg->options.allowOrigins, *origin) !=
                                  cfg->options.allowOrigins.end();
        // A wildcard answer is only possible without credentials; otherwise echo the
        // origin and mark the response as varying by it, so caches don't mix them up.
        const auto applyOrigin = [&] {
            if (cfg->anyOrigin && !cfg->options.allowCredentials) {
                res.setHeader("Access-Control-Allow-Origin", "*");
            } else {
                res.setHeader("Access-Control-Allow-Origin", *origin);
                addVaryOrigin(res);
            }
            if (cfg->options.allowCredentials) {
                res.setHeader("Access-Control-Allow-Credentials", "true");
            }
        };

        const bool preflight = req.methodId == http::Method::Options &&
                               req.headers.contains("access-control-request-method");
        if (preflight) {
            if (!allowed) {
                res = Response(StatusCode::Forbidden, "origin not allowed\n",
                               "text/plain; charset=utf-8");
                return;
            }
            res = Response(StatusCode::NoContent);
            applyOrigin();
            res.setHeader("Access-Control-Allow-Methods", cfg->methods);
            if (!cfg->headers.empty()) res.setHeader("Access-Control-Allow-Headers", cfg->headers);
            res.setHeader("Access-Control-Max-Age", std::to_string(cfg->options.maxAge.count()));
            return;
        }

        next();
        if (!allowed) return;  // no CORS headers: the browser withholds the response
        applyOrigin();
        if (!cfg->expose.empty()) res.setHeader("Access-Control-Expose-Headers", cfg->expose);
    };
}

// ---- request log ----------------------------------------------------------------------

routing::Middleware requestLogger(LogSink sink) {
    if (!sink) {
        sink = [](std::string_view line) {
            static std::mutex mutex;
            const std::scoped_lock lock(mutex);
            std::clog << line << '\n';
        };
    }
    return [sink = std::move(sink)](Request& req, Response& res, const routing::Next& next) {
        const auto start = std::chrono::steady_clock::now();
        const auto log = [&](int status, std::uint64_t bytes) {
            const std::chrono::duration<double, std::milli> ms =
                std::chrono::steady_clock::now() - start;
            std::string path;
            for (const char c : req.rawPath) {
                if (c == '"' || c == '\\') path += '\\';
                path += c;
            }
            std::array<char, 32> buf{};
            const auto [end, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), ms.count(),
                                                 std::chars_format::fixed, 3);
            const std::string duration(buf.data(), ec == std::errc{} ? end : buf.data());
            sink("method=" + req.method + " path=\"" + path +
                 "\" status=" + std::to_string(status) + " bytes=" + std::to_string(bytes) +
                 " duration_ms=" + duration);
        };
        try {
            next();
        } catch (...) {
            log(500, 0);  // what the server will send
            throw;
        }
        const auto& source = res.bodySource();
        log(http::toInt(res.status()),
            source ? source->size().value_or(0) : std::uint64_t{res.body().size()});
    };
}

// ---- rate limiting --------------------------------------------------------------------

routing::Middleware rateLimit(std::shared_ptr<security::RateLimiter> limiter, RateLimitKey key) {
    if (!limiter) throw std::invalid_argument("rateLimit: no limiter");
    if (!key) key = [](const Request& req) { return req.remoteAddress; };
    return [limiter = std::move(limiter), key = std::move(key)](Request& req, Response& res,
                                                                const routing::Next& next) {
        const std::string k = key(req);
        if (!k.empty()) {
            const auto decision = limiter->take(k);
            if (!decision.allowed) {
                res = Response(StatusCode::TooManyRequests, "too many requests\n",
                               "text/plain; charset=utf-8");
                res.setHeader("Retry-After", std::to_string(decision.retryAfter.count()));
                return;
            }
        }
        next();
    };
}

// ---- observability ----------------------------------------------------------------------

namespace {

bool isValidRequestId(std::string_view id) {
    return !id.empty() && id.size() <= 64 && std::ranges::all_of(id, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '.' || c == '_' || c == '-';
    });
}

// Request IDs correlate log lines; they are not secrets, so a fast per-thread PRNG
// seeded from random_device is enough (and keeps this free of OpenSSL).
std::string newRequestId() {
    thread_local std::mt19937_64 rng{std::random_device{}()};
    constexpr std::string_view kHex = "0123456789abcdef";
    std::uint64_t v = rng();
    std::string id(16, '0');
    for (auto it = id.rbegin(); it != id.rend(); ++it, v >>= 4U) *it = kHex[v & 0xFU];
    return id;
}

std::string_view statusMethod(const Request& req) {
    switch (req.methodId) {
        case http::Method::Get:
            return "GET";
        case http::Method::Head:
            return "HEAD";
        case http::Method::Post:
            return "POST";
        case http::Method::Put:
            return "PUT";
        case http::Method::Patch:
            return "PATCH";
        case http::Method::Delete:
            return "DELETE";
        case http::Method::Options:
            return "OPTIONS";
        default:
            return "OTHER";  // bounded label values
    }
}

}  // namespace

routing::Middleware requestId() {
    return [](Request& req, Response& res, const routing::Next& next) {
        const auto incoming = req.headers.get("x-request-id");
        const std::string id =
            incoming && isValidRequestId(*incoming) ? std::string(*incoming) : newRequestId();
        req.setAttribute("request_id", id);
        next();
        res.setHeader("X-Request-Id", id);
    };
}

routing::Middleware httpMetrics(monitoring::Registry& registry) {
    auto& requests = registry.counterFamily(
        "hs_http_requests_total", "HTTP requests by method and status code", {"method", "code"});
    auto& latency = registry.histogram("hs_http_request_duration_seconds",
                                       "Time from routing to response, in seconds",
                                       monitoring::Histogram::latencyBuckets());
    auto& inFlight =
        registry.gauge("hs_http_requests_in_flight", "Requests currently being handled");
    return
        [&requests, &latency, &inFlight](Request& req, Response& res, const routing::Next& next) {
            const auto start = std::chrono::steady_clock::now();
            inFlight.inc();
            int status = 500;
            try {
                next();
                status = http::toInt(res.status());
            } catch (...) {
                inFlight.dec();
                requests.with({std::string(statusMethod(req)), "500"}).inc();
                throw;
            }
            inFlight.dec();
            const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
            latency.observe(elapsed.count());
            requests.with({std::string(statusMethod(req)), std::to_string(status)}).inc();
        };
}

routing::Middleware accessLog(std::shared_ptr<monitoring::Logger> logger) {
    if (!logger) throw std::invalid_argument("accessLog: no logger");
    return [logger = std::move(logger)](Request& req, Response& res, const routing::Next& next) {
        const auto start = std::chrono::steady_clock::now();
        const auto write = [&](int status, std::uint64_t bytes) {
            const std::chrono::duration<double, std::milli> ms =
                std::chrono::steady_clock::now() - start;
            std::array<char, 32> buf{};
            const auto [end, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), ms.count(),
                                                 std::chars_format::fixed, 3);
            logger->info(
                "request",
                {{"method", req.method},
                 {"path", req.rawPath},
                 {"status", std::to_string(status)},
                 {"bytes", std::to_string(bytes)},
                 {"duration_ms", std::string(buf.data(), ec == std::errc{} ? end : buf.data())},
                 {"client", req.remoteAddress},
                 {"request_id", std::string(req.attribute("request_id").value_or("-"))}});
        };
        try {
            next();
        } catch (...) {
            write(500, 0);
            throw;
        }
        const auto& source = res.bodySource();
        write(http::toInt(res.status()),
              source ? source->size().value_or(0) : std::uint64_t{res.body().size()});
    };
}

routing::Handler metricsHandler(const monitoring::Registry& registry) {
    return [&registry](Request& /*req*/, Response& res) {
        res.setHeader("Content-Type", monitoring::kPrometheusContentType);
        res.setHeader("Cache-Control", "no-store");
        res.setBody(registry.render());
    };
}

}  // namespace hs::middleware
