#include "hs/cache/lru_cache.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace hs::cache {
namespace {

using namespace std::chrono_literals;
using Cache = LruCache<std::string, std::string>;

// Every entry costs exactly the length of its value.
std::size_t valueBytes(const std::string& /*key*/, const std::string& value) {
    return value.size();
}

// One shard, so eviction order is fully deterministic.
Cache oneShard(std::size_t maxBytes, std::chrono::milliseconds ttl = 0ms,
               std::function<Cache::Clock::time_point()> now = Cache::Clock::now) {
    return {{.maxBytes = maxBytes, .shards = 1, .ttl = ttl}, valueBytes, std::move(now)};
}

TEST(LruCache, StoresAndReturnsValues) {
    Cache c = oneShard(100);
    EXPECT_FALSE(c.get("a").has_value());
    EXPECT_TRUE(c.put("a", "alpha"));
    EXPECT_EQ(c.get("a"), "alpha");
    const auto st = c.stats();
    EXPECT_EQ(st.hits, 1U);
    EXPECT_EQ(st.misses, 1U);
    EXPECT_EQ(st.entries, 1U);
    EXPECT_EQ(st.bytes, 5U);
}

TEST(LruCache, EvictsTheLeastRecentlyUsedToStayWithinBytes) {
    Cache c = oneShard(10);
    c.put("a", "aaaa");  // 4
    c.put("b", "bbbb");  // 8
    (void)c.get("a");    // a is now more recent than b
    c.put("c", "cccc");  // 12 > 10: b goes
    EXPECT_TRUE(c.get("a").has_value());
    EXPECT_FALSE(c.get("b").has_value());
    EXPECT_TRUE(c.get("c").has_value());
    EXPECT_LE(c.stats().bytes, 10U);
    EXPECT_EQ(c.stats().evictions, 1U);
}

TEST(LruCache, AnEntryLargerThanTheBudgetIsNotStoredAndFlushesNothing) {
    Cache c = oneShard(10);
    c.put("small", "1234");
    EXPECT_FALSE(c.put("huge", std::string(11, 'x')));
    EXPECT_TRUE(c.get("small").has_value()) << "a single oversized item must not empty the cache";
}

TEST(LruCache, ReplacingAKeyAdjustsTheByteCount) {
    Cache c = oneShard(100);
    c.put("k", std::string(40, 'a'));
    c.put("k", std::string(10, 'b'));
    EXPECT_EQ(c.stats().bytes, 10U);
    EXPECT_EQ(c.stats().entries, 1U);
    EXPECT_EQ(c.get("k"), std::string(10, 'b'));
}

TEST(LruCache, EntriesExpireAfterTheTtl) {
    Cache::Clock::time_point now{};
    Cache c = oneShard(100, 1000ms, [&] { return now; });
    c.put("k", "v");
    now += 999ms;
    EXPECT_TRUE(c.get("k").has_value());
    now += 1ms;
    EXPECT_FALSE(c.get("k").has_value());
    EXPECT_EQ(c.stats().expirations, 1U);
    EXPECT_EQ(c.stats().entries, 0U) << "an expired entry is removed, not just hidden";
}

TEST(LruCache, EraseAndClear) {
    Cache c = oneShard(100);
    c.put("a", "1");
    c.put("b", "2");
    EXPECT_TRUE(c.erase("a"));
    EXPECT_FALSE(c.erase("a"));
    c.clear();
    EXPECT_EQ(c.stats().entries, 0U);
    EXPECT_EQ(c.stats().bytes, 0U);
}

TEST(LruCache, RejectsNonsenseConfiguration) {
    EXPECT_THROW(Cache({.maxBytes = 100, .shards = 0}, valueBytes), std::invalid_argument);
    EXPECT_THROW(Cache({.maxBytes = 4, .shards = 16}, valueBytes), std::invalid_argument);
    EXPECT_THROW(Cache({}, nullptr), std::invalid_argument);
}

TEST(LruCache, ConcurrentUseKeepsEveryInvariant) {
    // Run under TSan: mixed readers and writers on overlapping keys.
    Cache c({.maxBytes = 4096, .shards = 8}, valueBytes);
    std::vector<std::thread> threads;
    threads.reserve(8);
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < 5000; ++i) {
                const std::string key = "k" + std::to_string((i * 7 + t) % 300);
                if (i % 3 == 0) {
                    c.put(key, std::string(static_cast<std::size_t>(1 + (i % 64)), 'x'));
                } else if (const auto v = c.get(key)) {
                    ASSERT_FALSE(v->empty());
                    ASSERT_EQ(v->find_first_not_of('x'), std::string::npos);
                }
            }
        });
    }
    for (auto& th : threads) th.join();
    const auto st = c.stats();
    EXPECT_LE(st.bytes, 4096U);
    EXPECT_EQ(st.hits + st.misses, (8U * 5000U) - (8U * ((5000U + 2) / 3)))
        << "every get counted exactly once";
}

}  // namespace
}  // namespace hs::cache
