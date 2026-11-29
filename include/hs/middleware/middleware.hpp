#pragma once

#include "hs/monitoring/logger.hpp"
#include "hs/monitoring/metrics.hpp"
#include "hs/routing/router.hpp"
#include "hs/security/rate_limiter.hpp"

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace hs::middleware {

// ---- security headers ----------------------------------------------------------------

struct SecurityHeadersOptions {
    /// Sent unless the handler set its own Content-Security-Policy. Empty disables it.
    std::string contentSecurityPolicy =
        "default-src 'self'; frame-ancestors 'none'; base-uri 'self'; form-action 'self'";
    // "same-origin": other sites get no referrer at all. Not "no-referrer": under that
    // policy browsers send `Origin: null` even on same-site form POSTs (Fetch spec,
    // "serializing a request origin"), which breaks Origin-based CSRF checks.
    std::string referrerPolicy = "same-origin";
    bool denyFraming = true;  // X-Frame-Options: DENY (for browsers without frame-ancestors)
    /// Strict-Transport-Security max-age. 0 = don't send. Only enable on HTTPS: once a
    /// browser has seen it, plain-HTTP access to the host fails until it expires.
    std::chrono::seconds hstsMaxAge{0};
    bool hstsIncludeSubdomains = false;
};

/// Adds browser-hardening headers to every response, without overriding any header
/// the handler already set.
[[nodiscard]] routing::Middleware securityHeaders(SecurityHeadersOptions options = {});

// ---- CORS ---------------------------------------------------------------------------

struct CorsOptions {
    /// Exact origins ("https://app.example.com"), or {"*"} for any.
    std::vector<std::string> allowOrigins{};
    std::vector<std::string> allowMethods = {"GET", "HEAD", "POST", "PUT", "PATCH", "DELETE"};
    std::vector<std::string> allowHeaders = {"Content-Type"};
    std::vector<std::string> exposeHeaders{};
    bool allowCredentials = false;
    std::chrono::seconds maxAge{600};
};

/// Cross-origin resource sharing. Answers preflight requests itself (204 for allowed
/// origins, 403 otherwise) and adds Access-Control-* headers to responses for allowed
/// origins. Requests without an Origin header pass through untouched.
/// Throws std::invalid_argument for an empty origin list, or credentials with "*"
/// (which browsers reject).
[[nodiscard]] routing::Middleware cors(CorsOptions options);

// ---- request log ----------------------------------------------------------------------

using LogSink = std::function<void(std::string_view line)>;

/// One logfmt line per request:
///   method=GET path="/users/42" status=200 bytes=123 duration_ms=0.412
/// Only the raw (still percent-encoded) path is logged: never the query string,
/// headers or body, which can carry tokens, passwords or personal data. The raw path
/// contains only visible ASCII, so it can't inject fake log lines.
/// The default sink writes to std::clog, one whole line at a time.
[[nodiscard]] routing::Middleware requestLogger(LogSink sink = {});

// ---- rate limiting --------------------------------------------------------------------

/// Which bucket a request draws from. Empty: not limited.
using RateLimitKey = std::function<std::string(const http::Request&)>;

/// Refuses requests over the limiter's budget with 429 Too Many Requests and a
/// Retry-After header, before any later middleware or handler runs. The default key
/// is the client's address (Request::remoteAddress).
[[nodiscard]] routing::Middleware rateLimit(std::shared_ptr<security::RateLimiter> limiter,
                                            RateLimitKey key = {});

// ---- observability ----------------------------------------------------------------------

/// Gives every request an ID: request attribute "request_id" and response header
/// X-Request-Id. A well-formed incoming X-Request-Id (1-64 of A-Z a-z 0-9 . _ -) is
/// kept, so one request can be traced across services; anything else is replaced, so
/// a client can't push arbitrary text into logs through it.
[[nodiscard]] routing::Middleware requestId();

/// Request count by method and status (hs_http_requests_total), latency histogram
/// (hs_http_request_duration_seconds) and in-flight gauge. Registers its metrics in
/// `registry`, which must outlive the middleware.
[[nodiscard]] routing::Middleware httpMetrics(monitoring::Registry& registry);

/// One structured line per request through `logger`: method, raw path, status, bytes,
/// duration, client address and request ID. Never the query string, headers or body.
[[nodiscard]] routing::Middleware accessLog(std::shared_ptr<monitoring::Logger> logger);

/// GET handler serving `registry` in the Prometheus text format.
[[nodiscard]] routing::Handler metricsHandler(const monitoring::Registry& registry);

}  // namespace hs::middleware
