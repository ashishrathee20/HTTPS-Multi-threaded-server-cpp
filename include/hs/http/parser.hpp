#pragma once

#include "hs/http/request.hpp"
#include "hs/http/status.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace hs::http {

struct ParserLimits {
    std::size_t maxRequestLine = std::size_t{8} * 1024;   // longer -> 414
    std::size_t maxHeaderBytes = std::size_t{16} * 1024;  // all header + trailer lines -> 431
    std::size_t maxHeaderCount = 100;                     // header + trailer fields -> 431
    std::size_t maxBodySize = std::size_t{1024} * 1024;   // declared or de-chunked -> 413
    std::size_t maxChunkLine = 1024;                      // chunk size + extensions -> 400
    std::size_t maxEmptyLinesBeforeRequest = 8;
};

struct ParseError {
    StatusCode status = StatusCode::BadRequest;
    std::string_view reason;  // short, static, safe to show to the client
};

// An incremental HTTP/1.1 request parser.
//
// Feed it whatever bytes have arrived; it consumes only complete syntactic units
// (whole lines, body bytes) and reports how many bytes it used. The caller keeps the
// rest and appends to it, so the parser never assumes one recv() is one request,
// and never needs its own line buffer.
//
// feed() stops at the end of one request even if more bytes follow, which is how
// pipelined requests are handled one at a time: take the request, reset(), and feed
// the remaining bytes again.
//
// Framing is deliberately strict, because any disagreement between this parser and
// a proxy in front of it about where a request ends is a request-smuggling hole.
// Rejected (400 unless noted):
//   - Content-Length together with Transfer-Encoding
//   - more than one Content-Length, or a non-numeric one ("5, 5", "+5", " 5")
//   - Transfer-Encoding whose final coding isn't chunked; other codings -> 501
//   - Transfer-Encoding in an HTTP/1.0 request
//   - bare LF or bare CR anywhere in the head; obs-fold (continuation lines)
//   - whitespace between a field name and its colon; non-token field names
//   - control characters in field values; anything but one SP between request-line parts
//   - missing or repeated Host in HTTP/1.1
//   - malformed chunk sizes, missing CRLF after chunk data
// Trailer fields are parsed for syntax and limits, then discarded: merging them into
// the headers after the fact is itself a known smuggling vector.
class Parser {
public:
    explicit Parser(ParserLimits limits = {}) : limits_(limits) {}

    /// Consumes a prefix of `data`; returns its length. Does nothing once the
    /// request is complete or has failed.
    std::size_t feed(std::string_view data);

    [[nodiscard]] bool complete() const noexcept { return state_ == State::Complete; }
    [[nodiscard]] bool failed() const noexcept { return state_ == State::Error; }
    [[nodiscard]] const ParseError& error() const noexcept { return error_; }

    /// Nothing of a request has been consumed yet (blank lines aside).
    [[nodiscard]] bool idle() const noexcept { return state_ == State::RequestLine; }
    /// The header section has been fully read (the body may still be arriving).
    [[nodiscard]] bool headersComplete() const noexcept { return headersComplete_; }

    /// The request so far; fully populated once complete().
    [[nodiscard]] const Request& request() const noexcept { return request_; }
    /// Moves the completed request out. Call reset() before feeding the next one.
    [[nodiscard]] Request takeRequest() noexcept { return std::move(request_); }

    void reset();

private:
    enum class State {
        RequestLine,
        Headers,
        Body,
        ChunkSize,
        ChunkData,
        ChunkDataEnd,
        Trailers,
        Complete,
        Error,
    };

    enum class LineResult { Line, NeedMore, Failed };

    LineResult nextLine(std::string_view data, std::size_t& pos, std::size_t limit,
                        ParseError onTooLong, std::string_view& line);
    void parseRequestLine(std::string_view line);
    void parseFieldLine(std::string_view line, bool trailer);
    void finishHeaders();
    void parseChunkSize(std::string_view line);
    void fail(StatusCode status, std::string_view reason);

    ParserLimits limits_;
    State state_ = State::RequestLine;
    ParseError error_;
    Request request_;
    bool headersComplete_ = false;
    std::size_t emptyLines_ = 0;
    std::size_t headerBytes_ = 0;
    std::size_t fieldCount_ = 0;
    std::uint64_t remaining_ = 0;  // body or current chunk bytes still expected
};

}  // namespace hs::http
