#pragma once

#include "hs/http/headers.hpp"
#include "hs/http/status.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace hs::http {

// A response body produced incrementally (a file, a generator) instead of held in
// memory. The server pulls from it on the connection's event-loop thread, only as fast
// as the client receives, so a large body never sits in memory all at once.
class BodySource {
public:
    BodySource() = default;
    virtual ~BodySource() = default;

    /// Total length if known: sent as Content-Length. nullopt: the body is sent with
    /// chunked encoding (HTTP/1.1) or delimited by closing the connection (HTTP/1.0).
    [[nodiscard]] virtual std::optional<std::uint64_t> size() const = 0;

    /// Copies up to out.size() bytes into `out`; returns 0 at the end. May throw, in
    /// which case the connection is closed (the client sees a truncated response,
    /// which is the honest signal: the status line has already been sent).
    virtual std::size_t read(std::span<char> out) = 0;

protected:
    BodySource(const BodySource&) = default;
    BodySource& operator=(const BodySource&) = default;
    BodySource(BodySource&&) = default;
    BodySource& operator=(BodySource&&) = default;
};

enum class BodyFraming { Length, Chunked, UntilClose };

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
    void setBody(std::string body) {
        body_ = std::move(body);
        source_.reset();
    }
    /// Streams the body from `source` instead (replaces any string body).
    void setBodySource(std::shared_ptr<BodySource> source) {
        body_.clear();
        source_ = std::move(source);
    }
    [[nodiscard]] const std::shared_ptr<BodySource>& bodySource() const noexcept { return source_; }
    /// Sets the body and "Content-Type: application/json" (e.g. from utils::JsonWriter).
    void setJson(std::string json) {
        headers_.set("Content-Type", "application/json");
        setBody(std::move(json));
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
    std::shared_ptr<BodySource> source_;
    Headers headers_;
    bool close_ = false;
};

struct SerializeOptions {
    bool headRequest = false;   // send the headers a GET would get, but no body
    bool keepAlive = true;      // false -> "Connection: close"
    bool http10Client = false;  // a kept-alive 1.0 client needs "Connection: keep-alive"
    std::string_view date{};    // IMF-fixdate; empty -> no Date header
};

/// How the body will be delimited on the wire.
[[nodiscard]] BodyFraming framingFor(const Response& response, bool http10Client);

/// The wire form: status line, headers, blank line, and the body when it is a string.
/// A BodySource body is not included; the caller streams it after these bytes.
[[nodiscard]] std::string serialize(const Response& response, const SerializeOptions& options);

/// "Sun, 06 Nov 1994 08:49:37 GMT" (RFC 9110 §5.6.7). Locale-independent.
[[nodiscard]] std::string httpDate(std::chrono::system_clock::time_point t);

}  // namespace hs::http
