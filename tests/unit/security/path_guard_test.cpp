#include "hs/security/path_guard.hpp"

#include <gtest/gtest.h>

#include "temp_dir.hpp"
#include <array>
#include <stdexcept>
#include <string>

namespace hs::security {
namespace {

namespace fs = std::filesystem;
using Status = PathGuard::Status;

class PathGuardTest : public ::testing::Test {
protected:
    void SetUp() override {
        dir_.write("www/index.html", "home");
        dir_.write("www/css/site.css", "body{}");
        dir_.write("www/.env", "SECRET=1");
        dir_.write("www/.git/config", "[core]");
        dir_.write("www/my report.pdf", "pdf");
        dir_.write(pathFromUtf8("www/caf\xC3\xA9.txt"), "utf8 name");  // not ANSI on Windows
        dir_.write("secret.txt", "outside the root");
        dir_.mkdir("www-evil");
        dir_.write("www-evil/x.txt", "sibling with a shared prefix");
    }

    [[nodiscard]] PathGuard guard(PathGuardOptions o = {}) const {
        return PathGuard(dir_.path() / "www", o);
    }
    [[nodiscard]] PathGuard::Result resolve(std::string_view rel, PathGuardOptions o = {}) const {
        return guard(o).resolve(rel);
    }

    // NOLINTNEXTLINE(cppcoreguidelines-non-private-member-variables-in-classes): gtest fixture
    test::TempDir dir_;
};

TEST_F(PathGuardTest, ResolvesFilesAndDirectoriesInsideTheRoot) {
    EXPECT_EQ(resolve("index.html").status, Status::Ok);
    EXPECT_EQ(resolve("css/site.css").status, Status::Ok);
    EXPECT_EQ(resolve("my report.pdf").status, Status::Ok);
    EXPECT_EQ(resolve("caf\xC3\xA9.txt").status, Status::Ok) << "UTF-8 names map correctly";
    const auto root = resolve("");
    EXPECT_EQ(root.status, Status::Ok);
    EXPECT_EQ(root.path, fs::canonical(dir_.path() / "www"));
    const auto dir = resolve("css/");
    EXPECT_EQ(dir.status, Status::Ok);
    EXPECT_TRUE(dir.trailingSlash);
}

TEST_F(PathGuardTest, MissingFilesAreNotFoundNotRejected) {
    EXPECT_EQ(resolve("nope.html").status, Status::NotFound);
    EXPECT_EQ(resolve("css/nope/deeper.css").status, Status::NotFound);
}

// Every one of these has been used to escape a web root somewhere. The router has
// already percent-decoded them, so "%2e%2e" arrives here as "..".
TEST_F(PathGuardTest, RejectsTheTraversalCorpus) {
    constexpr std::array attacks = {
        "..",
        "../secret.txt",
        "css/../../secret.txt",
        "css/./site.css",
        "./index.html",
        "/etc/passwd",  // leading slash = empty first segment
        "css//site.css",
        "..\\secret.txt",  // backslash: a separator on Windows
        R"(css\..\..\secret.txt)",
        "C:/Windows/win.ini",  // drive letter
        "C:secret.txt",
        "index.html:$DATA",  // NTFS alternate data stream
        "index.html::$DATA",
        "index.html.",  // Windows strips trailing dots...
        "index.html ",  // ...and spaces
        "CON",          // Windows device names, any case or extension
        "nul.txt",
        "Aux.html",
        "css/com1.css",
        "LPT9",
        "a<b",
        "a>b",
        "a|b",
        "a?b",
        "a*b",
        "a\"b",
        "....//secret.txt",
    };
    for (const char* attack : attacks) {
        EXPECT_EQ(resolve(attack).status, Status::Rejected) << attack;
    }
    EXPECT_EQ(resolve(std::string("index.html\0.png", 15)).status, Status::Rejected) << "NUL";
    EXPECT_EQ(resolve("a\x01"
                      "b")
                  .status,
              Status::Rejected)
        << "control character";
}

TEST_F(PathGuardTest, HidesDotfilesUnlessAllowed) {
    EXPECT_EQ(resolve(".env").status, Status::Rejected);
    EXPECT_EQ(resolve(".git/config").status, Status::Rejected);
    EXPECT_EQ(resolve(".env", {.allowDotfiles = true}).status, Status::Ok);
    EXPECT_EQ(resolve("..", {.allowDotfiles = true}).status, Status::Rejected) << "never '..'";
}

TEST_F(PathGuardTest, RefusesSymlinksByDefault) {
    if (!test::tryCreateSymlink(dir_.path() / "www/index.html", dir_.path() / "www/link.html",
                                false)) {
        GTEST_SKIP() << "symlinks not permitted here";
    }
    EXPECT_EQ(resolve("link.html").status, Status::Rejected);
    EXPECT_EQ(resolve("link.html", {.followSymlinks = true}).status, Status::Ok);
}

TEST_F(PathGuardTest, FollowedSymlinksMustStayInsideTheRoot) {
    if (!test::tryCreateSymlink(dir_.path() / "secret.txt", dir_.path() / "www/escape.txt",
                                false) ||
        !test::tryCreateSymlink(dir_.path(), dir_.path() / "www/up", true)) {
        GTEST_SKIP() << "symlinks not permitted here";
    }
    const PathGuardOptions follow{.followSymlinks = true};
    EXPECT_EQ(resolve("escape.txt", follow).status, Status::Rejected);
    EXPECT_EQ(resolve("up/secret.txt", follow).status, Status::Rejected);
    EXPECT_EQ(resolve("escape.txt").status, Status::Rejected);
}

TEST_F(PathGuardTest, FollowedSymlinkToADotfileIsStillHidden) {
    if (!test::tryCreateSymlink(dir_.path() / "www/.env", dir_.path() / "www/innocent.txt",
                                false)) {
        GTEST_SKIP() << "symlinks not permitted here";
    }
    EXPECT_EQ(resolve("innocent.txt", {.followSymlinks = true}).status, Status::Rejected);
}

TEST_F(PathGuardTest, RootMustBeAnExistingDirectory) {
    EXPECT_THROW(PathGuard(dir_.path() / "missing"), std::invalid_argument);
    EXPECT_THROW(PathGuard(dir_.path() / "secret.txt"), std::invalid_argument);
}

TEST(IsWithin, ComparesWholeComponents) {
    EXPECT_TRUE(isWithin("/srv/www", "/srv/www"));
    EXPECT_TRUE(isWithin("/srv/www", "/srv/www/a/b"));
    EXPECT_TRUE(isWithin("/srv/www/", "/srv/www/a"));
    EXPECT_FALSE(isWithin("/srv/www", "/srv/www-evil/x"));
    EXPECT_FALSE(isWithin("/srv/www", "/srv"));
    EXPECT_FALSE(isWithin("/srv/www", "/etc/passwd"));
}

}  // namespace
}  // namespace hs::security
