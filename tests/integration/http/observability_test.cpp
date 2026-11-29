// Request IDs, metrics and access logs over a real HttpServer.

#include "hs/http/server.hpp"
#include "hs/middleware/middleware.hpp"
#include "hs/monitoring/logger.hpp"
#include "hs/monitoring/metrics.hpp"
#include "hs/monitoring/server_metrics.hpp"
#include "hs/routing/router.hpp"

#include <gtest/gtest.h>

#include "sync.hpp"
#include "test_client.hpp"
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using namespace std::chrono_literals;

namespace hs {
namespace {

using test::TestClient;

class Observability : public ::testing::Test {
protected:
    void SetUp() override {
        logger_ = std::make_shared<monitoring::Logger>(
            monitoring::Logger::Options{.sink = [this](std::string_view line) {
                const std::scoped_lock lock(logMutex_);
                logLines_.emplace_back(line);
            }});
        router_.use(middleware::requestId());
        router_.use(middleware::accessLog(logger_));
        router_.use(middleware::httpMetrics(registry_));
        router_.get("/hello", [](http::Request& req, http::Response& res) {
            res.setBody(std::string(req.attribute("request_id").value_or("")));
        });
        router_.get("/metrics", middleware::metricsHandler(registry_));

        http::HttpServerOptions o;
        o.tcp.bind = {"127.0.0.1", 0};
        o.workerThreads = 2;
        server_ = std::make_unique<http::HttpServer>(o, router_.handler());
        monitoring::registerServerMetrics(registry_, *server_);
        server_->start();
    }
    void TearDown() override { server_->stop(); }

    std::string get(const std::string& target, const std::string& extra = "") {
        TestClient c(server_->localEndpoint());
        c.sendAll("GET " + target + " HTTP/1.1\r\nHost: t\r\nConnection: close\r\n" + extra +
                  "\r\n");
        std::string all;
        for (std::string part; !(part = c.recvExactly(65536, 5s)).empty();) all += part;
        return all;
    }
    static std::string header(const std::string& response, const std::string& name) {
        const auto at = response.find("\r\n" + name + ": ");
        if (at == std::string::npos) return {};
        const auto start = at + name.size() + 4;
        return response.substr(start, response.find("\r\n", start) - start);
    }
    static std::string body(const std::string& response) {
        return response.substr(response.find("\r\n\r\n") + 4);
    }

    std::vector<std::string> loggedLines() {
        const std::scoped_lock lock(logMutex_);
        return logLines_;
    }

    // Declaration order matters: members are destroyed in reverse, and the logger's writer
    // thread appends to logLines_ until the last Logger reference (held by the router's
    // middleware and by logger_) goes away. So the log storage is declared first.
    // NOLINTBEGIN(cppcoreguidelines-non-private-member-variables-in-classes): gtest fixture
    monitoring::Registry registry_;
    std::mutex logMutex_;
    std::vector<std::string> logLines_;
    std::shared_ptr<monitoring::Logger> logger_;
    routing::Router router_;
    std::unique_ptr<http::HttpServer> server_;
    // NOLINTEND(cppcoreguidelines-non-private-member-variables-in-classes)
};

TEST_F(Observability, EveryResponseCarriesARequestId) {
    const std::string r = get("/hello");
    const std::string id = header(r, "X-Request-Id");
    ASSERT_EQ(id.size(), 16U);
    EXPECT_EQ(body(r), id) << "the handler sees the same ID";
    EXPECT_NE(header(get("/hello"), "X-Request-Id"), id) << "IDs are per request";
}

TEST_F(Observability, AWellFormedIncomingIdIsKeptAndJunkIsReplaced) {
    EXPECT_EQ(header(get("/hello", "X-Request-Id: trace-abc.123\r\n"), "X-Request-Id"),
              "trace-abc.123");
    const std::string junk =
        header(get("/hello", "X-Request-Id: <script>alert(1)</script>\r\n"), "X-Request-Id");
    EXPECT_EQ(junk.size(), 16U);
    EXPECT_EQ(junk.find('<'), std::string::npos);
}

TEST_F(Observability, MetricsReflectTrafficAndServerCounters) {
    for (int i = 0; i < 3; ++i) (void)get("/hello");
    (void)get("/missing");
    const std::string r = get("/metrics");
    EXPECT_EQ(header(r, "Content-Type"), "text/plain; version=0.0.4; charset=utf-8");
    const std::string text = body(r);
    EXPECT_NE(text.find("hs_http_requests_total{method=\"GET\",code=\"200\"} 3\n"),
              std::string::npos)
        << text;
    EXPECT_NE(text.find("hs_http_requests_total{method=\"GET\",code=\"404\"} 1\n"),
              std::string::npos)
        << text;
    EXPECT_NE(text.find("hs_http_request_duration_seconds_count 4\n"), std::string::npos) << text;
    EXPECT_NE(text.find("hs_connections_accepted_total 5\n"), std::string::npos) << text;
    EXPECT_NE(text.find("# TYPE hs_worker_queue_depth gauge"), std::string::npos);
}

TEST_F(Observability, AccessLogHasOneLinePerRequestWithoutTheQueryString) {
    const std::string r = get("/hello?token=SECRET123");
    // The line is queued before the response is sent; the writer thread delivers it shortly.
    ASSERT_TRUE(test::eventually([&] { return !loggedLines().empty(); }));
    const std::vector<std::string> lines = loggedLines();
    ASSERT_EQ(lines.size(), 1U);
    const std::string& line = lines.front();
    EXPECT_NE(line.find("method=GET path=/hello status=200"), std::string::npos) << line;
    EXPECT_NE(line.find("request_id=" + header(r, "X-Request-Id")), std::string::npos) << line;
    EXPECT_NE(line.find("client=127.0.0.1"), std::string::npos) << line;
    EXPECT_EQ(line.find("SECRET123"), std::string::npos) << "query strings are never logged";
}

TEST(CacheMetrics, ExposeTheStatsFunctionAtScrapeTime) {
    monitoring::Registry registry;
    cache::CacheStats stats{
        .hits = 7, .misses = 3, .evictions = 2, .expirations = 1, .entries = 4, .bytes = 1024};
    monitoring::registerCacheMetrics(registry, "hs_file_cache", [&stats] { return stats; });
    stats.hits = 8;  // read when scraped, not when registered
    const std::string text = registry.render();
    for (const char* want :
         {"# TYPE hs_file_cache_hits_total counter\n", "hs_file_cache_hits_total 8\n",
          "hs_file_cache_misses_total 3\n", "hs_file_cache_evictions_total 2\n",
          "hs_file_cache_expirations_total 1\n", "# TYPE hs_file_cache_entries gauge\n",
          "hs_file_cache_entries 4\n", "hs_file_cache_bytes 1024\n"}) {
        EXPECT_NE(text.find(want), std::string::npos) << want << " missing from:\n" << text;
    }
}

}  // namespace
}  // namespace hs
