#include "hs/filesystem/static_files.hpp"

#include "hs/http/static_support.hpp"

#include <gtest/gtest.h>

#include "temp_dir.hpp"
#include <array>
#include <filesystem>
#include <string>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace hs::filesystem {
namespace {

using http::Method;
using http::Request;
using http::Response;

std::string drain(const Response& res) {
    std::string out;
    if (!res.bodySource()) return res.body();
    std::array<char, 4096> buf{};
    for (std::size_t n = 0; (n = res.bodySource()->read(buf)) > 0;) out.append(buf.data(), n);
    return out;
}

class StaticFilesTest : public ::testing::Test {
protected:
    void SetUp() override {
        dir_.write("index.html", "<h1>home</h1>");
        dir_.write("data.txt", "0123456789");
        dir_.write("docs/index.html", "docs home");
        dir_.write("files/a.txt", "a");
        dir_.write("files/x&y'z.txt", "tricky name");  // valid on Windows too
        dir_.write("files/.hidden", "secret");
        dir_.mkdir("files/sub");
        dir_.mkdir("empty");
    }

    Response get(const std::string& rawPath, const std::string& wildcard,
                 std::initializer_list<std::pair<const char*, std::string>> headers = {},
                 Method method = Method::Get, StaticFilesOptions extra = {}) {
        extra.root = dir_.path();
        const routing::Handler h = staticFiles(extra);
        Request req;
        req.methodId = method;
        req.method = method == Method::Head ? "HEAD" : "GET";
        req.rawPath = rawPath;
        req.path = rawPath;
        req.params = {{"path", wildcard}};
        for (const auto& [k, v] : headers) req.headers.add(k, v);
        Response res;
        h(req, res);
        return res;
    }

    // NOLINTNEXTLINE(cppcoreguidelines-non-private-member-variables-in-classes): gtest fixture
    test::TempDir dir_;
};

TEST_F(StaticFilesTest, ServesAFileWithTypeValidatorsAndRanges) {
    const Response res = get("/static/data.txt", "data.txt");
    EXPECT_EQ(http::toInt(res.status()), 200);
    EXPECT_EQ(drain(res), "0123456789");
    EXPECT_EQ(res.bodySource()->size(), 10U);
    const auto& h = res.headers();
    EXPECT_EQ(h.get("content-type"), "text/plain; charset=utf-8");
    EXPECT_EQ(h.get("accept-ranges"), "bytes");
    EXPECT_EQ(h.get("cache-control"), "no-cache");
    EXPECT_TRUE(h.get("etag").has_value());
    EXPECT_TRUE(http::parseHttpDate(h.get("last-modified").value_or("")).has_value());
}

TEST_F(StaticFilesTest, IfNoneMatchGives304) {
    const std::string etag(get("/d", "data.txt").headers().get("etag").value_or(""));
    const Response res = get("/d", "data.txt", {{"If-None-Match", etag}});
    EXPECT_EQ(http::toInt(res.status()), 304);
    EXPECT_EQ(res.bodySource(), nullptr);
    EXPECT_EQ(res.headers().get("etag"), etag) << "304 repeats the validators";
    EXPECT_EQ(http::toInt(get("/d", "data.txt", {{"If-None-Match", "\"stale\""}}).status()), 200);
}

TEST_F(StaticFilesTest, IfModifiedSinceGives304OnlyWhenNotNewer) {
    const std::string lastModified(
        get("/d", "data.txt").headers().get("last-modified").value_or(""));
    EXPECT_EQ(http::toInt(get("/d", "data.txt", {{"If-Modified-Since", lastModified}}).status()),
              304);
    EXPECT_EQ(
        http::toInt(get("/d", "data.txt", {{"If-Modified-Since", "Thu, 01 Jan 1970 00:00:00 GMT"}})
                        .status()),
        200);
    EXPECT_EQ(http::toInt(get("/d", "data.txt", {{"If-Modified-Since", "garbage"}}).status()), 200);
    EXPECT_EQ(
        http::toInt(get("/d", "data.txt", {{"If-Modified-Since", "Fri, 01 Jan 2100 00:00:00 GMT"}})
                        .status()),
        200)
        << "a date in the future is ignored";
    // If-None-Match takes precedence even when the date alone would say "not modified".
    EXPECT_EQ(http::toInt(get("/d", "data.txt",
                              {{"If-None-Match", "\"stale\""}, {"If-Modified-Since", lastModified}})
                              .status()),
              200);
}

TEST_F(StaticFilesTest, RangeGives206WithContentRange) {
    const Response res = get("/d", "data.txt", {{"Range", "bytes=2-5"}});
    EXPECT_EQ(http::toInt(res.status()), 206);
    EXPECT_EQ(res.headers().get("content-range"), "bytes 2-5/10");
    EXPECT_EQ(drain(res), "2345");

    const Response suffix = get("/d", "data.txt", {{"Range", "bytes=-3"}});
    EXPECT_EQ(drain(suffix), "789");
}

TEST_F(StaticFilesTest, UnsatisfiableRangeGives416) {
    const Response res = get("/d", "data.txt", {{"Range", "bytes=50-"}});
    EXPECT_EQ(http::toInt(res.status()), 416);
    EXPECT_EQ(res.headers().get("content-range"), "bytes */10");
}

TEST_F(StaticFilesTest, IfRangeMismatchSendsTheWholeFile) {
    const std::string etag(get("/d", "data.txt").headers().get("etag").value_or(""));
    EXPECT_EQ(
        http::toInt(get("/d", "data.txt", {{"Range", "bytes=0-1"}, {"If-Range", etag}}).status()),
        206);
    EXPECT_EQ(
        http::toInt(
            get("/d", "data.txt", {{"Range", "bytes=0-1"}, {"If-Range", "\"old\""}}).status()),
        200);
    EXPECT_EQ(
        http::toInt(
            get("/d", "data.txt", {{"Range", "bytes=0-1"}, {"If-Range", "W/" + etag}}).status()),
        200)
        << "If-Range needs a strong match";
}

TEST_F(StaticFilesTest, RangeIsIgnoredForHead) {
    const Response res = get("/d", "data.txt", {{"Range", "bytes=0-1"}}, Method::Head);
    EXPECT_EQ(http::toInt(res.status()), 200);
}

TEST_F(StaticFilesTest, DirectoriesRedirectThenServeTheirIndex) {
    const Response redirect = get("/static/docs", "docs");
    EXPECT_EQ(http::toInt(redirect.status()), 301);
    EXPECT_EQ(redirect.headers().get("location"), "/static/docs/");

    EXPECT_EQ(drain(get("/static/docs/", "docs/")), "docs home");
    EXPECT_EQ(drain(get("/static/", "")), "<h1>home</h1>");
}

TEST_F(StaticFilesTest, DirectoryWithoutIndexIs404UnlessListingIsOn) {
    EXPECT_EQ(http::toInt(get("/s/files/", "files/").status()), 404);

    const Response listing =
        get("/s/files/", "files/", {}, Method::Get, {.directoryListing = true});
    EXPECT_EQ(http::toInt(listing.status()), 200);
    const std::string& html = listing.body();
    EXPECT_NE(html.find("<a href=\"sub/\">sub/</a>"), std::string::npos) << html;
    EXPECT_NE(html.find("<a href=\"a.txt\">a.txt</a>"), std::string::npos);
    // The tricky name is escaped in text and percent-encoded in the link.
    EXPECT_NE(html.find("<a href=\"x%26y%27z.txt\">x&amp;y&#39;z.txt</a>"), std::string::npos);
    EXPECT_EQ(html.find(".hidden"), std::string::npos) << "dotfiles are not listed";
    EXPECT_EQ(html.find("x&y'z"), std::string::npos) << "no unescaped name";
}

TEST_F(StaticFilesTest, RefusedAndMissingPathsAreIndistinguishable404s) {
    for (const char* rel : {"../etc/passwd", "files/.hidden", "missing.txt", "CON", "a\\b"}) {
        const Response res = get("/s/x", rel);
        EXPECT_EQ(http::toInt(res.status()), 404) << rel;
        EXPECT_EQ(res.body(), "not found\n") << rel;
    }
}

// ---- optional in-memory cache --------------------------------------------------------

TEST_F(StaticFilesTest, ASmallFileIsServedFromMemoryAfterTheFirstRequest) {
    const auto cache = makeFileCache();
    StaticFilesOptions opts;
    opts.cache = cache;
    EXPECT_EQ(drain(get("/d", "data.txt", {}, Method::Get, opts)), "0123456789");
    EXPECT_EQ(cache->stats().entries, 1U);
    EXPECT_EQ(drain(get("/d", "data.txt", {}, Method::Get, opts)), "0123456789");
    EXPECT_EQ(cache->stats().hits, 1U);
}

TEST_F(StaticFilesTest, AnEditedFileIsNeverServedStale) {
    const auto cache = makeFileCache();
    StaticFilesOptions opts;
    opts.cache = cache;
    EXPECT_EQ(drain(get("/d", "data.txt", {}, Method::Get, opts)), "0123456789");
    // Same size, so only the modification time can tell. Set it explicitly rather than
    // relying on the filesystem's timestamp resolution.
    const auto path = dir_.write("data.txt", "ABCDEFGHIJ");
    std::filesystem::last_write_time(
        path, std::filesystem::last_write_time(path) + std::chrono::seconds(5));
    EXPECT_EQ(drain(get("/d", "data.txt", {}, Method::Get, opts)), "ABCDEFGHIJ");
}

TEST_F(StaticFilesTest, RangesAndValidatorsWorkFromTheCache) {
    StaticFilesOptions opts;
    opts.cache = makeFileCache();
    (void)drain(get("/d", "data.txt", {}, Method::Get, opts));  // warm
    const Response part = get("/d", "data.txt", {{"Range", "bytes=2-5"}}, Method::Get, opts);
    EXPECT_EQ(http::toInt(part.status()), 206);
    EXPECT_EQ(drain(part), "2345");
    const std::string etag(part.headers().get("etag").value_or(""));
    EXPECT_EQ(
        http::toInt(get("/d", "data.txt", {{"If-None-Match", etag}}, Method::Get, opts).status()),
        304);
}

TEST_F(StaticFilesTest, FilesAboveTheSizeLimitBypassTheCache) {
    StaticFilesOptions opts;
    opts.cache = makeFileCache();
    opts.maxCachedFileBytes = 4;
    EXPECT_EQ(drain(get("/d", "data.txt", {}, Method::Get, opts)), "0123456789");
    EXPECT_EQ(opts.cache->stats().entries, 0U);
}

TEST(StaticFiles, RootMustExist) {
    EXPECT_THROW((void)staticFiles({.root = "/definitely/not/a/real/dir"}), std::invalid_argument);
}

#ifndef _WIN32
// A FIFO (or device, or socket) inside the web root must never be opened: reading a FIFO
// with no writer blocks the worker thread forever.
TEST_F(StaticFilesTest, NonRegularFilesAreNotServed) {
    const auto fifo = dir_.path() / "files" / "pipe";
    ASSERT_EQ(::mkfifo(fifo.c_str(), 0600), 0);
    EXPECT_EQ(http::toInt(get("/static/files/pipe", "files/pipe").status()), 404);
}

TEST_F(StaticFilesTest, AnUnreadableFileIs403) {
    if (::geteuid() == 0) GTEST_SKIP() << "root can read any file";
    dir_.write("files/locked.txt", "private");
    const auto locked = dir_.path() / "files" / "locked.txt";
    std::filesystem::permissions(locked, std::filesystem::perms::none);
    const Response res = get("/static/files/locked.txt", "files/locked.txt");
    std::filesystem::permissions(locked, std::filesystem::perms::owner_all);  // let cleanup work
    EXPECT_EQ(http::toInt(res.status()), 403);
    EXPECT_EQ(res.body().find("private"), std::string::npos);
}
#endif

}  // namespace
}  // namespace hs::filesystem
