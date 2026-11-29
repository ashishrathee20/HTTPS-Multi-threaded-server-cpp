#include "hs/security/rate_limiter.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace hs::security {
namespace {

using namespace std::chrono_literals;
using Clock = RateLimiter::Clock;

// A clock the test moves by hand.
struct FakeClock {
    Clock::time_point t{};
    [[nodiscard]] std::function<Clock::time_point()> fn() {
        return [this] { return t; };
    }
};

TEST(RateLimiter, AllowsABurstThenRefusesWithRetryAfter) {
    FakeClock clock;
    RateLimiter limiter({.capacity = 3, .refillPerSecond = 0.5}, clock.fn());
    for (int i = 0; i < 3; ++i) EXPECT_TRUE(limiter.take("a").allowed) << i;
    const auto refused = limiter.take("a");
    EXPECT_FALSE(refused.allowed);
    EXPECT_EQ(refused.retryAfter, 2s) << "one token at 0.5/s";

    clock.t += 1s;
    EXPECT_FALSE(limiter.take("a").allowed) << "half a token is not enough";
    clock.t += 1s;
    EXPECT_TRUE(limiter.take("a").allowed);
}

TEST(RateLimiter, KeysAreIndependent) {
    FakeClock clock;
    RateLimiter limiter({.capacity = 1, .refillPerSecond = 1}, clock.fn());
    EXPECT_TRUE(limiter.take("10.0.0.1").allowed);
    EXPECT_FALSE(limiter.take("10.0.0.1").allowed);
    EXPECT_TRUE(limiter.take("10.0.0.2").allowed);
}

TEST(RateLimiter, RefillIsCappedAtCapacity) {
    FakeClock clock;
    RateLimiter limiter({.capacity = 2, .refillPerSecond = 10}, clock.fn());
    EXPECT_TRUE(limiter.take("a").allowed);
    clock.t += 1h;  // a long idle period buys a burst of `capacity`, not thousands
    EXPECT_TRUE(limiter.take("a").allowed);
    EXPECT_TRUE(limiter.take("a").allowed);
    EXPECT_FALSE(limiter.take("a").allowed);
}

TEST(RateLimiter, CostAboveCapacityIsNeverAllowed) {
    FakeClock clock;
    RateLimiter limiter({.capacity = 5, .refillPerSecond = 1}, clock.fn());
    const auto d = limiter.take("a", 6);
    EXPECT_FALSE(d.allowed);
    EXPECT_GE(d.retryAfter, 1s);
    EXPECT_TRUE(limiter.take("a", 5).allowed) << "the refused request spent nothing";
}

TEST(RateLimiter, ResetForgetsAKey) {
    FakeClock clock;
    RateLimiter limiter({.capacity = 1, .refillPerSecond = 0.001}, clock.fn());
    EXPECT_TRUE(limiter.take("a").allowed);
    EXPECT_FALSE(limiter.take("a").allowed);
    limiter.reset("a");
    EXPECT_TRUE(limiter.take("a").allowed);
}

TEST(RateLimiter, MemoryIsBoundedUnderAFloodOfDistinctKeys) {
    FakeClock clock;
    RateLimiter limiter({.capacity = 1, .refillPerSecond = 1, .maxKeys = 160}, clock.fn());
    for (int i = 0; i < 20'000; ++i) (void)limiter.take("addr-" + std::to_string(i));
    EXPECT_LE(limiter.size(), 160U);
}

TEST(RateLimiter, ANewcomerIsNeverRefusedForLackOfRoom) {
    // Every stored bucket is drained, so none can be dropped for free: the oldest goes.
    FakeClock clock;
    RateLimiter limiter({.capacity = 1, .refillPerSecond = 0.0001, .maxKeys = 16}, clock.fn());
    for (int i = 0; i < 1000; ++i) {
        EXPECT_TRUE(limiter.take("key-" + std::to_string(i)).allowed) << i;
        clock.t += 1ms;
    }
}

TEST(RateLimiter, ConcurrentTakersNeverExceedTheBudget) {
    // Time frozen: exactly `capacity` of 8000 attempts may succeed, however they race.
    FakeClock clock;
    RateLimiter limiter({.capacity = 100, .refillPerSecond = 1}, clock.fn());
    std::atomic<int> allowed{0};
    std::vector<std::thread> threads;
    threads.reserve(8);
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < 1000; ++i) {
                if (limiter.take("shared").allowed) ++allowed;
            }
        });
    }
    for (auto& th : threads) th.join();
    EXPECT_EQ(allowed.load(), 100);
}

TEST(RateLimiter, RejectsNonsenseConfiguration) {
    EXPECT_THROW(RateLimiter({.capacity = 0}), std::invalid_argument);
    EXPECT_THROW(RateLimiter({.capacity = 1, .refillPerSecond = 0}), std::invalid_argument);
    EXPECT_THROW(RateLimiter({.capacity = 1, .refillPerSecond = 1, .maxKeys = 3}),
                 std::invalid_argument);
}

}  // namespace
}  // namespace hs::security
