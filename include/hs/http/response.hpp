#pragma once

#include "hs/http/headers.hpp"
#include "hs/http/status.hpp"

#include <chrono>
#include <string>
#include <string_view>
#include <utility>

namespace hs::http {

// A response under construction by a handler.
//
// The server owns message framing: Content-Length, Transfer-Encoding and Connection
// are computed at serialization time and can't be set here (use close() to end the
// connection after this response). Header names must be tokens and values may not
// contain CR, LF or other controls, so a handler that copies user input into a header
// can't inject extra headers or split the response.
class Response {
public:
    Response() = default;
    explicit Response(StatusCode status, std::string body = {}, std::string_view contentType = {});

    [[nodiscard]] StatusCode status() const noexcept { return status_; }
    void setStatus(StatusCode status) noexcept { status_ = status; }

    [[nodiscard]] const std::string& body() const noexcept { return body_; }
    void setBody(std::string body) { body_ = std::move(body); }
    /// Sets the body and "Content-Type: application/json" (e.g. from utils::JsonWriter).
    void setJson(std::string json) {
        headers_.set("Content-Type", "application/json");
        body_ = std::move(json);
    }

    /// Throws std::invalid_argument for an invalid name or value, or a framing header.
    void setHeader(std::string_view name, std::string_view value);
    void addHeader(std::string_view name, std::string_view value);
    void removeHeader(std::string_view name) { headers_.remove(name); }
    [[nodiscard]] const Headers& headers() const noexcept { return headers_; }

    /// Send "Connection: close" and close the connection after this response.
    void close() noexcept { close_ = true; }
    [[nodiscard]] bool closeRequested() const noexcept { return close_; }

private:
    StatusCode status_ = StatusCode::Ok;
    std::string body_;
    Headers headers_;
    bool close_ = false;
};

struct SerializeOptions {
    bool headRequest = false;   // send the headers a GET would get, but no body
    bool keepAlive = true;      // false -> "Connection: close"
    bool http10Client = false;  // a kept-alive 1.0 client needs "Connection: keep-alive"
    std::string_view date{};    // IMF-fixdate; empty -> no Date header
};

/// The complete wire form: status line, headers, blank line, body.
[[nodiscard]] std::string serialize(const Response& response, const SerializeOptions& options);

/// "Sun, 06 Nov 1994 08:49:37 GMT" (RFC 9110 §5.6.7). Locale-independent.
[[nodiscard]] std::string httpDate(std::chrono::system_clock::time_point t);

}  // namespace hs::http
