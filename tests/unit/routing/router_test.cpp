#include "hs/routing/router.hpp"

#include "hs/middleware/middleware.hpp"
#include "hs/monitoring/logger.hpp"
#include "hs/monitoring/metrics.hpp"

#include <gtest/gtest.h>

#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

namespace hs::routing {
namespace {

using http::StatusCode;

std::string methodToken(Method method) {
    switch (method) {
        case Method::Get:
            return "GET";
        case Method::Head:
            return "HEAD";
        case Method::Post:
            return "POST";
        case Method::Delete:
            return "DELETE";
        case Method::Options:
            return "OPTIONS";
        default:
            return "PUT";
    }
}

Request makeRequest(Method method, std::string rawPath) {
    Request r;
    r.methodId = method;
    r.method = methodToken(method);
    r.rawPath = std::move(rawPath);
    return r;
}

struct Result {
    int status;
    std::string body;
    Response response;
};

Result run(const Router& router, Method method, std::string rawPath) {
    Request req = makeRequest(method, std::move(rawPath));
    Response res;
    router.handle(req, res);
    return {http::toInt(res.status()), res.body(), res};
}

// Handler that answers with its name and the params it received.
Handler named(std::string name) {
    return [name = std::move(name)](Request& req, Response& res) {
        std::string body = name;
        for (const auto& [k, v] : req.params) body.append(" ").append(k).append("=").append(v);
        res.setBody(body);
    };
}

// ---- matching -----------------------------------------------------------------------

TEST(Router, MatchesStaticRoutesIncludingTheRoot) {
    Router r;
    r.get("/", named("root")).get("/about", named("about")).get("/a/b/c", named("deep"));
    EXPECT_EQ(run(r, Method::Get, "/").body, "root");
    EXPECT_EQ(run(r, Method::Get, "/about").body, "about");
    EXPECT_EQ(run(r, Method::Get, "/a/b/c").body, "deep");
    EXPECT_EQ(run(r, Method::Get, "/a/b").status, 404);
}

TEST(Router, CapturesNamedParameters) {
    Router r;
    r.get("/users/:id/posts/:postId", named("post"));
    EXPECT_EQ(run(r, Method::Get, "/users/42/posts/7").body, "post id=42 postId=7");
}

TEST(Router, ParametersArePercentDecodedPerSegment) {
    Router r;
    r.get("/files/:name", named("file"));
    EXPECT_EQ(run(r, Method::Get, "/files/my%20report.pdf").body, "file name=my report.pdf");
    // An encoded slash stays inside its segment instead of creating a new one.
    EXPECT_EQ(run(r, Method::Get, "/files/a%2Fb").body, "file name=a/b");
    EXPECT_EQ(run(r, Method::Get, "/files/a/b").status, 404);
}

TEST(Router, ParametersNeverMatchEmptySegments) {
    Router r;
    r.get("/users/:id", named("user"));
    EXPECT_EQ(run(r, Method::Get, "/users/").status, 404);
}

TEST(Router, WildcardTakesTheRestOfThePath) {
    Router r;
    r.get("/static/*path", named("static"));
    EXPECT_EQ(run(r, Method::Get, "/static/css/site.css").body, "static path=css/site.css");
    EXPECT_EQ(run(r, Method::Get, "/static/").body, "static path=");
    EXPECT_EQ(run(r, Method::Get, "/static").body, "static path=");
}

TEST(Router, StaticBeatsParameterBeatsWildcard) {
    Router r;
    r.get("/users/new", named("static"));
    r.get("/users/:id", named("param"));
    r.get("/users/*rest", named("wild"));
    EXPECT_EQ(run(r, Method::Get, "/users/new").body, "static");
    EXPECT_EQ(run(r, Method::Get, "/users/42").body, "param id=42");
    EXPECT_EQ(run(r, Method::Get, "/users/42/x").body, "wild rest=42/x");
}

TEST(Router, BacktracksWhenTheMoreSpecificBranchDeadEnds) {
    Router r;
    r.get("/a/b/c", named("abc"));
    r.get("/a/:x/d", named("axd"));
    EXPECT_EQ(run(r, Method::Get, "/a/b/d").body, "axd x=b");  // "/a/b" exists but has no "d"
}

TEST(Router, PicksTheFirstMatchThatAcceptsTheMethod) {
    Router r;
    r.get("/users/new", named("form"));
    r.del("/users/:id", named("delete"));
    EXPECT_EQ(run(r, Method::Delete, "/users/new").body, "delete id=new");
}

TEST(Router, TrailingSlashIsADifferentPath) {
    Router r;
    r.get("/docs", named("docs"));
    EXPECT_EQ(run(r, Method::Get, "/docs/").status, 404);
    r.get("/docs/", named("docs-slash"));
    EXPECT_EQ(run(r, Method::Get, "/docs/").body, "docs-slash");
}

// ---- 404 / 405 / HEAD / OPTIONS -----------------------------------------------------

TEST(Router, UnknownPathIs404AndCanBeCustomised) {
    Router r;
    r.get("/x", named("x"));
    EXPECT_EQ(run(r, Method::Get, "/nope").status, 404);
    r.setNotFound([](Request&, Response& res) {
        res.setStatus(StatusCode::NotFound);
        res.setBody("custom");
    });
    EXPECT_EQ(run(r, Method::Get, "/nope").body, "custom");
}

TEST(Router, WrongMethodIs405WithAnAllowHeader) {
    Router r;
    r.get("/item", named("get")).put("/item", named("put")).del("/item", named("delete"));
    const Result res = run(r, Method::Post, "/item");
    EXPECT_EQ(res.status, 405);
    EXPECT_EQ(res.response.headers().get("allow"), "GET, HEAD, PUT, DELETE, OPTIONS");
}

TEST(Router, AllowListsMethodsFromEveryMatchingPattern) {
    Router r;
    r.get("/users/new", named("form"));
    r.del("/users/:id", named("delete"));
    EXPECT_EQ(run(r, Method::Put, "/users/new").response.headers().get("allow"),
              "GET, HEAD, DELETE, OPTIONS");
}

TEST(Router, CustomMethodNotAllowedGetsTheAllowValue) {
    Router r;
    r.post("/form", named("post"));
    r.setMethodNotAllowed([](Request&, Response& res, std::string_view allow) {
        res.setStatus(StatusCode::MethodNotAllowed);
        res.setBody("use " + std::string(allow));
    });
    EXPECT_EQ(run(r, Method::Get, "/form").body, "use POST, OPTIONS");
}

TEST(Router, HeadFallsBackToGetButAnExplicitHeadWins) {
    Router r;
    r.get("/page", named("get"));
    EXPECT_EQ(run(r, Method::Head, "/page").body, "get");
    r.add(Method::Head, "/page", named("head"));
    EXPECT_EQ(run(r, Method::Head, "/page").body, "head");
}

TEST(Router, OptionsIsAnsweredAutomatically) {
    Router r;
    r.get("/thing", named("get")).post("/thing", named("post"));
    const Result res = run(r, Method::Options, "/thing");
    EXPECT_EQ(res.status, 204);
    EXPECT_EQ(res.response.headers().get("allow"), "GET, HEAD, POST, OPTIONS");
    EXPECT_EQ(run(r, Method::Options, "/missing").status, 404);
}

// ---- registration errors --------------------------------------------------------------

TEST(Router, RejectsMalformedAndConflictingRoutes) {
    Router r;
    EXPECT_THROW(r.get("no-slash", named("x")), std::invalid_argument);
    EXPECT_THROW(r.get("/a/*rest/b", named("x")), std::invalid_argument);
    EXPECT_THROW(r.get("/a/:", named("x")), std::invalid_argument);
    EXPECT_THROW(r.get("/a/:bad-name", named("x")), std::invalid_argument);
    EXPECT_THROW(r.get("/x", Handler{}), std::invalid_argument);
    EXPECT_THROW(r.add(Method::Connect, "/x", named("x")), std::invalid_argument);

    r.get("/users/:id", named("x"));
    EXPECT_THROW(r.get("/users/:id", named("dup")), std::invalid_argument);
    EXPECT_THROW(r.post("/users/:userId", named("x")), std::invalid_argument);
    EXPECT_NO_THROW(r.post("/users/:id", named("x")));
}

// ---- middleware -------------------------------------------------------------------

TEST(Router, MiddlewareRunsInOrderAroundTheHandler) {
    Router r;
    std::vector<std::string> trace;
    r.use([&](Request&, Response&, const Next& next) {
        trace.emplace_back("a-before");
        next();
        trace.emplace_back("a-after");
    });
    r.use([&](Request&, Response&, const Next& next) {
        trace.emplace_back("b-before");
        next();
        trace.emplace_back("b-after");
    });
    r.get("/", [&](Request&, Response&) { trace.emplace_back("handler"); });
    run(r, Method::Get, "/");
    EXPECT_EQ(trace,
              (std::vector<std::string>{"a-before", "b-before", "handler", "b-after", "a-after"}));
}

TEST(Router, MiddlewareCanShortCircuitAndAnnotateRequests) {
    Router r;
    r.use([](Request& req, Response& res, const Next& next) {
        if (!req.headers.contains("authorization")) {
            res = Response(StatusCode::Unauthorized, "login first");
            return;  // handler never runs
        }
        req.setAttribute("user", "ada");
        next();
    });
    bool handlerRan = false;
    r.get("/me", [&](Request& req, Response& res) {
        handlerRan = true;
        res.setBody(std::string(req.attribute("user").value_or("?")));
    });

    EXPECT_EQ(run(r, Method::Get, "/me").status, 401);
    EXPECT_FALSE(handlerRan);

    Request req = makeRequest(Method::Get, "/me");
    req.headers.add("Authorization", "token");
    Response res;
    r.handle(req, res);
    EXPECT_EQ(res.body(), "ada");
}

TEST(Router, MiddlewareAlsoWrapsNotFound) {
    Router r;
    r.use([](Request&, Response& res, const Next& next) {
        next();
        res.setHeader("X-Seen", "yes");
    });
    EXPECT_EQ(run(r, Method::Get, "/missing").response.headers().get("x-seen"), "yes");
}

TEST(Router, CallingNextTwiceIsAnError) {
    Router r;
    r.use([](Request&, Response&, const Next& next) {
        next();
        next();
    });
    r.get("/", named("once"));
    Request req = makeRequest(Method::Get, "/");
    Response res;
    EXPECT_THROW(r.handle(req, res), std::logic_error);
}

TEST(Router, ErrorsPropagateUnlessAnErrorHandlerIsSet) {
    Router r;
    r.get("/boom", [](Request&, Response& res) {
        res.setBody("half-built");
        throw std::runtime_error("secret");
    });
    Request req = makeRequest(Method::Get, "/boom");
    Response res;
    EXPECT_THROW(r.handle(req, res), std::runtime_error);

    r.setErrorHandler([](Request&, Response& res2, const std::exception_ptr&) {
        res2.setStatus(StatusCode::ServiceUnavailable);
        res2.setBody("try later");
    });
    const Result handled = run(r, Method::Get, "/boom");
    EXPECT_EQ(handled.status, 503);
    EXPECT_EQ(handled.body, "try later") << "the half-built response must be discarded";
}

// ---- built-in middleware ------------------------------------------------------------

TEST(SecurityHeaders, AddsDefaultsWithoutOverridingTheHandler) {
    Router r;
    r.use(middleware::securityHeaders());
    r.get("/", [](Request&, Response& res) { res.setHeader("Content-Security-Policy", "mine"); });
    const Result res = run(r, Method::Get, "/");
    const auto& h = res.response.headers();
    EXPECT_EQ(h.get("x-content-type-options"), "nosniff");
    EXPECT_EQ(h.get("x-frame-options"), "DENY");
    EXPECT_EQ(h.get("referrer-policy"), "same-origin");
    EXPECT_EQ(h.get("content-security-policy"), "mine");
    EXPECT_FALSE(h.contains("strict-transport-security")) << "HSTS is opt-in (HTTPS only)";
}

TEST(SecurityHeaders, HstsWhenEnabled) {
    Router r;
    r.use(middleware::securityHeaders(
        {.hstsMaxAge = std::chrono::hours(24 * 365), .hstsIncludeSubdomains = true}));
    r.get("/", named("x"));
    EXPECT_EQ(run(r, Method::Get, "/").response.headers().get("strict-transport-security"),
              "max-age=31536000; includeSubDomains");
}

Response runWithOrigin(const Router& r, Method m, std::string_view origin, bool preflight = false) {
    Request req = makeRequest(m, "/api");
    if (!origin.empty()) req.headers.add("Origin", std::string(origin));
    if (preflight) req.headers.add("Access-Control-Request-Method", "PUT");
    Response res;
    r.handle(req, res);
    return res;
}

TEST(Cors, AllowedOriginGetsHeadersOthersDoNot) {
    Router r;
    r.use(
        middleware::cors({.allowOrigins = {"https://app.example"}, .exposeHeaders = {"X-Total"}}));
    r.get("/api", named("api"));

    const Response ok = runWithOrigin(r, Method::Get, "https://app.example");
    EXPECT_EQ(ok.headers().get("access-control-allow-origin"), "https://app.example");
    EXPECT_EQ(ok.headers().get("vary"), "Origin");
    EXPECT_EQ(ok.headers().get("access-control-expose-headers"), "X-Total");

    const Response other = runWithOrigin(r, Method::Get, "https://evil.example");
    EXPECT_EQ(other.body(), "api") << "the request still runs; the browser hides the response";
    EXPECT_FALSE(other.headers().contains("access-control-allow-origin"));

    const Response sameOrigin = runWithOrigin(r, Method::Get, "");
    EXPECT_FALSE(sameOrigin.headers().contains("access-control-allow-origin"));
}

TEST(Cors, AnswersPreflightWithoutRunningTheHandler) {
    Router r;
    r.use(middleware::cors({.allowOrigins = {"https://app.example"},
                            .allowHeaders = {"Content-Type", "Authorization"},
                            .allowCredentials = true,
                            .maxAge = std::chrono::seconds(60)}));
    bool ran = false;
    r.add(Method::Options, "/api", [&](Request&, Response&) { ran = true; });

    const Response pre = runWithOrigin(r, Method::Options, "https://app.example", true);
    EXPECT_EQ(http::toInt(pre.status()), 204);
    EXPECT_EQ(pre.headers().get("access-control-allow-headers"), "Content-Type, Authorization");
    EXPECT_EQ(pre.headers().get("access-control-allow-credentials"), "true");
    EXPECT_EQ(pre.headers().get("access-control-max-age"), "60");
    EXPECT_FALSE(ran);

    EXPECT_EQ(http::toInt(runWithOrigin(r, Method::Options, "https://evil.example", true).status()),
              403);
}

TEST(Cors, WildcardOriginAndConfigurationErrors) {
    Router r;
    r.use(middleware::cors({.allowOrigins = {"*"}}));
    r.get("/api", named("api"));
    const Response res = runWithOrigin(r, Method::Get, "https://anyone.example");
    EXPECT_EQ(res.headers().get("access-control-allow-origin"), "*");
    EXPECT_FALSE(res.headers().contains("vary"));

    EXPECT_THROW((void)middleware::cors({}), std::invalid_argument);
    EXPECT_THROW((void)middleware::cors({.allowOrigins = {"*"}, .allowCredentials = true}),
                 std::invalid_argument);
}

TEST(RequestLogger, LogsOneLineWithoutTheQueryString) {
    Router r;
    std::vector<std::string> lines;
    r.use(middleware::requestLogger([&](std::string_view line) { lines.emplace_back(line); }));
    r.get("/users/:id", [](Request&, Response& res) { res.setBody("12345"); });

    Request req = makeRequest(Method::Get, "/users/a%22b");
    req.query = "token=SECRET";
    Response res;
    r.handle(req, res);

    ASSERT_EQ(lines.size(), 1U);
    EXPECT_EQ(lines[0].substr(0, lines[0].find(" duration_ms=")),
              R"(method=GET path="/users/a%22b" status=200 bytes=5)");
    EXPECT_EQ(lines[0].find("SECRET"), std::string::npos);
}

TEST(RequestLogger, LogsA500WhenTheHandlerThrows) {
    Router r;
    std::vector<std::string> lines;
    r.use(middleware::requestLogger([&](std::string_view line) { lines.emplace_back(line); }));
    r.get("/boom", [](Request&, Response&) { throw std::runtime_error("x"); });
    Request req = makeRequest(Method::Get, "/boom");
    Response res;
    EXPECT_THROW(r.handle(req, res), std::runtime_error);
    ASSERT_EQ(lines.size(), 1U);
    EXPECT_NE(lines[0].find("status=500"), std::string::npos);
}

TEST(Router, MalformedPercentEncodingIs400) {
    Router r;
    r.get("/files/:name", named("file"));
    EXPECT_EQ(run(r, Method::Get, "/files/%zz").status, 400);
    EXPECT_EQ(run(r, Method::Get, "/files/%4").status, 400);
    EXPECT_EQ(run(r, Method::Get, "/files/ok%21").body, "file name=ok!");
}

TEST(Router, RejectsInvalidOrConflictingWildcardNames) {
    Router r;
    EXPECT_THROW(r.get("/a/*bad-name", named("x")), std::invalid_argument);
    r.get("/s/*path", named("x"));
    EXPECT_THROW(r.post("/s/*other", named("y")), std::invalid_argument);
    EXPECT_NO_THROW(r.post("/s/*path", named("y")));
}

TEST(Cors, ExtendsAnExistingVaryHeaderExactlyOnce) {
    Router r;
    r.use(middleware::cors({.allowOrigins = {"https://app.example"}}));
    r.get("/api", [](Request& req, Response& res) {
        res.setHeader("Vary", req.headers.contains("x-already") ? "origin" : "Accept-Encoding");
        res.setBody("api");
    });
    EXPECT_EQ(runWithOrigin(r, Method::Get, "https://app.example").headers().get("vary"),
              "Accept-Encoding, Origin");

    Request req = makeRequest(Method::Get, "/api");
    req.headers.add("Origin", "https://app.example");
    req.headers.add("X-Already", "1");
    Response res;
    r.handle(req, res);
    EXPECT_EQ(res.headers().get("vary"), "origin") << "already varies by Origin: unchanged";
}

// A handler that throws must still be counted, logged, and leave nothing "in flight";
// otherwise the gauge drifts upward forever and errors vanish from the access log.
TEST(Observability, AThrowingHandlerIsCountedLoggedAndNotLeftInFlight) {
    monitoring::Registry registry;
    std::mutex mutex;
    std::vector<std::string> lines;
    {
        auto logger = std::make_shared<monitoring::Logger>(
            monitoring::Logger::Options{.sink = [&](std::string_view line) {
                const std::scoped_lock lock(mutex);
                lines.emplace_back(line);
            }});
        Router r;
        r.use(middleware::accessLog(logger));
        r.use(middleware::httpMetrics(registry));
        r.post("/boom", [](Request&, Response&) { throw std::runtime_error("x"); });
        Request req = makeRequest(Method::Post, "/boom");
        Response res;
        EXPECT_THROW(r.handle(req, res), std::runtime_error);
    }  // the router and logger are gone: every queued line has been written

    const std::string text = registry.render();
    EXPECT_NE(text.find("hs_http_requests_total{method=\"POST\",code=\"500\"} 1\n"),
              std::string::npos)
        << text;
    EXPECT_NE(text.find("hs_http_requests_in_flight 0\n"), std::string::npos) << text;
    ASSERT_EQ(lines.size(), 1U);
    EXPECT_NE(lines[0].find("method=POST path=/boom status=500"), std::string::npos) << lines[0];
}

}  // namespace
}  // namespace hs::routing
