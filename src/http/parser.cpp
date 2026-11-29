#include "hs/http/parser.hpp"

#include "hs/utils/strings.hpp"

#include <algorithm>
#include <charconv>
#include <limits>
#include <string>
#include <vector>

namespace hs::http {

namespace {

constexpr std::string_view kCrlf = "\r\n";

// field-value = *( VCHAR / obs-text / SP / HTAB ): everything but controls and DEL.
constexpr bool isFieldValueChar(char ch) noexcept {
    const auto c = static_cast<unsigned char>(ch);
    return c == '\t' || (c >= 0x20 && c != 0x7F);
}

// Visible ASCII only: no whitespace, controls or non-ASCII in a request-target.
constexpr bool isTargetChar(char ch) noexcept {
    const auto c = static_cast<unsigned char>(ch);
    return c > 0x20 && c < 0x7F;
}

constexpr bool isDigit(char c) noexcept {
    return c >= '0' && c <= '9';
}

constexpr int hexValue(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Host = uri-host [ ":" port ]: reg-name, IPv4 or [IPv6] characters.
bool isValidHost(std::string_view host) noexcept {
    constexpr std::string_view kExtra = "-._~!$&'()*+,;=:[]%";
    return std::ranges::all_of(host, [&](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || isDigit(c) ||
               kExtra.find(c) != std::string_view::npos;
    });
}

bool startsWithNoCase(std::string_view s, std::string_view prefix) noexcept {
    return s.size() >= prefix.size() && utils::iequals(s.substr(0, prefix.size()), prefix);
}

}  // namespace

void Parser::reset() {
    state_ = State::RequestLine;
    error_ = {};
    request_ = Request{};
    headersComplete_ = false;
    emptyLines_ = 0;
    headerBytes_ = 0;
    fieldCount_ = 0;
    remaining_ = 0;
}

void Parser::fail(StatusCode status, std::string_view reason) {
    if (state_ == State::Error) return;  // keep the first error
    state_ = State::Error;
    error_ = {status, reason};
}

// Extracts one CRLF-terminated line starting at `pos`. `limit` bounds the line
// including its CRLF; a line that can no longer fit fails with `onTooLong` without
// waiting for the rest of it to arrive.
Parser::LineResult Parser::nextLine(std::string_view data, std::size_t& pos, std::size_t limit,
                                    ParseError onTooLong, std::string_view& line) {
    const std::string_view rest = data.substr(pos);
    const std::size_t lf = rest.find('\n');
    if (lf == std::string_view::npos) {
        if (rest.size() >= limit) {
            fail(onTooLong.status, onTooLong.reason);
            return LineResult::Failed;
        }
        return LineResult::NeedMore;
    }
    if (lf + 1 > limit) {
        fail(onTooLong.status, onTooLong.reason);
        return LineResult::Failed;
    }
    if (lf == 0 || rest[lf - 1] != '\r') {
        fail(StatusCode::BadRequest, "bare LF line ending");
        return LineResult::Failed;
    }
    line = rest.substr(0, lf - 1);
    if (line.find('\r') != std::string_view::npos) {
        fail(StatusCode::BadRequest, "bare CR in line");
        return LineResult::Failed;
    }
    pos += lf + 1;
    return LineResult::Line;
}

std::size_t Parser::feed(std::string_view data) {
    std::size_t pos = 0;
    std::string_view line;

    for (;;) {
        switch (state_) {
            case State::Complete:
            case State::Error:
                return pos;

            case State::RequestLine: {
                if (nextLine(data, pos, limits_.maxRequestLine + kCrlf.size(),
                             {StatusCode::UriTooLong, "request line too long"},
                             line) != LineResult::Line) {
                    return pos;
                }
                if (line.empty()) {
                    // RFC 9112 §2.2: tolerate a few stray CRLFs between requests.
                    if (++emptyLines_ > limits_.maxEmptyLinesBeforeRequest) {
                        fail(StatusCode::BadRequest, "too many empty lines before request");
                    }
                    break;
                }
                parseRequestLine(line);
                break;
            }

            case State::Headers:
            case State::Trailers: {
                const bool trailer = state_ == State::Trailers;
                const std::size_t before = pos;
                // The byte limit covers the whole section; an incomplete line may use
                // whatever is left of it.
                if (nextLine(data, pos, limits_.maxHeaderBytes - headerBytes_,
                             {StatusCode::RequestHeaderFieldsTooLarge, "header section too large"},
                             line) != LineResult::Line) {
                    return pos;
                }
                headerBytes_ += pos - before;
                if (!line.empty()) {
                    parseFieldLine(line, trailer);
                } else if (trailer) {
                    state_ = State::Complete;
                } else {
                    finishHeaders();
                }
                break;
            }

            case State::Body:
            case State::ChunkData: {
                const std::size_t available = data.size() - pos;
                const auto n =
                    static_cast<std::size_t>(std::min<std::uint64_t>(remaining_, available));
                request_.body.append(data.substr(pos, n));
                pos += n;
                remaining_ -= n;
                if (remaining_ > 0) return pos;
                state_ = state_ == State::Body ? State::Complete : State::ChunkDataEnd;
                break;
            }

            case State::ChunkDataEnd: {
                const std::string_view rest = data.substr(pos);
                if (rest.empty()) return pos;
                if (rest[0] != '\r' || (rest.size() >= 2 && rest[1] != '\n')) {
                    fail(StatusCode::BadRequest, "missing CRLF after chunk data");
                    break;
                }
                if (rest.size() < 2) return pos;
                pos += 2;
                state_ = State::ChunkSize;
                break;
            }

            case State::ChunkSize: {
                if (nextLine(data, pos, limits_.maxChunkLine,
                             {StatusCode::BadRequest, "chunk size line too long"},
                             line) != LineResult::Line) {
                    return pos;
                }
                parseChunkSize(line);
                break;
            }
        }
    }
}

void Parser::parseRequestLine(std::string_view line) {
    // request-line = method SP request-target SP HTTP-version: exactly one SP each.
    const std::size_t sp1 = line.find(' ');
    if (sp1 == std::string_view::npos) {
        fail(StatusCode::BadRequest, "malformed request line");
        return;
    }
    const std::string_view method = line.substr(0, sp1);
    const std::string_view rest = line.substr(sp1 + 1);
    const std::size_t sp2 = rest.find(' ');
    if (sp2 == std::string_view::npos) {
        fail(StatusCode::BadRequest, "malformed request line");
        return;
    }
    const std::string_view target = rest.substr(0, sp2);
    const std::string_view version = rest.substr(sp2 + 1);

    if (!utils::isToken(method)) {
        fail(StatusCode::BadRequest, "invalid method");
        return;
    }
    if (target.empty() || version.find(' ') != std::string_view::npos) {
        fail(StatusCode::BadRequest, "malformed request line");
        return;
    }
    if (!std::ranges::all_of(target, isTargetChar)) {
        fail(StatusCode::BadRequest, "invalid character in request target");
        return;
    }

    if (version.size() != 8 || !version.starts_with("HTTP/") || !isDigit(version[5]) ||
        version[6] != '.' || !isDigit(version[7])) {
        fail(StatusCode::BadRequest, "malformed HTTP version");
        return;
    }
    if (version[5] != '1') {
        fail(StatusCode::HttpVersionNotSupported, "unsupported HTTP version");
        return;
    }
    // HTTP/1.x with x > 1 is answered as 1.1, the highest minor version we implement.
    request_.version = {1, version[7] == '0' ? 0 : 1};

    request_.method = std::string(method);
    request_.methodId = parseMethod(method);
    if (request_.methodId == Method::Connect) {
        fail(StatusCode::NotImplemented, "CONNECT is not supported");
        return;
    }

    if (target.find('#') != std::string_view::npos) {
        fail(StatusCode::BadRequest, "fragment in request target");
        return;
    }

    // Request-target forms (RFC 9112 §3.2).
    std::string pathAndQuery;
    if (target.front() == '/') {
        pathAndQuery = target;  // origin-form
    } else if (target == "*") {
        if (request_.methodId != Method::Options) {
            fail(StatusCode::BadRequest, "asterisk-form is only valid for OPTIONS");
            return;
        }
        pathAndQuery = "*";
    } else if (startsWithNoCase(target, "http://") || startsWithNoCase(target, "https://")) {
        // absolute-form: servers must accept it; only the path and query are used.
        const std::string_view afterScheme = target.substr(target.find("://") + 3);
        const std::size_t end = afterScheme.find_first_of("/?");
        if (end == 0 || afterScheme.empty()) {
            fail(StatusCode::BadRequest, "absolute-form without authority");
            return;
        }
        const std::string_view tail =
            end == std::string_view::npos ? std::string_view() : afterScheme.substr(end);
        pathAndQuery =
            (tail.empty() || tail.front() == '?') ? "/" + std::string(tail) : std::string(tail);
    } else {
        fail(StatusCode::BadRequest, "invalid request target");
        return;
    }

    const std::size_t q = pathAndQuery.find('?');
    request_.target = std::string(target);
    request_.rawPath = pathAndQuery.substr(0, q);
    request_.query = q == std::string::npos ? std::string() : pathAndQuery.substr(q + 1);
    auto decoded = utils::percentDecode(request_.rawPath);
    if (!decoded) {
        fail(StatusCode::BadRequest, "invalid percent-encoding in path");
        return;
    }
    request_.path = std::move(*decoded);

    state_ = State::Headers;
}

void Parser::parseFieldLine(std::string_view line, bool trailer) {
    if (line.front() == ' ' || line.front() == '\t') {
        fail(StatusCode::BadRequest, "obsolete line folding is not allowed");
        return;
    }
    const std::size_t colon = line.find(':');
    if (colon == std::string_view::npos) {
        fail(StatusCode::BadRequest, "header line without colon");
        return;
    }
    // A token can't contain whitespace, so this also rejects "Name : value".
    const std::string_view name = line.substr(0, colon);
    if (!utils::isToken(name)) {
        fail(StatusCode::BadRequest, "invalid header name");
        return;
    }

    const std::string_view value = utils::trimOws(line.substr(colon + 1));
    if (!std::ranges::all_of(value, isFieldValueChar)) {
        fail(StatusCode::BadRequest, "invalid character in header value");
        return;
    }
    if (++fieldCount_ > limits_.maxHeaderCount) {
        fail(StatusCode::RequestHeaderFieldsTooLarge, "too many header fields");
        return;
    }
    if (!trailer) request_.headers.add(std::string(name), std::string(value));
}

void Parser::finishHeaders() {
    headersComplete_ = true;
    const Headers& h = request_.headers;

    const auto hosts = h.getAll("host");
    if (hosts.size() > 1) {
        fail(StatusCode::BadRequest, "multiple Host headers");
        return;
    }
    if (hosts.empty() && request_.version == Version{1, 1}) {
        fail(StatusCode::BadRequest, "missing Host header");
        return;
    }
    if (!hosts.empty() && !isValidHost(hosts.front())) {
        fail(StatusCode::BadRequest, "invalid Host header");
        return;
    }

    const auto transferEncodings = h.getAll("transfer-encoding");
    const auto contentLengths = h.getAll("content-length");

    if (!transferEncodings.empty()) {
        if (request_.version == Version{1, 0}) {
            fail(StatusCode::BadRequest, "Transfer-Encoding in an HTTP/1.0 request");
            return;
        }
        if (!contentLengths.empty()) {
            fail(StatusCode::BadRequest, "both Content-Length and Transfer-Encoding");
            return;
        }
        std::vector<std::string> codings;
        for (std::string_view list : transferEncodings) {
            for (;;) {
                const std::size_t comma = list.find(',');
                const std::string_view item = utils::trimOws(list.substr(0, comma));
                if (item.empty()) {
                    fail(StatusCode::BadRequest, "empty transfer-coding");
                    return;
                }
                codings.push_back(utils::toLowerAscii(item));
                if (comma == std::string_view::npos) break;
                list.remove_prefix(comma + 1);
            }
        }
        if (codings.back() != "chunked") {
            fail(StatusCode::BadRequest, "final transfer-coding must be chunked");
            return;
        }
        if (std::ranges::count(codings, "chunked") > 1) {
            fail(StatusCode::BadRequest, "chunked applied more than once");
            return;
        }
        if (codings.size() > 1) {
            fail(StatusCode::NotImplemented, "unsupported transfer-coding");
            return;
        }
        state_ = State::ChunkSize;
        return;
    }

    if (!contentLengths.empty()) {
        if (contentLengths.size() > 1) {
            fail(StatusCode::BadRequest, "multiple Content-Length headers");
            return;
        }
        const std::string_view v = contentLengths.front();
        if (v.empty() || !std::ranges::all_of(v, isDigit)) {
            fail(StatusCode::BadRequest, "invalid Content-Length");
            return;
        }
        std::uint64_t length = 0;
        const auto [end, ec] = std::from_chars(v.data(), v.data() + v.size(), length);
        if (ec != std::errc{} || length > limits_.maxBodySize) {
            fail(StatusCode::PayloadTooLarge, "request body too large");
            return;
        }
        remaining_ = length;
        state_ = length == 0 ? State::Complete : State::Body;
        return;
    }

    state_ = State::Complete;  // no body
}

void Parser::parseChunkSize(std::string_view line) {
    std::uint64_t size = 0;
    std::size_t i = 0;
    const std::uint64_t budget = limits_.maxBodySize - request_.body.size();
    for (; i < line.size() && hexValue(line[i]) >= 0; ++i) {
        size = (size * 16) + static_cast<std::uint64_t>(hexValue(line[i]));
        // Checked every digit, so a long run of hex digits can't overflow.
        if (size > budget) {
            fail(StatusCode::PayloadTooLarge, "request body too large");
            return;
        }
    }
    if (i == 0) {
        fail(StatusCode::BadRequest, "invalid chunk size");
        return;
    }

    // chunk-ext = *( BWS ";" BWS ext-name [ BWS "=" BWS ext-val ] ): extensions are
    // ignored, but anything after the size must start (after BWS) with ';'.
    const std::string_view ext = line.substr(i);
    if (!ext.empty()) {
        const std::size_t semi = ext.find_first_not_of(" \t");
        if (semi == std::string_view::npos || ext[semi] != ';') {
            fail(StatusCode::BadRequest, "invalid chunk size");
            return;
        }
        if (!std::ranges::all_of(ext, isFieldValueChar)) {
            fail(StatusCode::BadRequest, "invalid chunk extension");
            return;
        }
    }

    if (size == 0) {
        state_ = State::Trailers;
    } else {
        remaining_ = size;
        state_ = State::ChunkData;
    }
}

}  // namespace hs::http
