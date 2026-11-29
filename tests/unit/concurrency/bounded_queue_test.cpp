#include "hs/concurrency/bounded_queue.hpp"

#include <gtest/gtest.h>

#include "sync.hpp"
#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace hs::concurrency {
namespace {

using namespace std::chrono_literals;

TEST(BoundedQueue, ZeroCapacityIsRejected) {
    EXPECT_THROW(BoundedQueue<int>(0), std::invalid_argument);
}

TEST(BoundedQueue, IsFifo) {
    BoundedQueue<int> q(4);
    for (int i = 0; i < 4; ++i) ASSERT_EQ(q.tryPush(int{i}), PushResult::Ok);
    for (int i = 0; i < 4; ++i) EXPECT_EQ(q.pop(), i);
    EXPECT_EQ(q.size(), 0U);
}

// These two tests deliberately read a value after std::move: the API promises that a
// *failed* push leaves its argument untouched, and that is exactly what they check.
// NOLINTBEGIN(bugprone-use-after-move,hicpp-invalid-access-moved)
TEST(BoundedQueue, TryPushWhenFullFailsWithoutConsumingTheValue) {
    BoundedQueue<std::string> q(1);
    ASSERT_EQ(q.tryPush(std::string("first")), PushResult::Ok);

    std::string second = "second, long enough to defeat the small-string optimisation";
    EXPECT_EQ(q.tryPush(std::move(second)), PushResult::Full);
    // The caller still owns the value, e.g. to reply "busy" for that request.
    EXPECT_EQ(second, "second, long enough to defeat the small-string optimisation");
    EXPECT_EQ(q.size(), 1U);
}

TEST(BoundedQueue, PushAfterCloseFailsWithoutConsumingTheValue) {
    BoundedQueue<std::unique_ptr<int>> q(4);
    q.close();
    auto p = std::make_unique<int>(7);
    EXPECT_EQ(q.tryPush(std::move(p)), PushResult::Closed);
    EXPECT_FALSE(q.push(std::move(p)));
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(*p, 7);
}
// NOLINTEND(bugprone-use-after-move,hicpp-invalid-access-moved)

TEST(BoundedQueue, CloseLetsConsumersDrainThenReturnsNullopt) {
    BoundedQueue<int> q(4);
    ASSERT_EQ(q.tryPush(1), PushResult::Ok);
    ASSERT_EQ(q.tryPush(2), PushResult::Ok);
    q.close();
    EXPECT_TRUE(q.closed());
    EXPECT_EQ(q.pop(), 1);
    EXPECT_EQ(q.pop(), 2);
    EXPECT_EQ(q.pop(), std::nullopt);
    EXPECT_EQ(q.pop(), std::nullopt);  // stays drained
}

TEST(BoundedQueue, TryPopOnEmptyReturnsNullopt) {
    BoundedQueue<int> q(1);
    EXPECT_EQ(q.tryPop(), std::nullopt);
    ASSERT_EQ(q.tryPush(5), PushResult::Ok);
    EXPECT_EQ(q.tryPop(), 5);
}

TEST(BoundedQueue, SupportsMoveOnlyTypes) {
    BoundedQueue<std::unique_ptr<int>> q(2);
    ASSERT_TRUE(q.push(std::make_unique<int>(42)));
    const std::unique_ptr<int> out = q.pop().value_or(nullptr);
    ASSERT_NE(out, nullptr);
    EXPECT_EQ(*out, 42);
}

TEST(BoundedQueue, BlockingPushWaitsForSpace) {
    BoundedQueue<int> q(1);
    ASSERT_EQ(q.tryPush(1), PushResult::Ok);

    std::atomic<bool> pushed{false};
    std::thread producer([&] {
        EXPECT_TRUE(q.push(2));
        pushed = true;
    });

    std::this_thread::sleep_for(50ms);
    EXPECT_FALSE(pushed.load()) << "push() must block while the queue is full";

    EXPECT_EQ(q.pop(), 1);  // frees a slot
    producer.join();
    EXPECT_TRUE(pushed.load());
    EXPECT_EQ(q.pop(), 2);
}

TEST(BoundedQueue, CloseWakesBlockedProducers) {
    BoundedQueue<int> q(1);
    ASSERT_EQ(q.tryPush(1), PushResult::Ok);

    std::atomic<int> failures{0};
    std::vector<std::thread> producers;
    producers.reserve(3);
    for (int i = 0; i < 3; ++i) {
        producers.emplace_back([&] {
            if (!q.push(99)) ++failures;
        });
    }
    std::this_thread::sleep_for(20ms);
    q.close();
    for (auto& t : producers) t.join();
    EXPECT_EQ(failures.load(), 3);
    EXPECT_EQ(q.size(), 1U);  // nothing slipped in after close
}

TEST(BoundedQueue, CloseWakesBlockedConsumers) {
    BoundedQueue<int> q(1);
    std::atomic<int> empties{0};
    std::vector<std::thread> consumers;
    consumers.reserve(3);
    for (int i = 0; i < 3; ++i) {
        consumers.emplace_back([&] {
            if (!q.pop().has_value()) ++empties;
        });
    }
    std::this_thread::sleep_for(20ms);
    q.close();
    for (auto& t : consumers) t.join();
    EXPECT_EQ(empties.load(), 3);
}

TEST(BoundedQueue, TakeAllEmptiesTheQueueAndUnblocksProducers) {
    BoundedQueue<int> q(2);
    ASSERT_EQ(q.tryPush(1), PushResult::Ok);
    ASSERT_EQ(q.tryPush(2), PushResult::Ok);

    std::thread producer([&] { EXPECT_TRUE(q.push(3)); });
    std::this_thread::sleep_for(20ms);

    const auto taken = q.takeAll();
    producer.join();
    ASSERT_EQ(taken.size(), 2U);
    EXPECT_EQ(taken[0], 1);
    EXPECT_EQ(taken[1], 2);
    EXPECT_EQ(q.pop(), 3);
}

// Several producers and consumers: every item is delivered exactly once, and the
// queue never holds more than its capacity.
TEST(BoundedQueue, ManyProducersManyConsumersDeliverEachItemExactlyOnce) {
    constexpr int kProducers = 4;
    constexpr int kConsumers = 4;
    constexpr int kPerProducer = 20000;
    constexpr std::size_t kCapacity = 16;
    BoundedQueue<int> q(kCapacity);

    std::vector<std::atomic<int>> seen(static_cast<std::size_t>(kProducers * kPerProducer));
    std::atomic<std::size_t> maxSize{0};

    std::vector<std::thread> consumers;
    consumers.reserve(kConsumers);
    for (int c = 0; c < kConsumers; ++c) {
        consumers.emplace_back([&] {
            while (auto v = q.pop()) {
                seen[static_cast<std::size_t>(*v)].fetch_add(1);
                const std::size_t s = q.size();
                std::size_t prev = maxSize.load();
                while (s > prev && !maxSize.compare_exchange_weak(prev, s)) {
                }
            }
        });
    }
    std::vector<std::thread> producers;
    producers.reserve(kProducers);
    for (int p = 0; p < kProducers; ++p) {
        producers.emplace_back([&, p] {
            for (int i = 0; i < kPerProducer; ++i) ASSERT_TRUE(q.push((p * kPerProducer) + i));
        });
    }
    for (auto& t : producers) t.join();
    q.close();
    for (auto& t : consumers) t.join();

    int missing = 0;
    int duplicated = 0;
    for (const auto& n : seen) {
        if (n.load() == 0) ++missing;
        if (n.load() > 1) ++duplicated;
    }
    EXPECT_EQ(missing, 0);
    EXPECT_EQ(duplicated, 0);
    EXPECT_LE(maxSize.load(), kCapacity);
}

}  // namespace
}  // namespace hs::concurrency
