#include "hs/monitoring/logger.hpp"

#include <gtest/gtest.h>

#include "sync.hpp"
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace hs::monitoring {
namespace {

using namespace std::chrono;

// Collects lines written by the logger's thread.
struct Capture {
    std::mutex mutex;
    std::vector<std::string> lines;
    Logger::Sink sink() {
        return [this](std::string_view line) {
            const std::scoped_lock lock(mutex);
            lines.emplace_back(line);
        };
    }
    std::vector<std::string> snapshot() {
        const std::scoped_lock lock(mutex);
        return lines;
    }
};

const auto kFixedClock = [] {
    return sys_days{year{2026} / November / 29} + hours{5} + minutes{34} + milliseconds{49123};
};

TEST(Logger, FormatsOneLogfmtLine) {
    const Logger log({.sink = [](std::string_view) {}, .clock = kFixedClock});
    EXPECT_EQ(
        log.format(LogLevel::Info, "request served",
                   {{"method", "GET"}, {"status", "200"}, {"path", "/a b"}}),
        R"(ts=2026-11-29T05:34:49.123Z level=info msg="request served" method=GET status=200 path="/a b")");
}

TEST(Logger, DataCannotForgeLinesOrFields) {
    const Logger log({.sink = [](std::string_view) {}, .clock = kFixedClock});
    const std::string line = log.format(LogLevel::Warn, "x",
                                        {{"user", "eve\nts=fake level=error msg=\"owned\""},
                                         {"bad key=1", "v"},
                                         {"ctl", std::string("a\x01"
                                                             "b")}});
    EXPECT_EQ(line.find('\n'), std::string::npos) << "no raw newline may reach the log";
    EXPECT_NE(line.find(R"(user="eve\nts=fake level=error msg=\"owned\"")"), std::string::npos)
        << line;
    EXPECT_NE(line.find("bad_key_1=v"), std::string::npos) << "keys are sanitized too: " << line;
    EXPECT_NE(line.find(R"(ctl="a\u0001b")"), std::string::npos) << line;
}

TEST(Logger, RedactsSecretsByFieldName) {
    const Logger log({.sink = [](std::string_view) {}, .clock = kFixedClock});
    const std::string line = log.format(LogLevel::Info, "login",
                                        {{"user", "alice"},
                                         {"password", "hunter2"},
                                         {"Authorization", "Bearer abc"},
                                         {"session_token", "deadbeef"},
                                         {"festivo_api_key", "tok_v3"}});
    for (const char* secret : {"hunter2", "Bearer", "deadbeef", "tok_v3"}) {
        EXPECT_EQ(line.find(secret), std::string::npos) << secret << " leaked: " << line;
    }
    EXPECT_NE(line.find("user=alice"), std::string::npos);
    EXPECT_NE(line.find("password=[REDACTED]"), std::string::npos);
}

TEST(Logger, WritesAsynchronouslyAndDrainsOnDestruction) {
    Capture cap;
    {
        Logger log({.minLevel = LogLevel::Info, .queueCapacity = 1024, .sink = cap.sink()});
        log.debug("filtered out");
        for (int i = 0; i < 500; ++i) log.info("event", {{"i", std::to_string(i)}});
    }  // destructor writes everything still queued
    const auto lines = cap.snapshot();
    ASSERT_EQ(lines.size(), 500U);
    EXPECT_NE(lines.front().find("i=0"), std::string::npos);
    EXPECT_NE(lines.back().find("i=499"), std::string::npos) << "order is preserved";
}

TEST(Logger, AStuckSinkCostsDroppedLinesNeverABlockedCaller) {
    test::Gate release;
    std::atomic<int> written{0};
    auto log =
        std::make_unique<Logger>(Logger::Options{.queueCapacity = 4, .sink = [&](std::string_view) {
                                                     release.wait();
                                                     ++written;
                                                 }});
    const auto start = steady_clock::now();
    for (int i = 0; i < 100; ++i) log->info("spam");
    EXPECT_LT(steady_clock::now() - start, seconds(1)) << "logging must never wait for the sink";
    const std::uint64_t dropped = log->dropped();
    EXPECT_GE(dropped, 95U);  // at most 1 held by the stuck sink + 4 queued
    release.open();
    log.reset();  // drains the queue
    EXPECT_EQ(static_cast<std::uint64_t>(written.load()) + dropped, 100U)
        << "every line not dropped is eventually written";
}

TEST(Logger, ManyThreadsLoseNothingWhenThereIsRoom) {
    Capture cap;
    {
        Logger log({.queueCapacity = 100000, .sink = cap.sink()});
        std::vector<std::thread> threads;
        threads.reserve(8);
        for (int t = 0; t < 8; ++t) {
            threads.emplace_back([&] {
                for (int i = 0; i < 1000; ++i) log.info("x");
            });
        }
        for (auto& th : threads) th.join();
        EXPECT_EQ(log.dropped(), 0U);
    }
    EXPECT_EQ(cap.snapshot().size(), 8000U);
}

}  // namespace
}  // namespace hs::monitoring
