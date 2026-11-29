#include "hs/middleware/middleware.hpp"

#include "hs/http/status.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <iostream>
#include <memory>
#include <mutex>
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

}  // namespace hs::middleware
