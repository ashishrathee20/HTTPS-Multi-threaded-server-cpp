#pragma once

#include <cstdint>
#include <string_view>

namespace hs::http {

// The status codes this server produces itself, plus the common ones handlers use.
// Any 100-599 value can be sent with static_cast<StatusCode>(n).
enum class StatusCode : std::uint16_t {
    Continue = 100,

    Ok = 200,
    Created = 201,
    Accepted = 202,
    NoContent = 204,
    PartialContent = 206,

    MovedPermanently = 301,
    Found = 302,
    SeeOther = 303,
    NotModified = 304,
    TemporaryRedirect = 307,
    PermanentRedirect = 308,

    BadRequest = 400,
    Unauthorized = 401,
    Forbidden = 403,
    NotFound = 404,
    MethodNotAllowed = 405,
    RequestTimeout = 408,
    Conflict = 409,
    LengthRequired = 411,
    PayloadTooLarge = 413,
    UriTooLong = 414,
    UnsupportedMediaType = 415,
    RangeNotSatisfiable = 416,
    ExpectationFailed = 417,
    TooManyRequests = 429,
    RequestHeaderFieldsTooLarge = 431,

    InternalServerError = 500,
    NotImplemented = 501,
    BadGateway = 502,
    ServiceUnavailable = 503,
    HttpVersionNotSupported = 505,
};

[[nodiscard]] constexpr int toInt(StatusCode s) noexcept {
    return static_cast<int>(s);
}

/// The standard reason phrase ("Not Found"), or "Unknown" for unlisted codes.
[[nodiscard]] std::string_view reasonPhrase(StatusCode s) noexcept;

/// 1xx, 204 and 304 responses never carry a body (RFC 9110 §6.4.1).
[[nodiscard]] constexpr bool statusAllowsBody(StatusCode s) noexcept {
    const int c = toInt(s);
    return c >= 200 && c != 204 && c != 304;
}

}  // namespace hs::http
