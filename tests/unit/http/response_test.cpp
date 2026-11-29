#include "hs/http/response.hpp"

#include "hs/http/headers.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>

namespace hs::http {
namespace {

using namespace std::chrono;

// ---- Headers ------------------------------------------------------------------------

TEST(Headers, LookupIsCaseInsensitiveAndOrderIsKept) {
    Headers h;
    h.add("Set-Cookie", "a=1");
    h.add("Content-Type", "text/plain");
    h.add("set-cookie", "b=2");
    EXPECT_EQ(h.get("SET-COOKIE"), "a=1");
    const auto all = h.getAll("Set-Cookie");
    ASSERT_EQ(all.size(), 2U);
    EXPECT_EQ(all[0], "a=1");
    EXPECT_EQ(all[1], "b=2");
    EXPECT_EQ(h.count("set-cookie"), 2U);
    EXPECT_FALSE(h.get("missing").has_value());
}

TEST(Headers, SetReplacesAndRemoveCounts) {
    Headers h;
    h.add("X", "1");
    h.add("x", "2");
    h.set("X", "3");
    EXPECT_EQ(h.count("x"), 1U);
    EXPECT_EQ(h.get("x"), "3");
    EXPECT_EQ(h.remove("X"), 1U);
    EXPECT_TRUE(h.empty());
}

TEST(Headers, HasTokenSearchesCommaLists) {
    Headers h;
    h.add("Connection", "keep-alive , Upgrade");
    EXPECT_TRUE(h.hasToken("connection", "upgrade"));
    EXPECT_TRUE(h.hasToken("connection", "KEEP-ALIVE"));
    EXPECT_FALSE(h.hasToken("connection", "keep"));
    EXPECT_FALSE(h.hasToken("other", "upgrade"));
}

// ---- serialize --------------------------------------------------------------------

TEST(Response, SerializesStatusLineHeadersLengthAndBody) {
    Response r(StatusCode::Ok, "hello", "text/plain");
    r.setHeader("X-Custom", "yes");
    EXPECT_EQ(serialize(r, {.date = "Thu, 01 Jan 1970 00:00:00 GMT"}),
              "HTTP/1.1 200 OK\r\n"
              "Date: Thu, 01 Jan 1970 00:00:00 GMT\r\n"
              "Content-Type: text/plain\r\n"
              "X-Custom: yes\r\n"
              "Content-Length: 5\r\n"
              "\r\n"
              "hello");
}

TEST(Response, HeadKeepsContentLengthButSendsNoBody) {
    const Response r(StatusCode::Ok, "twelve bytes");
    EXPECT_EQ(serialize(r, {.headRequest = true}), "HTTP/1.1 200 OK\r\nContent-Length: 12\r\n\r\n");
}

TEST(Response, NoContentAndNotModifiedNeverCarryABody) {
    const Response noContent(StatusCode::NoContent, "ignored");
    EXPECT_EQ(serialize(noContent, {}), "HTTP/1.1 204 No Content\r\n\r\n");
    const Response notModified(StatusCode::NotModified, "ignored");
    EXPECT_EQ(serialize(notModified, {}), "HTTP/1.1 304 Not Modified\r\n\r\n");
}

TEST(Response, EmptyBodyStillGetsContentLengthZero) {
    EXPECT_EQ(serialize(Response(StatusCode::NotFound), {}),
              "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
}

TEST(Response, ConnectionHeaderReflectsPersistence) {
    const Response r(StatusCode::Ok);
    EXPECT_NE(serialize(r, {.keepAlive = false}).find("Connection: close\r\n"), std::string::npos);
    EXPECT_EQ(serialize(r, {.keepAlive = true}).find("Connection:"), std::string::npos);
    EXPECT_NE(
        serialize(r, {.keepAlive = true, .http10Client = true}).find("Connection: keep-alive\r\n"),
        std::string::npos);

    Response closing(StatusCode::Ok);
    closing.close();
    EXPECT_NE(serialize(closing, {.keepAlive = true}).find("Connection: close\r\n"),
              std::string::npos);
}

TEST(Response, AHandlerSetDateWins) {
    Response r(StatusCode::Ok);
    r.setHeader("Date", "custom");
    const std::string out = serialize(r, {.date = "server date"});
    EXPECT_EQ(out.find("server date"), std::string::npos);
    EXPECT_NE(out.find("Date: custom\r\n"), std::string::npos);
}

TEST(Response, RejectsHeaderInjection) {
    Response r;
    EXPECT_THROW(r.setHeader("X-User", "alice\r\nSet-Cookie: admin=1"), std::invalid_argument);
    EXPECT_THROW(r.setHeader("X-User", "alice\nx"), std::invalid_argument);
    EXPECT_THROW(r.setHeader("X-User", std::string("a\0b", 3)), std::invalid_argument);
    EXPECT_THROW(r.setHeader("Bad Name", "v"), std::invalid_argument);
    EXPECT_THROW(r.setHeader("X\r\nInjected", "v"), std::invalid_argument);
    EXPECT_THROW(r.addHeader("", "v"), std::invalid_argument);
    EXPECT_TRUE(r.headers().empty());
}

TEST(Response, FramingHeadersBelongToTheServer) {
    Response r;
    EXPECT_THROW(r.setHeader("Content-Length", "5"), std::invalid_argument);
    EXPECT_THROW(r.setHeader("transfer-encoding", "chunked"), std::invalid_argument);
    EXPECT_THROW(r.addHeader("Connection", "close"), std::invalid_argument);
}

// ---- streamed bodies -----------------------------------------------------------------

class FixedSource : public BodySource {
public:
    explicit FixedSource(std::optional<std::uint64_t> size) : size_(size) {}
    [[nodiscard]] std::optional<std::uint64_t> size() const override { return size_; }
    std::size_t read(std::span<char> /*out*/) override { return 0; }

private:
    std::optional<std::uint64_t> size_;
};

TEST(Response, KnownLengthSourceGetsContentLengthAndNoInlineBody) {
    Response r(StatusCode::Ok);
    r.setBodySource(std::make_shared<FixedSource>(1234));
    EXPECT_EQ(framingFor(r, false), BodyFraming::Length);
    EXPECT_EQ(serialize(r, {}), "HTTP/1.1 200 OK\r\nContent-Length: 1234\r\n\r\n");
}

TEST(Response, UnknownLengthSourceIsChunkedForHttp11) {
    Response r(StatusCode::Ok);
    r.setBodySource(std::make_shared<FixedSource>(std::nullopt));
    EXPECT_EQ(framingFor(r, false), BodyFraming::Chunked);
    EXPECT_EQ(serialize(r, {}), "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n");
}

TEST(Response, UnknownLengthSourceForHttp10IsDelimitedByClose) {
    Response r(StatusCode::Ok);
    r.setBodySource(std::make_shared<FixedSource>(std::nullopt));
    EXPECT_EQ(framingFor(r, true), BodyFraming::UntilClose);
    EXPECT_EQ(serialize(r, {.keepAlive = true, .http10Client = true}),
              "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n");
}

TEST(Response, SetBodyAndSetBodySourceReplaceEachOther) {
    Response r(StatusCode::Ok, "text");
    r.setBodySource(std::make_shared<FixedSource>(5));
    EXPECT_TRUE(r.body().empty());
    r.setBody("again");
    EXPECT_EQ(r.bodySource(), nullptr);
    EXPECT_EQ(r.body(), "again");
}

// ---- httpDate ------------------------------------------------------------------------

TEST(HttpDate, FormatsImfFixdate) {
    EXPECT_EQ(httpDate(system_clock::time_point{}), "Thu, 01 Jan 1970 00:00:00 GMT");
    // The example from RFC 9110 §5.6.7.
    const auto rfcExample =
        sys_days{year{1994} / November / 6} + hours{8} + minutes{49} + seconds{37};
    EXPECT_EQ(httpDate(rfcExample), "Sun, 06 Nov 1994 08:49:37 GMT");
    const auto leapDay =
        sys_days{year{2024} / February / 29} + hours{23} + minutes{59} + seconds{59};
    EXPECT_EQ(httpDate(leapDay + milliseconds{999}), "Thu, 29 Feb 2024 23:59:59 GMT");
}

}  // namespace
}  // namespace hs::http
