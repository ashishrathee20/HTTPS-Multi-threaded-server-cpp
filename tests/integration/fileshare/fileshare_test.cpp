// The ported legacy app (examples/fileshare_app), end to end over loopback.
// Plain HTTP here: the app's logic doesn't depend on the transport, and TLS itself is
// covered by hs_tls_tests. Festivo is replaced by a recording fake.

#include "hs/http/server.hpp"
#include "hs/security/path_guard.hpp"
#include "hs/utils/strings.hpp"

#include <gtest/gtest.h>

#include "app.hpp"
#include "temp_dir.hpp"
#include "test_client.hpp"
#include <atomic>
#include <chrono>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace fileshare {
namespace {

// Legacy-format hash of "correct horse battery staple" (see password_test.cpp).
constexpr const char* kLegacyHash =
    "pbkdf2-sha256$210000$000102030405060708090a0b0c0d0e0f$"
    "18465cade096c185b5f60765891fca3f74477e23fd9b6fc88faf7831a91753ac";

struct Reply {
    int status = 0;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;

    [[nodiscard]] std::string header(std::string_view name) const {
        for (const auto& [k, v] : headers) {
            if (hs::utils::iequals(k, name)) return v;
        }
        return {};
    }
    [[nodiscard]] std::vector<std::string> setCookies() const {
        std::vector<std::string> out;
        for (const auto& [k, v] : headers) {
            if (hs::utils::iequals(k, "set-cookie")) out.push_back(v);
        }
        return out;
    }
    // Value of a cookie set by this response ("" if absent).
    [[nodiscard]] std::string cookie(std::string_view name) const {
        for (const std::string& c : setCookies()) {
            if (c.starts_with(std::string(name) + "="))
                return c.substr(name.size() + 1, c.find(';') - name.size() - 1);
        }
        return {};
    }
};

class FileshareTest : public ::testing::Test {
protected:
    void SetUp() override {
        dir_.write("users.txt", "# accounts\nalice:wonderland\nbob:" + std::string(kLegacyHash) +
                                    "\nbad name:x\n");
        dir_.write("user_data/alice/notes.txt", "alice's notes");
        dir_.write("user_data/alice/page.html", "<script>alert(document.cookie)</script>");
        dir_.write("user_data/alice/.hidden", "hidden");
        dir_.write(hs::security::pathFromUtf8("user_data/alice/r\xC3\xA9sum\xC3\xA9 2024.pdf"),
                   "pdf");
        dir_.write("user_data/bob/secret.txt", "bob's secret");
        startApp();
    }
    void TearDown() override { server_->stop(); }

    void startApp(std::chrono::seconds idle = std::chrono::seconds(1800)) {
        if (server_) server_->stop();
        server_.reset();
        AppConfig config;
        config.dataDir = dir_.path();
        config.pbkdf2Iterations = hs::security::PasswordHasher::kMinimumIterations;  // fast tests
        config.sessionIdleTimeout = idle;
        config.clock = [this] { return now_.load(); };  // limiter time, moved by tests
        if (tweak_) tweak_(config);
        config.festivoFetch = [this](const std::string& pathAndQuery) -> UpstreamResult {
            const std::scoped_lock lock(fetchMutex_);
            fetched_.push_back(pathAndQuery);
            if (festivoStatus_ != 200) return {festivoStatus_, "{}"};
            if (!festivoBody_) return {};
            return {200, *festivoBody_};
        };
        app_ = std::make_unique<FileshareApp>(config);
        hs::http::HttpServerOptions o;
        o.tcp.bind = {"127.0.0.1", 0};
        o.workerThreads = 2;
        server_ = std::make_unique<hs::http::HttpServer>(o, app_->router().handler());
        server_->start();
    }

    Reply request(const std::string& method, const std::string& target,
                  const std::string& cookies = "", const std::string& body = "",
                  const std::string& extraHeaders = "") {
        hs::test::TestClient c(server_->localEndpoint());
        std::string raw =
            method + " " + target + " HTTP/1.1\r\nHost: test.local\r\nConnection: close\r\n";
        if (!cookies.empty()) raw += "Cookie: " + cookies + "\r\n";
        raw += extraHeaders;
        if (!body.empty() || method == "POST")
            raw += "Content-Length: " + std::to_string(body.size()) + "\r\n";
        raw += "\r\n" + body;
        c.sendAll(raw);
        std::string all;
        for (std::string part; !(part = c.recvExactly(65536, 5s)).empty();) all += part;

        Reply r;
        const auto headEnd = all.find("\r\n\r\n");
        if (headEnd == std::string::npos) return r;
        std::istringstream head(all.substr(0, headEnd));
        std::string line;
        std::getline(head, line);
        r.status = std::stoi(line.substr(9, 3));
        while (std::getline(head, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const auto colon = line.find(':');
            if (colon != std::string::npos)
                r.headers.emplace_back(line.substr(0, colon), line.substr(colon + 2));
        }
        r.body = all.substr(headEnd + 4);
        return r;
    }

    // Logs in through the real form flow; returns the session cookie pair "name=value".
    std::string login(const std::string& user, const std::string& password) {
        const Reply page = request("GET", "/login");
        const std::string csrf = page.cookie("__Host-login_csrf");
        const Reply r = request("POST", "/login", "__Host-login_csrf=" + csrf,
                                "username=" + user + "&password=" + password + "&csrf=" + csrf,
                                "Content-Type: application/x-www-form-urlencoded\r\n");
        const std::string token = r.cookie("__Host-session");
        return token.empty() ? std::string() : "__Host-session=" + token;
    }

    // One sign-in through the real form; returns the redirect target ("" if none).
    std::string attempt(const std::string& user, const std::string& password,
                        Reply* out = nullptr) {
        const Reply page = request("GET", "/login");
        const std::string csrf = page.cookie("__Host-login_csrf");
        std::string body = "username=";
        body.append(user).append("&password=").append(password).append("&csrf=").append(csrf);
        const Reply r = request("POST", "/login", "__Host-login_csrf=" + csrf, body);
        if (out != nullptr) *out = r;
        return r.header("Location");
    }

    std::string csrfFor(const std::string& session) {
        const Reply r = request("GET", "/api/session", session);
        const auto at = r.body.find(R"("csrf":")");
        return at == std::string::npos ? std::string() : r.body.substr(at + 8, 64);
    }

    [[nodiscard]] std::string readFile(const std::filesystem::path& p) const {
        // Not std::string(istreambuf_iterator...): GCC 13 at -O3 reports a false
        // -Wnull-dereference inside libstdc++ for that pattern.
        const std::ifstream in(dir_.path() / p);
        std::ostringstream text;
        text << in.rdbuf();
        return text.str();
    }

    // NOLINTBEGIN(cppcoreguidelines-non-private-member-variables-in-classes): gtest fixture
    hs::test::TempDir dir_;
    std::unique_ptr<FileshareApp> app_;
    std::unique_ptr<hs::http::HttpServer> server_;
    std::mutex fetchMutex_;
    std::vector<std::string> fetched_;
    std::optional<std::string> festivoBody_;
    int festivoStatus_ = 200;
    std::atomic<std::chrono::steady_clock::time_point> now_{
        std::chrono::steady_clock::time_point{}};
    std::function<void(AppConfig&)> tweak_;
    // NOLINTEND(cppcoreguidelines-non-private-member-variables-in-classes)
};

// ---- accounts -----------------------------------------------------------------------

TEST_F(FileshareTest, PlaintextPasswordsAreHashedOnLoadAndLegacyHashesKept) {
    EXPECT_EQ(app_->userCount(), 2U) << "the malformed line is skipped";
    const std::string users = readFile("users.txt");
    EXPECT_EQ(users.find("wonderland"), std::string::npos) << "plaintext must not survive";
    EXPECT_NE(users.find("alice:pbkdf2-sha256$210000$"), std::string::npos);
    EXPECT_NE(users.find(std::string("bob:") + kLegacyHash), std::string::npos);
}

TEST_F(FileshareTest, LegacyHashedAccountCanSignIn) {
    EXPECT_FALSE(login("bob", "correct+horse+battery+staple").empty());
}

// ---- login --------------------------------------------------------------------------

TEST_F(FileshareTest, LoginPageCarriesAFormTokenInAStrictCookie) {
    const Reply r = request("GET", "/login");
    EXPECT_EQ(r.status, 200);
    const std::string csrf = r.cookie("__Host-login_csrf");
    ASSERT_EQ(csrf.size(), 32U);
    EXPECT_NE(r.body.find("value=\"" + csrf + "\""), std::string::npos) << "same token in the form";
    const std::string set = r.setCookies().at(0);
    for (const char* attr : {"Secure", "HttpOnly", "SameSite=Strict", "Path=/"}) {
        EXPECT_NE(set.find(attr), std::string::npos) << attr;
    }
}

TEST_F(FileshareTest, SuccessfulLoginSetsAHardenedSessionCookie) {
    const Reply page = request("GET", "/login");
    const std::string csrf = page.cookie("__Host-login_csrf");
    const Reply r = request("POST", "/login", "__Host-login_csrf=" + csrf,
                            "username=alice&password=wonderland&csrf=" + csrf);
    EXPECT_EQ(r.status, 303);
    EXPECT_EQ(r.header("Location"), "/dashboard");
    std::string session;
    for (const auto& c : r.setCookies()) {
        if (c.starts_with("__Host-session=")) session = c;
    }
    ASSERT_FALSE(session.empty());
    for (const char* attr : {"Secure", "HttpOnly", "SameSite=Lax", "Path=/", "Max-Age="}) {
        EXPECT_NE(session.find(attr), std::string::npos) << attr;
    }
}

TEST_F(FileshareTest, LoginWithoutAMatchingFormTokenIsRefused) {
    const std::string body = "username=alice&password=wonderland&csrf=";
    EXPECT_EQ(request("POST", "/login", "", body + "abc").status, 403) << "no cookie";
    EXPECT_EQ(request("POST", "/login", "__Host-login_csrf=abc", body + "abd").status, 403)
        << "mismatch";
    EXPECT_EQ(request("POST", "/login", "__Host-login_csrf=abc", body + "abc",
                      "Origin: https://evil.example\r\n")
                  .status,
              403)
        << "cross-site";
}

TEST_F(FileshareTest, BrowserFormPostWithItsOriginSucceedsButNullOriginDoesNot) {
    // What a browser sends for the login form under the app's Referrer-Policy.
    const Reply page = request("GET", "/login");
    EXPECT_EQ(page.header("Referrer-Policy"), "same-origin")
        << "no-referrer would make browsers send Origin: null on this very form";
    const std::string csrf = page.cookie("__Host-login_csrf");
    const std::string body = "username=alice&password=wonderland&csrf=" + csrf;
    const Reply ok = request("POST", "/login", "__Host-login_csrf=" + csrf, body,
                             "Origin: https://test.local\r\n");
    EXPECT_EQ(ok.status, 303);
    EXPECT_FALSE(ok.cookie("__Host-session").empty());
    const Reply null =
        request("POST", "/login", "__Host-login_csrf=" + csrf, body, "Origin: null\r\n");
    EXPECT_EQ(null.status, 403);
}

TEST_F(FileshareTest, WrongPasswordAndUnknownUserLookTheSame) {
    for (const auto& [user, password] : std::vector<std::pair<std::string, std::string>>{
             {"alice", "wrong"}, {"nobody", "wonderland"}, {"../alice", "x"}}) {
        const Reply page = request("GET", "/login");
        const std::string csrf = page.cookie("__Host-login_csrf");
        const Reply r = request("POST", "/login", "__Host-login_csrf=" + csrf,
                                std::string("username=")
                                    .append(user)
                                    .append("&password=")
                                    .append(password)
                                    .append("&csrf=")
                                    .append(csrf));
        EXPECT_EQ(r.status, 303) << user;
        EXPECT_EQ(r.header("Location"), "/login?error=invalid") << user;
        EXPECT_TRUE(r.cookie("__Host-session").empty()) << user;
    }
}

// ---- brute force (legacy S3) -----------------------------------------------------------

TEST_F(FileshareTest, AnAccountIsThrottledAfterRepeatedFailures) {
    tweak_ = [](AppConfig& c) { c.loginPerAccount = {.capacity = 3, .refillPerSecond = 1.0 / 60}; };
    startApp();
    for (int i = 0; i < 3; ++i)
        EXPECT_EQ(attempt("alice", "guess" + std::to_string(i)), "/login?error=invalid");

    Reply r;
    attempt("alice", "wonderland", &r);  // even the right password must wait now
    EXPECT_EQ(r.status, 429);
    EXPECT_EQ(r.header("Retry-After"), "60");

    now_.store(now_.load() + std::chrono::seconds(60));
    EXPECT_EQ(attempt("alice", "wonderland"), "/dashboard");
    // A successful sign-in clears the account's budget again.
    for (int i = 0; i < 3; ++i) EXPECT_EQ(attempt("alice", "nope"), "/login?error=invalid") << i;
}

TEST_F(FileshareTest, OneAddressIsThrottledAcrossAccounts) {
    tweak_ = [](AppConfig& c) { c.loginPerAddress = {.capacity = 4, .refillPerSecond = 1.0 / 30}; };
    startApp();
    for (const char* user : {"u1", "u2", "u3", "u4"})
        EXPECT_EQ(attempt(user, "x"), "/login?error=invalid");
    Reply r;
    attempt("alice", "wonderland", &r);
    EXPECT_EQ(r.status, 429) << "spraying many usernames from one address is limited too";
    EXPECT_EQ(r.header("Retry-After"), "30");
}

// ---- pages ------------------------------------------------------------------------------

TEST_F(FileshareTest, SignedOutUsersAreSentToLoginOrRefused) {
    EXPECT_EQ(request("GET", "/dashboard").header("Location"), "/login");
    EXPECT_EQ(request("GET", "/holiday").header("Location"), "/login");
    EXPECT_EQ(request("GET", "/api/session").status, 401);
    EXPECT_EQ(request("GET", "/files/notes.txt").status, 401);
    EXPECT_EQ(request("POST", "/api/holiday/key", "", R"({"api_key":"x"})").status, 401);
}

TEST_F(FileshareTest, PagesAreCompatibleWithAStrictContentSecurityPolicy) {
    const std::string session = login("alice", "wonderland");
    for (const char* page : {"/login", "/dashboard", "/holiday"}) {
        const Reply r = request("GET", page, session);
        EXPECT_EQ(r.body.find("<script>"), std::string::npos) << page << ": inline script";
        EXPECT_EQ(r.body.find("style=\""), std::string::npos) << page << ": inline style";
        EXPECT_NE(r.header("Content-Security-Policy").find("default-src 'self'"), std::string::npos)
            << page;
        EXPECT_FALSE(r.header("Strict-Transport-Security").empty()) << page;
    }
    for (const char* js : {"/assets/dashboard.js", "/assets/holiday.js"}) {
        EXPECT_EQ(request("GET", js).body.find("innerHTML"), std::string::npos) << js;
    }
    EXPECT_EQ(request("GET", "/assets/app.css").header("Content-Type"), "text/css; charset=utf-8");
    EXPECT_EQ(request("GET", "/assets/nope.js").status, 404);
}

// ---- files ------------------------------------------------------------------------------

TEST_F(FileshareTest, SessionListsOnlyTheUsersOwnVisibleFiles) {
    const Reply r = request("GET", "/api/session", login("alice", "wonderland"));
    EXPECT_EQ(r.status, 200);
    EXPECT_NE(r.body.find("\"user\":\"alice\""), std::string::npos);
    EXPECT_NE(r.body.find("notes.txt"), std::string::npos);
    EXPECT_EQ(r.body.find(".hidden"), std::string::npos);
    EXPECT_EQ(r.body.find("secret.txt"), std::string::npos);
    EXPECT_EQ(r.header("Cache-Control"), "no-store");
}

TEST_F(FileshareTest, UsersCannotReachEachOthersFiles) {
    const std::string alice = login("alice", "wonderland");
    EXPECT_EQ(request("GET", "/files/notes.txt", alice).body, "alice's notes");
    for (const char* target :
         {"/files/secret.txt", "/files/../bob/secret.txt", "/files/%2e%2e/bob/secret.txt",
          "/files/..%2fbob%2fsecret.txt", "/download/..%5cbob%5csecret.txt", "/files/.hidden",
          "/files/%2e%2e/%2e%2e/users.txt", "/files/../../secrets/alice.festivo"}) {
        const Reply r = request("GET", target, alice);
        EXPECT_TRUE(r.status == 404 || r.status == 400) << target << " -> " << r.status;
        EXPECT_EQ(r.body.find("secret"), std::string::npos) << target;
    }
    EXPECT_EQ(
        request("GET", "/files/secret.txt", login("bob", "correct+horse+battery+staple")).body,
        "bob's secret");
}

TEST_F(FileshareTest, ViewingIsSandboxedAndDownloadsNameTheFileSafely) {
    const std::string alice = login("alice", "wonderland");
    const Reply view = request("GET", "/files/page.html", alice);
    EXPECT_EQ(view.status, 200);
    EXPECT_NE(view.header("Content-Security-Policy").find("sandbox"), std::string::npos)
        << "a user's HTML must not run script on the app's origin";

    const Reply dl = request("GET", "/download/r%C3%A9sum%C3%A9%202024.pdf", alice);
    EXPECT_EQ(dl.status, 200);
    EXPECT_EQ(
        dl.header("Content-Disposition"),
        "attachment; filename=\"r_sum__2024.pdf\"; filename*=UTF-8''r%C3%A9sum%C3%A9%202024.pdf");
}

// ---- sessions ---------------------------------------------------------------------------

TEST_F(FileshareTest, LogoutNeedsTheCsrfTokenAndEndsTheSession) {
    const std::string session = login("alice", "wonderland");
    EXPECT_EQ(request("POST", "/logout", session).status, 403) << "no token";
    const Reply out =
        request("POST", "/logout", session, "", "X-CSRF-Token: " + csrfFor(session) + "\r\n");
    EXPECT_EQ(out.status, 303);
    EXPECT_EQ(request("GET", "/api/session", session).status, 401) << "the old cookie must be dead";
}

TEST_F(FileshareTest, EachLoginGetsAFreshSession) {
    const std::string first = login("alice", "wonderland");
    const std::string second = login("alice", "wonderland");
    EXPECT_NE(first, second);
    EXPECT_EQ(request("GET", "/api/session", first).status, 200)
        << "a second device doesn't log out the first";
}

TEST_F(FileshareTest, IdleSessionsExpire) {
    startApp(std::chrono::seconds(1));
    const std::string session = login("alice", "wonderland");
    EXPECT_EQ(request("GET", "/api/session", session).status, 200);
    std::this_thread::sleep_for(2100ms);
    EXPECT_EQ(request("GET", "/api/session", session).status, 401);
}

// ---- holiday key ------------------------------------------------------------------------

TEST_F(FileshareTest, TheApiKeyIsStoredOutsideServedFilesAndNeverReturned) {
    const std::string session = login("alice", "wonderland");
    const std::string csrf = csrfFor(session);
    const std::string key = "tok_v3_SECRETKEY123456";
    const std::string hdr = "Content-Type: application/json\r\nX-CSRF-Token: " + csrf + "\r\n";

    EXPECT_EQ(request("POST", "/api/holiday/key", session, R"({"api_key":")" + key + "\"}").status,
              403)
        << "no CSRF token";
    EXPECT_EQ(request("POST", "/api/holiday/key", session, R"({"api_key":")" + key + "\"}",
                      hdr + "Origin: https://evil.example\r\n")
                  .status,
              403)
        << "cross-site";
    EXPECT_EQ(request("POST", "/api/holiday/key", session, R"({"api_key":"bad key!"})", hdr).status,
              400);
    EXPECT_EQ(
        request("POST", "/api/holiday/key", session, R"({"api_key":")" + key + "\"}", hdr).status,
        200);

    const Reply status = request("GET", "/api/holiday/key", session);
    EXPECT_NE(status.body.find("\"configured\":true"), std::string::npos);
    EXPECT_NE(status.body.find("3456"), std::string::npos);
    EXPECT_EQ(status.body.find("SECRETKEY"), std::string::npos) << "only a hint goes back";
    EXPECT_EQ(readFile("secrets/alice.festivo"), key);
    EXPECT_FALSE(std::filesystem::exists(dir_.path() / "user_data/alice/.festivo_key"));
}

// ---- holiday lookup -------------------------------------------------------------------

class HolidayTest : public FileshareTest {
protected:
    void SetUp() override {
        FileshareTest::SetUp();
        session_ = login("alice", "wonderland");
        const std::string hdr =
            "Content-Type: application/json\r\nX-CSRF-Token: " + csrfFor(session_) + "\r\n";
        ASSERT_EQ(request("POST", "/api/holiday/key", session_, R"({"api_key":"tok_v3_GOOD"})", hdr)
                      .status,
                  200);
        // Out of order, with a nested "date"/"name" pair that must not be picked up.
        festivoBody_ = R"({"status":200,"holidays":[
            {"name":"Independence Day","date":"2024-07-04","weekday":{"date":{"name":"Thursday"}}},
            {"name":"New Year's Day","date":"2024-01-01"},
            {"name":"Christmas Day","date":"2024-12-25"}]})";
    }
    // NOLINTNEXTLINE(cppcoreguidelines-non-private-member-variables-in-classes): gtest fixture
    std::string session_;
};

TEST_F(HolidayTest, UsesTheStoredKeyAndPicksTheNextHoliday) {
    const Reply r = request(
        "GET", "/api/holiday/next?country=us&year=2024&as_of=2024-07-01&api_key=EVIL", session_);
    EXPECT_EQ(r.status, 200) << r.body;
    EXPECT_EQ(r.body, R"({"name":"Independence Day","date":"2024-07-04","year":2024})");
    ASSERT_EQ(fetched_.size(), 1U);
    EXPECT_EQ(fetched_[0], "/public-holidays/v3/list?api_key=tok_v3_GOOD&country=US&year=2024")
        << "an api_key in the URL must be ignored (legacy S10)";
}

TEST_F(HolidayTest, WithoutAsOfThePicksTheEarliest) {
    EXPECT_NE(request("GET", "/api/holiday/next?year=2024", session_).body.find("New Year"),
              std::string::npos);
}

TEST_F(HolidayTest, ValidatesInput) {
    EXPECT_EQ(request("GET", "/api/holiday/next?year=2019", session_).status, 400);
    EXPECT_EQ(request("GET", "/api/holiday/next?country=U%24", session_).status, 400);
    EXPECT_EQ(request("GET", "/api/holiday/next?as_of=07%2F01%2F2024", session_).status, 400);
    EXPECT_TRUE(fetched_.empty()) << "invalid input must not reach the upstream";
}

TEST_F(HolidayTest, UpstreamFailuresAreReportedNotEchoed) {
    festivoBody_.reset();
    EXPECT_EQ(request("GET", "/api/holiday/next?year=2024", session_).status, 502);
    festivoBody_ = "<html>maintenance</html>";
    const Reply r = request("GET", "/api/holiday/next?year=2024", session_);
    EXPECT_EQ(r.status, 404);
    EXPECT_EQ(r.body.find("maintenance"), std::string::npos) << "no raw upstream body (legacy S14)";
}

TEST_F(HolidayTest, ARejectedKeyIsReportedAsSuch) {
    festivoStatus_ = 401;
    const Reply r = request("GET", "/api/holiday/next?year=2024", session_);
    EXPECT_EQ(r.status, 400);
    EXPECT_NE(r.body.find("rejected the API key"), std::string::npos) << r.body;
}

}  // namespace
}  // namespace fileshare
