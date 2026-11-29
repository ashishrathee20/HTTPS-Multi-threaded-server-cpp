#pragma once

#include "hs/http/headers.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hs::http {

enum class Method { Get, Head, Post, Put, Delete, Options, Patch, Connect, Trace, Other };

/// Exact, case-sensitive match (RFC 9110 §9.1: method names are case-sensitive).
[[nodiscard]] Method parseMethod(std::string_view token) noexcept;

struct Version {
    int major = 1;
    int minor = 1;
    friend bool operator==(const Version&, const Version&) = default;
};

// A parsed request. Produced by Parser; plain data. The router fills `params`, and
// middleware can attach values in `attributes` (e.g. the authenticated user).
struct Request {
    std::string method;  // as sent, e.g. "GET"
    Method methodId = Method::Other;
    std::string target;   // request-target exactly as sent
    std::string rawPath;  // path component, still percent-encoded
    std::string path;     // rawPath percent-decoded (never contains NUL)
    std::string query;    // after '?', still encoded; empty if none
    Version version;
    Headers headers;
    std::string body;  // de-chunked if it arrived chunked
    /// The client's IP address as seen on the socket. Proxy headers such as
    /// X-Forwarded-For are deliberately not consulted: any client can forge them.
    std::string remoteAddress;

    /// Route parameters (":id" -> "42", "*rest" -> "a/b"), percent-decoded.
    std::vector<std::pair<std::string, std::string>> params;
    /// Free-form values set by middleware for later handlers.
    std::vector<std::pair<std::string, std::string>> attributes;

    [[nodiscard]] std::optional<std::string_view> param(std::string_view name) const;
    [[nodiscard]] std::optional<std::string_view> attribute(std::string_view name) const;
    void setAttribute(std::string_view name, std::string value);

    /// HTTP/1.1: persistent unless "Connection: close". HTTP/1.0: only with
    /// "Connection: keep-alive" (RFC 9112 §9.3).
    [[nodiscard]] bool keepAlive() const;
};

/// Splits "a=1&b=x%20y&flag" into {{"a","1"},{"b","x y"},{"flag",""}}, decoding '+'
/// as space. Returns nullopt for malformed percent-escapes or an encoded NUL.
[[nodiscard]] std::optional<std::vector<std::pair<std::string, std::string>>> parseQuery(
    std::string_view query);

}  // namespace hs::http
