#include "hs/http/parser.hpp"

#include <gtest/gtest.h>

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hs::http {
namespace {

struct Outcome {
    bool complete = false;
    bool failed = false;
    StatusCode status = StatusCode::Ok;
    std::string_view reason;
    Request request;
    std::string leftover;  // bytes after the first request
};

// The whole input in one feed() call.
Outcome parseWhole(std::string_view raw, const ParserLimits& limits) {
    Parser p(limits);
    const std::size_t used = p.feed(raw);
    Outcome o;
    o.complete = p.complete();
    o.failed = p.failed();
    if (o.failed) {
        o.status = p.error().status;
        o.reason = p.error().reason;
    }
    if (o.complete) o.request = p.takeRequest();
    o.leftover = std::string(raw.substr(used));
    return o;
}

// One byte at a time, the way a real caller drives it: append, feed, erase consumed.
Outcome parseBytewise(std::string_view raw, const ParserLimits& limits) {
    Parser p(limits);
    std::string buffer;
    std::size_t next = 0;
    while (!p.complete() && !p.failed() && next < raw.size()) {
        buffer += raw[next++];
        buffer.erase(0, p.feed(buffer));
    }
    Outcome o;
    o.complete = p.complete();
    o.failed = p.failed();
    if (o.failed) {
        o.status = p.error().status;
        o.reason = p.error().reason;
    }
    if (o.complete) o.request = p.takeRequest();
    o.leftover = buffer + std::string(raw.substr(next));
    return o;
}

// Parses `raw` both ways, requires success and agreement, returns the request.
Request parseOk(std::string_view raw, const ParserLimits& limits = {}) {
    const Outcome whole = parseWhole(raw, limits);
    const Outcome bytes = parseBytewise(raw, limits);
    EXPECT_TRUE(whole.complete) << "whole: " << whole.reason;
    EXPECT_TRUE(bytes.complete) << "bytewise: " << bytes.reason;
    EXPECT_EQ(whole.request.method, bytes.request.method);
    EXPECT_EQ(whole.request.target, bytes.request.target);
    EXPECT_EQ(whole.request.body, bytes.request.body);
    EXPECT_EQ(whole.request.headers.size(), bytes.request.headers.size());
    EXPECT_EQ(whole.leftover, bytes.leftover);
    return whole.request;
}

// Requires both ways to reject with `status`.
void expectReject(std::string_view raw, StatusCode status, const ParserLimits& limits = {}) {
    const Outcome whole = parseWhole(raw, limits);
    const Outcome bytes = parseBytewise(raw, limits);
    EXPECT_TRUE(whole.failed) << "accepted whole: " << raw;
    EXPECT_TRUE(bytes.failed) << "accepted bytewise: " << raw;
    EXPECT_EQ(toInt(whole.status), toInt(status)) << whole.reason << " | " << raw;
    EXPECT_EQ(toInt(bytes.status), toInt(status)) << bytes.reason << " | " << raw;
}

std::string get(std::string_view target, std::string_view extraHeaders = "") {
    return "GET " + std::string(target) + " HTTP/1.1\r\nHost: example.com\r\n" +
           std::string(extraHeaders) + "\r\n";
}

std::string post(std::string_view headers, std::string_view body) {
    return "POST /upload HTTP/1.1\r\nHost: example.com\r\n" + std::string(headers) + "\r\n" +
           std::string(body);
}

// ---- valid requests ----------------------------------------------------------------

TEST(Parser, ParsesASimpleGet) {
    const Request r =
        parseOk("GET /index.html HTTP/1.1\r\nHost: example.com\r\nAccept: */*\r\n\r\n");
    EXPECT_EQ(r.method, "GET");
    EXPECT_EQ(r.methodId, Method::Get);
    EXPECT_EQ(r.target, "/index.html");
    EXPECT_EQ(r.path, "/index.html");
    EXPECT_EQ(r.version, (Version{1, 1}));
    EXPECT_EQ(r.headers.get("accept"), "*/*");
    EXPECT_TRUE(r.body.empty());
    EXPECT_TRUE(r.keepAlive());
}

TEST(Parser, TrimsOptionalWhitespaceAroundFieldValues) {
    const Request r = parseOk(get("/", "X-Spaced: \t value with  inner spaces \t\r\n"));
    EXPECT_EQ(r.headers.get("x-spaced"), "value with  inner spaces");
}

TEST(Parser, AcceptsObsTextInFieldValues) {
    const Request r = parseOk(get("/", "X-Utf8: caf\xC3\xA9\r\n"));
    EXPECT_EQ(r.headers.get("x-utf8"), "caf\xC3\xA9");
}

TEST(Parser, SplitsAndDecodesPathAndQuery) {
    const Request r = parseOk(get("/a%20b/c%2Fd?x=1&y=%2F"));
    EXPECT_EQ(r.rawPath, "/a%20b/c%2Fd");
    EXPECT_EQ(r.path, "/a b/c/d");
    EXPECT_EQ(r.query, "x=1&y=%2F");
}

TEST(Parser, AcceptsAbsoluteFormAndUsesItsPath) {
    EXPECT_EQ(parseOk(get("http://example.com/p/q?z=1")).path, "/p/q");
    EXPECT_EQ(parseOk(get("http://example.com/p/q?z=1")).query, "z=1");
    EXPECT_EQ(parseOk(get("HTTPS://EXAMPLE.COM")).path, "/");
    const Request r = parseOk(get("http://example.com?only=query"));
    EXPECT_EQ(r.path, "/");
    EXPECT_EQ(r.query, "only=query");
}

TEST(Parser, AcceptsAsteriskFormOnlyForOptions) {
    EXPECT_EQ(parseOk("OPTIONS * HTTP/1.1\r\nHost: a\r\n\r\n").path, "*");
    expectReject("GET * HTTP/1.1\r\nHost: a\r\n\r\n", StatusCode::BadRequest);
}

TEST(Parser, Http10NeedsNoHostAndClosesByDefault) {
    const Request r = parseOk("GET / HTTP/1.0\r\n\r\n");
    EXPECT_EQ(r.version, (Version{1, 0}));
    EXPECT_FALSE(r.keepAlive());
    EXPECT_TRUE(parseOk("GET / HTTP/1.0\r\nConnection: Keep-Alive\r\n\r\n").keepAlive());
}

TEST(Parser, ConnectionCloseTokenIsFoundInAList) {
    EXPECT_FALSE(parseOk(get("/", "Connection: keep-alive, CLOSE\r\n")).keepAlive());
    EXPECT_FALSE(parseOk(get("/", "Connection: foo\r\nConnection: close\r\n")).keepAlive());
    EXPECT_TRUE(parseOk(get("/", "Connection: closed\r\n")).keepAlive()) << "not the token";
}

TEST(Parser, HigherHttp1MinorVersionIsTreatedAs11) {
    EXPECT_EQ(parseOk("GET / HTTP/1.9\r\nHost: a\r\n\r\n").version, (Version{1, 1}));
}

TEST(Parser, ReadsAContentLengthBody) {
    const Request r = parseOk(post("Content-Length: 11\r\n", "hello world"));
    EXPECT_EQ(r.body, "hello world");
    EXPECT_EQ(parseOk(post("Content-Length: 0\r\n", "")).body, "");
    EXPECT_EQ(parseOk(post("Content-Length: 007\r\n", "1234567")).body, "1234567");
}

TEST(Parser, DecodesAChunkedBodyAndDiscardsTrailers) {
    const Request r = parseOk(post("Transfer-Encoding: chunked\r\n",
                                   "5\r\nhello\r\n"
                                   "1;name=value;flag\r\n \r\n"
                                   "A ; spaced-ext\r\n0123456789\r\n"
                                   "0\r\nX-Trailer: dropped\r\n\r\n"));
    EXPECT_EQ(r.body, "hello 0123456789");
    EXPECT_FALSE(r.headers.contains("x-trailer")) << "trailers must not become headers";
}

TEST(Parser, ChunkSizesAreCaseInsensitiveHex) {
    EXPECT_EQ(parseOk(post("Transfer-Encoding: Chunked\r\n", "a\r\n0123456789\r\n0\r\n\r\n")).body,
              "0123456789");
    EXPECT_EQ(
        parseOk(post("Transfer-Encoding: chunked\r\n", "000A\r\n0123456789\r\n0\r\n\r\n")).body,
        "0123456789");
}

TEST(Parser, ToleratesAFewEmptyLinesBeforeTheRequest) {
    EXPECT_EQ(parseOk("\r\n\r\n" + get("/x")).path, "/x");
    ParserLimits strict;
    strict.maxEmptyLinesBeforeRequest = 2;
    expectReject("\r\n\r\n\r\n" + get("/x"), StatusCode::BadRequest, strict);
}

TEST(Parser, StopsAtTheEndOfOneRequestSoPipeliningWorks) {
    const std::string first = post("Content-Length: 3\r\n", "abc");
    const std::string second = get("/second");
    const std::string both = first + second;

    Parser p;
    const std::size_t used = p.feed(both);
    ASSERT_TRUE(p.complete());
    EXPECT_EQ(used, first.size());
    EXPECT_EQ(p.takeRequest().body, "abc");

    p.reset();
    EXPECT_EQ(p.feed(std::string_view(both).substr(used)), second.size());
    ASSERT_TRUE(p.complete());
    EXPECT_EQ(p.request().path, "/second");
}

TEST(Parser, AnIncompleteRequestIsNeitherCompleteNorFailed) {
    const std::string full = post("Content-Length: 5\r\n", "hello");
    for (std::size_t n = 0; n < full.size(); ++n) {
        Parser p;
        std::string buffer = full.substr(0, n);
        buffer.erase(0, p.feed(buffer));
        EXPECT_FALSE(p.complete()) << "prefix " << n;
        EXPECT_FALSE(p.failed()) << "prefix " << n << ": " << p.error().reason;
    }
}

TEST(Parser, EverySplitPointGivesTheSameRequest) {
    const std::string raw = post("Transfer-Encoding: chunked\r\nX-A: 1\r\n",
                                 "3;e=1\r\nabc\r\n2\r\nde\r\n0\r\nT: x\r\n\r\n");
    for (std::size_t cut = 0; cut <= raw.size(); ++cut) {
        Parser p;
        std::string buffer = raw.substr(0, cut);
        buffer.erase(0, p.feed(buffer));
        buffer += raw.substr(cut);
        buffer.erase(0, p.feed(buffer));
        ASSERT_TRUE(p.complete()) << "cut at " << cut << ": " << p.error().reason;
        EXPECT_EQ(p.request().body, "abcde");
        EXPECT_TRUE(buffer.empty());
    }
}

TEST(Parser, IdleAndHeadersCompleteTrackProgress) {
    Parser p;
    EXPECT_TRUE(p.idle());
    std::string buffer = "POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 4\r\n";
    buffer.erase(0, p.feed(buffer));
    EXPECT_FALSE(p.idle());
    EXPECT_FALSE(p.headersComplete());
    buffer += "\r\nab";
    buffer.erase(0, p.feed(buffer));
    EXPECT_TRUE(p.headersComplete());
    EXPECT_FALSE(p.complete());
}

// ---- request line ------------------------------------------------------------------

TEST(Parser, RejectsMalformedRequestLines) {
    expectReject("GET  / HTTP/1.1\r\nHost: a\r\n\r\n", StatusCode::BadRequest);  // two spaces
    expectReject("GET / HTTP/1.1 \r\nHost: a\r\n\r\n", StatusCode::BadRequest);  // trailing space
    expectReject("GET /\r\nHost: a\r\n\r\n", StatusCode::BadRequest);            // no version
    expectReject("GET\r\n\r\n", StatusCode::BadRequest);
    expectReject("G@T / HTTP/1.1\r\nHost: a\r\n\r\n", StatusCode::BadRequest);   // not a token
    expectReject("GET\t/ HTTP/1.1\r\nHost: a\r\n\r\n", StatusCode::BadRequest);  // tab separator
}

TEST(Parser, RejectsBadCharactersInTheTarget) {
    expectReject("GET /a\x01 HTTP/1.1\r\nHost: a\r\n\r\n", StatusCode::BadRequest);
    expectReject("GET /caf\xC3\xA9 HTTP/1.1\r\nHost: a\r\n\r\n", StatusCode::BadRequest);
    expectReject(get("/page#frag"), StatusCode::BadRequest);
    expectReject(get("relative/path"), StatusCode::BadRequest);
    expectReject(get("/bad%zzescape"), StatusCode::BadRequest);
    expectReject(get("/nul%00byte"), StatusCode::BadRequest);
    expectReject(get("http:///no-authority"), StatusCode::BadRequest);
}

TEST(Parser, ValidatesTheHttpVersion) {
    expectReject("GET / HTTP/2.0\r\nHost: a\r\n\r\n", StatusCode::HttpVersionNotSupported);
    expectReject("GET / HTTP/0.9\r\nHost: a\r\n\r\n", StatusCode::HttpVersionNotSupported);
    expectReject("GET / http/1.1\r\nHost: a\r\n\r\n", StatusCode::BadRequest);
    expectReject("GET / HTTP/1\r\nHost: a\r\n\r\n", StatusCode::BadRequest);
    expectReject("GET / HTTP/1.10\r\nHost: a\r\n\r\n", StatusCode::BadRequest);
}

TEST(Parser, RejectsConnectAsNotImplemented) {
    expectReject("CONNECT example.com:443 HTTP/1.1\r\nHost: example.com\r\n\r\n",
                 StatusCode::NotImplemented);
}

TEST(Parser, RejectsAnOverlongRequestLineEvenBeforeItsEndArrives) {
    ParserLimits limits;
    limits.maxRequestLine = 64;
    expectReject(get("/" + std::string(100, 'a')), StatusCode::UriTooLong, limits);
    // No CRLF ever arrives: still rejected, so the buffer can't grow without bound.
    Parser p(limits);
    p.feed("GET /" + std::string(200, 'a'));
    EXPECT_TRUE(p.failed());
    EXPECT_EQ(toInt(p.error().status), 414);
    EXPECT_TRUE(parseWhole(get("/" + std::string(40, 'a')), limits).complete);
}

// ---- line endings --------------------------------------------------------------------

TEST(Parser, RejectsBareLfAndBareCr) {
    expectReject("GET / HTTP/1.1\nHost: a\r\n\r\n", StatusCode::BadRequest);
    expectReject("GET / HTTP/1.1\r\nHost: a\n\r\n", StatusCode::BadRequest);
    expectReject("GET / HTTP/1.1\r\nHost: a\r\n\n", StatusCode::BadRequest);
    expectReject("GET / HTTP/1.1\r\nX: a\rb\r\nHost: a\r\n\r\n", StatusCode::BadRequest);
    expectReject("GET /\r HTTP/1.1\r\nHost: a\r\n\r\n", StatusCode::BadRequest);
}

// ---- header fields -----------------------------------------------------------------

TEST(Parser, RejectsObsFold) {
    expectReject(get("/", "X-Long: first\r\n  continued\r\n"), StatusCode::BadRequest);
    expectReject(get("/", "X-Long: first\r\n\tcontinued\r\n"), StatusCode::BadRequest);
}

TEST(Parser, RejectsWhitespaceBeforeTheColon) {
    expectReject("GET / HTTP/1.1\r\nHost : a\r\n\r\n", StatusCode::BadRequest);
    expectReject(get("/", "Content-Length\t: 0\r\n"), StatusCode::BadRequest);
}

TEST(Parser, RejectsInvalidFieldNamesAndLinesWithoutColon) {
    expectReject(get("/", "Bad[Name]: x\r\n"), StatusCode::BadRequest);
    expectReject(get("/", ": no name\r\n"), StatusCode::BadRequest);
    expectReject(get("/", "NoColonHere\r\n"), StatusCode::BadRequest);
}

TEST(Parser, RejectsControlCharactersInFieldValues) {
    expectReject(get("/", std::string("X: a\x01"
                                      "b\r\n")),
                 StatusCode::BadRequest);
    expectReject(get("/", std::string("X: a\x7F"
                                      "b\r\n")),
                 StatusCode::BadRequest);
    expectReject(get("/", std::string("X: a\0b\r\n", 8)), StatusCode::BadRequest);
}

TEST(Parser, EnforcesHeaderSizeAndCountLimits) {
    ParserLimits limits;
    limits.maxHeaderBytes = 256;
    expectReject(get("/", "X-Big: " + std::string(300, 'v') + "\r\n"),
                 StatusCode::RequestHeaderFieldsTooLarge, limits);

    // Many small fields, each fine alone, together over the byte budget.
    std::string many;
    for (int i = 0; i < 40; ++i) many += "X-" + std::to_string(i) + ": vvvvvvvv\r\n";
    expectReject(get("/", many), StatusCode::RequestHeaderFieldsTooLarge, limits);

    ParserLimits counted;
    counted.maxHeaderCount = 5;
    std::string six;
    for (int i = 0; i < 5; ++i) six += "X-" + std::to_string(i) + ": v\r\n";  // + Host = 6
    expectReject(get("/", six), StatusCode::RequestHeaderFieldsTooLarge, counted);
}

TEST(Parser, RequiresExactlyOneValidHostInHttp11) {
    expectReject("GET / HTTP/1.1\r\n\r\n", StatusCode::BadRequest);
    expectReject("GET / HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n", StatusCode::BadRequest);
    expectReject("GET / HTTP/1.1\r\nHost: a/b\r\n\r\n", StatusCode::BadRequest);
    expectReject("GET / HTTP/1.1\r\nHost: a b\r\n\r\n", StatusCode::BadRequest);
    EXPECT_EQ(parseOk("GET / HTTP/1.1\r\nHost: [::1]:8080\r\n\r\n").headers.get("host"),
              "[::1]:8080");
    EXPECT_TRUE(parseOk("GET / HTTP/1.1\r\nHost:\r\n\r\n").headers.contains("host"));
}

// ---- framing: the request-smuggling corpus -----------------------------------------
// Each of these is a request that some server or proxy has historically framed
// differently from another. All must be rejected, never guessed at.

TEST(ParserSmuggling, ContentLengthWithTransferEncoding) {
    expectReject(post("Content-Length: 4\r\nTransfer-Encoding: chunked\r\n", "0\r\n\r\n"),
                 StatusCode::BadRequest);
    expectReject(post("Transfer-Encoding: chunked\r\nContent-Length: 4\r\n", "0\r\n\r\n"),
                 StatusCode::BadRequest);
}

TEST(ParserSmuggling, DuplicateOrListContentLength) {
    expectReject(post("Content-Length: 5\r\nContent-Length: 5\r\n", "hello"),
                 StatusCode::BadRequest);
    expectReject(post("Content-Length: 5\r\nContent-Length: 6\r\n", "hello!"),
                 StatusCode::BadRequest);
    expectReject(post("Content-Length: 5, 5\r\n", "hello"), StatusCode::BadRequest);
}

TEST(ParserSmuggling, NonNumericContentLength) {
    for (const char* v : {"+5", "-1", "0x5", "5 5", "5a", "", "1e3", "\xEF\xBC\x95"}) {
        expectReject(post(std::string("Content-Length: ") + v + "\r\n", "hello"),
                     StatusCode::BadRequest);
    }
}

TEST(ParserSmuggling, OversizedContentLength) {
    ParserLimits limits;
    limits.maxBodySize = 10;
    expectReject(post("Content-Length: 11\r\n", "01234567890"), StatusCode::PayloadTooLarge,
                 limits);
    expectReject(post("Content-Length: 99999999999999999999999999\r\n", ""),
                 StatusCode::PayloadTooLarge);
}

TEST(ParserSmuggling, TransferEncodingNotEndingInChunked) {
    expectReject(post("Transfer-Encoding: gzip\r\n", "x"), StatusCode::BadRequest);
    expectReject(post("Transfer-Encoding: identity\r\n", "x"), StatusCode::BadRequest);
    expectReject(post("Transfer-Encoding: chunked, gzip\r\n", "x"), StatusCode::BadRequest);
    expectReject(post("Transfer-Encoding: chunked\r\nTransfer-Encoding: gzip\r\n", "x"),
                 StatusCode::BadRequest);
    expectReject(post("Transfer-Encoding: xchunked\r\n", "x"), StatusCode::BadRequest);
    expectReject(post("Transfer-Encoding: chunked, chunked\r\n", "0\r\n\r\n"),
                 StatusCode::BadRequest);
    expectReject(post("Transfer-Encoding: , chunked\r\n", "0\r\n\r\n"), StatusCode::BadRequest);
}

TEST(ParserSmuggling, OtherCodingsBeforeChunkedAreNotImplemented) {
    expectReject(post("Transfer-Encoding: gzip, chunked\r\n", "0\r\n\r\n"),
                 StatusCode::NotImplemented);
}

TEST(ParserSmuggling, TransferEncodingInHttp10) {
    expectReject("POST / HTTP/1.0\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
                 StatusCode::BadRequest);
}

TEST(ParserSmuggling, MalformedChunkSizes) {
    const std::string te = "Transfer-Encoding: chunked\r\n";
    expectReject(post(te, "zz\r\n"), StatusCode::BadRequest);
    expectReject(post(te, "-5\r\nhello\r\n0\r\n\r\n"), StatusCode::BadRequest);
    expectReject(post(te, "5 \r\nhello\r\n0\r\n\r\n"),
                 StatusCode::BadRequest);  // trailing BWS, no ext
    expectReject(post(te, "0x5\r\nhello\r\n0\r\n\r\n"), StatusCode::BadRequest);
    expectReject(post(te, " 5\r\nhello\r\n0\r\n\r\n"), StatusCode::BadRequest);
    expectReject(post(te, "5\nhello\r\n0\r\n\r\n"), StatusCode::BadRequest);  // bare LF
    expectReject(post(te, "5;a\x01\r\nhello\r\n0\r\n\r\n"), StatusCode::BadRequest);
}

TEST(ParserSmuggling, ChunkDataNotFollowedByCrlf) {
    const std::string te = "Transfer-Encoding: chunked\r\n";
    expectReject(post(te, "5\r\nhello!\r\n0\r\n\r\n"), StatusCode::BadRequest);
    expectReject(post(te, "5\r\nhello\n0\r\n\r\n"), StatusCode::BadRequest);
    expectReject(post(te, "5\r\nhello\rX0\r\n\r\n"), StatusCode::BadRequest);
}

TEST(ParserSmuggling, ChunkedBodyOverTheLimit) {
    ParserLimits limits;
    limits.maxBodySize = 10;
    const std::string te = "Transfer-Encoding: chunked\r\n";
    expectReject(post(te, "b\r\n01234567890\r\n0\r\n\r\n"), StatusCode::PayloadTooLarge, limits);
    expectReject(post(te, "6\r\n012345\r\n5\r\n01234\r\n0\r\n\r\n"), StatusCode::PayloadTooLarge,
                 limits);
    expectReject(post(te, "ffffffffffffffffffffffff\r\n"), StatusCode::PayloadTooLarge);
}

TEST(ParserSmuggling, OverlongChunkSizeLine) {
    ParserLimits limits;
    limits.maxChunkLine = 32;
    expectReject(post("Transfer-Encoding: chunked\r\n", "5;" + std::string(64, 'e') + "\r\n"),
                 StatusCode::BadRequest, limits);
}

TEST(ParserSmuggling, MalformedTrailers) {
    const std::string te = "Transfer-Encoding: chunked\r\n";
    expectReject(post(te, "0\r\nX: a\r\n folded\r\n\r\n"), StatusCode::BadRequest);
    expectReject(post(te, "0\r\nBad Name: a\r\n\r\n"), StatusCode::BadRequest);
    ParserLimits limits;
    limits.maxHeaderCount = 3;  // Host + Transfer-Encoding + one trailer allowed
    expectReject(post(te, "0\r\nT1: a\r\nT2: b\r\n\r\n"), StatusCode::RequestHeaderFieldsTooLarge,
                 limits);
}

// ---- parseQuery / parseMethod ------------------------------------------------------

TEST(ParseQuery, DecodesPairsAndBareKeys) {
    using Pairs = std::vector<std::pair<std::string, std::string>>;
    const auto parsed = parseQuery("a=1&b=x%20y+z&flag&&empty=");
    ASSERT_TRUE(parsed.has_value());
    const Pairs expected = {{"a", "1"}, {"b", "x y z"}, {"flag", ""}, {"empty", ""}};
    EXPECT_EQ(parsed, std::optional<Pairs>(expected));
    EXPECT_FALSE(parseQuery("a=%zz").has_value());
    EXPECT_FALSE(parseQuery("a=%00").has_value());
    EXPECT_EQ(parseQuery(""), std::optional<Pairs>(Pairs{}));
}

TEST(ParseMethod, IsCaseSensitive) {
    EXPECT_EQ(parseMethod("GET"), Method::Get);
    EXPECT_EQ(parseMethod("get"), Method::Other);
    EXPECT_EQ(parseMethod("BREW"), Method::Other);
}

}  // namespace
}  // namespace hs::http
