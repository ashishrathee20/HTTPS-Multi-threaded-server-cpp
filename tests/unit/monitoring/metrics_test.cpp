#include "hs/monitoring/metrics.hpp"

#include <gtest/gtest.h>

#include <limits>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace hs::monitoring {
namespace {

TEST(Metrics, RendersThePrometheusTextFormat) {
    Registry r;
    r.counter("app_requests_total", "Requests served").inc(3);
    r.gauge("app_temperature", "Current temperature").set(-1.5);
    auto& h = r.histogram("app_latency_seconds", "Latency", {0.1, 1});
    h.observe(0.0625);  // exactly representable values: the sum is exact
    h.observe(0.5);
    h.observe(7);
    auto& fam = r.counterFamily("app_hits_total", "Hits by route", {"route"});
    fam.with({"/b"}).inc();
    fam.with({"/a"}).inc(2);
    r.callback("app_open_files", "Open files", MetricType::Gauge, [] { return 12.0; });

    EXPECT_EQ(r.render(),
              "# HELP app_requests_total Requests served\n"
              "# TYPE app_requests_total counter\n"
              "app_requests_total 3\n"
              "# HELP app_temperature Current temperature\n"
              "# TYPE app_temperature gauge\n"
              "app_temperature -1.5\n"
              "# HELP app_latency_seconds Latency\n"
              "# TYPE app_latency_seconds histogram\n"
              "app_latency_seconds_bucket{le=\"0.1\"} 1\n"
              "app_latency_seconds_bucket{le=\"1\"} 2\n"
              "app_latency_seconds_bucket{le=\"+Inf\"} 3\n"
              "app_latency_seconds_sum 7.5625\n"
              "app_latency_seconds_count 3\n"
              "# HELP app_hits_total Hits by route\n"
              "# TYPE app_hits_total counter\n"
              "app_hits_total{route=\"/a\"} 2\n"
              "app_hits_total{route=\"/b\"} 1\n"
              "# HELP app_open_files Open files\n"
              "# TYPE app_open_files gauge\n"
              "app_open_files 12\n");
}

TEST(Metrics, HistogramBucketsAreInclusiveUpperBounds) {
    Histogram h({1, 2});
    h.observe(1);    // le="1"
    h.observe(1.5);  // le="2"
    h.observe(2);    // le="2"
    const auto s = h.snapshot();
    ASSERT_EQ(s.cumulative.size(), 3U);
    EXPECT_EQ(s.cumulative[0], 1U);
    EXPECT_EQ(s.cumulative[1], 3U);
    EXPECT_EQ(s.cumulative[2], 3U);
    EXPECT_EQ(s.count, 3U);
}

TEST(Metrics, LabelValuesAreEscaped) {
    Registry r;
    r.counterFamily("x_total", "x", {"path"}).with({"a\"b\\c\nd"}).inc();
    EXPECT_NE(r.render().find(R"(x_total{path="a\"b\\c\nd"} 1)"), std::string::npos) << r.render();
}

TEST(Metrics, RejectsInvalidOrDuplicateNames) {
    Registry r;
    EXPECT_THROW((void)r.counter("9starts_with_digit", "x"), std::invalid_argument);
    EXPECT_THROW((void)r.counter("has-dash", "x"), std::invalid_argument);
    EXPECT_THROW((void)r.counter("ok", "two\nlines"), std::invalid_argument);
    EXPECT_THROW((void)r.counterFamily("ok_total", "x", {"__reserved"}), std::invalid_argument);
    EXPECT_THROW((void)r.histogramFamily("h", "x", {"le"}, {1}), std::invalid_argument);
    (void)r.counter("dup", "x");
    EXPECT_THROW((void)r.gauge("dup", "x"), std::invalid_argument);
    EXPECT_THROW((void)Histogram({2, 1}), std::invalid_argument);
    EXPECT_THROW((void)r.counterFamily("f_total", "x", {"a", "b"}).with({"only-one"}),
                 std::invalid_argument);
}

TEST(Metrics, ConcurrentUpdatesAreExact) {
    Registry r;
    auto& c = r.counter("c_total", "c");
    auto& h = r.histogram("h_seconds", "h", {0.5});
    auto& fam = r.counterFamily("f_total", "f", {"k"});
    std::vector<std::thread> threads;
    threads.reserve(8);
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < 10000; ++i) {
                c.inc();
                h.observe(i % 2 == 0 ? 0.1 : 1.0);
                fam.with({std::to_string(t % 2)}).inc();
            }
        });
    }
    for (auto& th : threads) th.join();
    EXPECT_EQ(c.value(), 80000.0);
    const auto s = h.snapshot();
    EXPECT_EQ(s.count, 80000U);
    EXPECT_EQ(s.cumulative[0], 40000U);
    EXPECT_EQ(fam.with({"0"}).value() + fam.with({"1"}).value(), 80000.0);
}

TEST(Metrics, HistogramFamiliesPutLeAfterTheirOwnLabels) {
    Registry r;
    auto& fam = r.histogramFamily("app_op_seconds", "Op latency", {"op"}, {0.5});
    fam.with({"read"}).observe(0.25);
    fam.with({"read"}).observe(2);
    const std::string text = r.render();
    for (const char* want :
         {"# TYPE app_op_seconds histogram\n", "app_op_seconds_bucket{op=\"read\",le=\"0.5\"} 1\n",
          "app_op_seconds_bucket{op=\"read\",le=\"+Inf\"} 2\n",
          "app_op_seconds_sum{op=\"read\"} 2.25\n", "app_op_seconds_count{op=\"read\"} 2\n"}) {
        EXPECT_NE(text.find(want), std::string::npos) << want << " missing from:\n" << text;
    }
    EXPECT_THROW(r.histogramFamily("bad_a", "x", {"le"}, {1}), std::invalid_argument)
        << "'le' is reserved for the bucket bound";
    EXPECT_THROW(r.histogramFamily("bad_b", "x", {"op"}, {2, 1}), std::invalid_argument)
        << "bounds must increase";
}

TEST(Metrics, SpecialValuesAndHelpTextAreSpelledOutSafely) {
    Registry r;
    r.gauge("g_nan", "x").set(std::numeric_limits<double>::quiet_NaN());
    r.gauge("g_pos", "x").set(std::numeric_limits<double>::infinity());
    r.gauge("g_neg", "x").set(-std::numeric_limits<double>::infinity());
    r.counter("c_help", R"(files under C:\data)").inc();
    const std::string text = r.render();
    for (const char* want :
         {"g_nan NaN\n", "g_pos +Inf\n", "g_neg -Inf\n", R"(# HELP c_help files under C:\\data)"}) {
        EXPECT_NE(text.find(want), std::string::npos) << want << " missing from:\n" << text;
    }
    EXPECT_THROW(r.counter("c_two_lines", "a\nb"), std::invalid_argument)
        << "a newline in HELP would end the line early";
}

}  // namespace
}  // namespace hs::monitoring
