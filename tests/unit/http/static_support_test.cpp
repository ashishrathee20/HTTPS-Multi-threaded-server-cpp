#include "hs/http/static_support.hpp"

#include "hs/http/response.hpp"

#include <gtest/gtest.h>

#include <chrono>

namespace hs::http {
namespace {

using namespace std::chrono;
using Kind = RangeRequest::Kind;

TEST(Mime, MapsCommonExtensionsCaseInsensitively) {
    EXPECT_EQ(mimeTypeFor("index.html"), "text/html; charset=utf-8");
    EXPECT_EQ(mimeTypeFor("APP.JS"), "text/javascript; charset=utf-8");
    EXPECT_EQ(mimeTypeFor("logo.svg"), "image/svg+xml");
    EXPECT_EQ(mimeTypeFor("archive.tar.gz"), "application/gzip");
    EXPECT_EQ(mimeTypeFor("noext"), "application/octet-stream");
    EXPECT_EQ(mimeTypeFor("trailingdot."), "application/octet-stream");
    EXPECT_EQ(mimeTypeFor("evil.html.exe"), "application/octet-stream");
}

TEST(Range, SingleRangesOfEachForm) {
    auto r = parseRange("bytes=0-99", 1000);
    ASSERT_EQ(r.kind, Kind::Satisfiable);
    EXPECT_EQ(r.range.first, 0U);
    EXPECT_EQ(r.range.last, 99U);
    EXPECT_EQ(r.range.length(), 100U);

    r = parseRange("bytes=900-", 1000);
    EXPECT_EQ(r.range.first, 900U);
    EXPECT_EQ(r.range.last, 999U);

    r = parseRange("bytes=-100", 1000);  // the last 100 bytes
    EXPECT_EQ(r.range.first, 900U);
    EXPECT_EQ(r.range.last, 999U);

    r = parseRange("bytes=-5000", 1000);  // more than the whole file: all of it
    EXPECT_EQ(r.range.first, 0U);
    EXPECT_EQ(r.range.last, 999U);

    r = parseRange("bytes=990-5000", 1000);  // end clipped
    EXPECT_EQ(r.range.last, 999U);

    EXPECT_EQ(parseRange(" Bytes = 0-0 ", 10).kind, Kind::None) << "no spaces around '='";
    EXPECT_EQ(parseRange("BYTES=0-0", 10).kind, Kind::Satisfiable) << "unit is case-insensitive";
}

TEST(Range, UnsatisfiableRanges) {
    EXPECT_EQ(parseRange("bytes=1000-", 1000).kind, Kind::Unsatisfiable);
    EXPECT_EQ(parseRange("bytes=1000-2000", 1000).kind, Kind::Unsatisfiable);
    EXPECT_EQ(parseRange("bytes=-0", 1000).kind, Kind::Unsatisfiable);
    EXPECT_EQ(parseRange("bytes=0-", 0).kind, Kind::Unsatisfiable) << "empty file";
}

TEST(Range, IgnoredRangesFallBackToTheWholeBody) {
    for (const char* h :
         {"bytes=0-10,20-30", "items=0-5", "bytes=5-2", "bytes=abc", "bytes=", "bytes=-",
          "bytes=1-2-3", "bytes=+1-2", "0-10", "bytes=99999999999999999999-"}) {
        EXPECT_EQ(parseRange(h, 1000).kind, Kind::None) << h;
    }
}

TEST(HttpDate, ParsesImfFixdateAndRoundTripsWithHttpDate) {
    const auto t = parseHttpDate("Sun, 06 Nov 1994 08:49:37 GMT");
    EXPECT_EQ(t, std::optional<sys_seconds>(sys_days{year{1994} / November / 6} + hours{8} +
                                            minutes{49} + seconds{37}));
    const auto now = floor<seconds>(system_clock::now());
    EXPECT_EQ(parseHttpDate(httpDate(now)), now);
}

TEST(HttpDate, RejectsAnythingElse) {
    for (const char* d : {"Sunday, 06-Nov-94 08:49:37 GMT",  // RFC 850 (obsolete)
                          "Sun Nov  6 08:49:37 1994",        // asctime (obsolete)
                          "Sun, 06 Nov 1994 08:49:37 UTC", "Sun, 31 Feb 1994 08:49:37 GMT",
                          "Sun, 06 Nov 1994 24:00:00 GMT", "Xyz, 06 Nov 1994 08:49:37 GMT",
                          "Sun, 06 Foo 1994 08:49:37 GMT", "Sun, 6 Nov 1994 08:49:37 GMT", ""}) {
        EXPECT_FALSE(parseHttpDate(d).has_value()) << d;
    }
}

TEST(Etag, IsBuiltFromMtimeAndSizeAndMatchesWeakly) {
    const auto mtime = sys_time<nanoseconds>{nanoseconds{0x1234}};
    const std::string tag = makeEtag(mtime, 0xFF);
    EXPECT_EQ(tag, "\"1234-ff\"");
    EXPECT_NE(makeEtag(mtime, 0x100), tag) << "size change";
    EXPECT_NE(makeEtag(mtime + nanoseconds{1}, 0xFF), tag) << "mtime change";

    EXPECT_TRUE(etagMatchesAny(tag, tag));
    EXPECT_TRUE(etagMatchesAny("W/" + tag, tag)) << "If-None-Match uses weak comparison";
    EXPECT_TRUE(etagMatchesAny("\"other\", " + tag, tag));
    EXPECT_TRUE(etagMatchesAny("*", tag));
    EXPECT_FALSE(etagMatchesAny("\"other\"", tag));
    EXPECT_FALSE(etagMatchesAny("", tag));
}

}  // namespace
}  // namespace hs::http
