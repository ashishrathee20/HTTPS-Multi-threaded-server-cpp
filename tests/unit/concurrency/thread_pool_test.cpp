#include "hs/concurrency/thread_pool.hpp"

#include <gtest/gtest.h>

#include "sync.hpp"
#include <atomic>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

namespace hs::concurrency {
namespace {

using namespace std::chrono_literals;
using test::eventually;
using test::Gate;

// Occupies every worker of `pool` with a task that waits on `gate`, and returns once
// all of them are running, so the queue state that follows is deterministic.
void occupyAllWorkers(ThreadPool& pool, const Gate& gate) {
    const std::size_t n = pool.stats().threads;
    for (std::size_t i = 0; i < n; ++i) {
        ASSERT_EQ(pool.trySubmit([&gate] { gate.wait(); }), SubmitStatus::Accepted);
    }
    ASSERT_TRUE(eventually([&] { return pool.stats().busy == n; }));
}

TEST(ThreadPool, RunsEverySubmittedTask) {
    std::atomic<int> count{0};
    {
        ThreadPool pool({.threads = 4, .queueCapacity = 64});
        for (int i = 0; i < 1000; ++i) ASSERT_TRUE(pool.submit([&] { ++count; }));
        pool.shutdown();
        EXPECT_EQ(pool.stats().completed, 1000U);
    }
    EXPECT_EQ(count.load(), 1000);
}

TEST(ThreadPool, ZeroThreadsMeansHardwareConcurrency) {
    const ThreadPool pool({.threads = 0, .queueCapacity = 1});
    EXPECT_GE(pool.stats().threads, 1U);
}

TEST(ThreadPool, ZeroQueueCapacityIsRejected) {
    EXPECT_THROW(ThreadPool({.threads = 1, .queueCapacity = 0}), std::invalid_argument);
}

TEST(ThreadPool, TasksRunInParallel) {
    constexpr int kThreads = 4;
    ThreadPool pool({.threads = kThreads, .queueCapacity = 8});
    std::atomic<int> arrived{0};
    std::atomic<int> sawAllConcurrently{0};
    for (int i = 0; i < kThreads; ++i) {
        ASSERT_EQ(pool.trySubmit([&] {
            ++arrived;
            // Only succeeds if all four tasks are inside the pool at the same time.
            if (eventually([&] { return arrived.load() == kThreads; })) ++sawAllConcurrently;
        }),
                  SubmitStatus::Accepted);
    }
    pool.shutdown();
    EXPECT_EQ(sawAllConcurrently.load(), kThreads);
}

TEST(ThreadPool, TrySubmitReportsQueueFullWhenSaturated) {
    ThreadPool pool({.threads = 1, .queueCapacity = 2});
    Gate gate;
    occupyAllWorkers(pool, gate);

    std::atomic<int> ran{0};
    EXPECT_EQ(pool.trySubmit([&] { ++ran; }), SubmitStatus::Accepted);
    EXPECT_EQ(pool.trySubmit([&] { ++ran; }), SubmitStatus::Accepted);
    EXPECT_EQ(pool.trySubmit([&] { ++ran; }), SubmitStatus::QueueFull);
    EXPECT_EQ(pool.trySubmit([&] { ++ran; }), SubmitStatus::QueueFull);

    const auto s = pool.stats();
    EXPECT_EQ(s.queued, 2U);
    EXPECT_EQ(s.busy, 1U);
    EXPECT_EQ(s.rejected, 2U);

    gate.open();
    pool.shutdown();
    EXPECT_EQ(ran.load(), 2);
    EXPECT_EQ(pool.stats().completed, 3U);  // the gate task + the two accepted ones
}

TEST(ThreadPool, BlockingSubmitWaitsForSpace) {
    ThreadPool pool({.threads = 1, .queueCapacity = 1});
    Gate gate;
    occupyAllWorkers(pool, gate);
    ASSERT_EQ(pool.trySubmit([] {}), SubmitStatus::Accepted);  // queue now full

    std::atomic<bool> submitted{false};
    std::thread producer([&] {
        EXPECT_TRUE(pool.submit([] {}));
        submitted = true;
    });
    std::this_thread::sleep_for(50ms);
    EXPECT_FALSE(submitted.load());

    gate.open();
    producer.join();
    EXPECT_TRUE(submitted.load());
}

TEST(ThreadPool, ExceptionsAreContainedAndCounted) {
    ThreadPool pool({.threads = 1, .queueCapacity = 8});
    std::atomic<bool> laterTaskRan{false};
    ASSERT_EQ(pool.trySubmit([] { throw std::runtime_error("boom"); }), SubmitStatus::Accepted);
    ASSERT_EQ(pool.trySubmit([] { throw 42; }),
              SubmitStatus::Accepted);  // NOLINT(hicpp-exception-baseclass)
    ASSERT_EQ(pool.trySubmit([&] { laterTaskRan = true; }), SubmitStatus::Accepted);
    pool.shutdown();

    EXPECT_TRUE(laterTaskRan.load()) << "a throwing task must not kill its worker";
    EXPECT_EQ(pool.stats().failed, 2U);
    EXPECT_EQ(pool.stats().completed, 1U);
}

TEST(ThreadPool, ShutdownFinishRunsEveryQueuedTask) {
    ThreadPool pool({.threads = 1, .queueCapacity = 16});
    Gate gate;
    occupyAllWorkers(pool, gate);
    std::atomic<int> ran{0};
    for (int i = 0; i < 10; ++i) ASSERT_EQ(pool.trySubmit([&] { ++ran; }), SubmitStatus::Accepted);

    std::thread stopper([&] { pool.shutdown(ShutdownMode::Finish); });
    std::this_thread::sleep_for(20ms);
    gate.open();
    stopper.join();
    EXPECT_EQ(ran.load(), 10);
    EXPECT_EQ(pool.stats().discarded, 0U);
}

TEST(ThreadPool, ShutdownDiscardDropsQueuedTasksAndReleasesTheirCaptures) {
    ThreadPool pool({.threads = 1, .queueCapacity = 16});
    Gate gate;
    occupyAllWorkers(pool, gate);

    auto resource = std::make_shared<int>(0);  // stands in for a Connection
    std::atomic<int> ran{0};
    for (int i = 0; i < 5; ++i) {
        ASSERT_EQ(pool.trySubmit([&ran, resource] { ++ran; }), SubmitStatus::Accepted);
    }
    EXPECT_EQ(resource.use_count(), 6);

    std::thread stopper([&] { pool.shutdown(ShutdownMode::Discard); });
    // The discard happens before the join, i.e. while the worker is still held.
    ASSERT_TRUE(eventually([&] { return pool.stats().discarded == 5; }));
    EXPECT_EQ(resource.use_count(), 1) << "dropped tasks must release what they captured";
    gate.open();
    stopper.join();

    EXPECT_EQ(ran.load(), 0);
    EXPECT_EQ(pool.stats().completed, 1U);  // only the gate task
}

TEST(ThreadPool, SubmitAfterShutdownIsRefused) {
    ThreadPool pool({.threads = 2, .queueCapacity = 4});
    pool.shutdown();
    EXPECT_EQ(pool.trySubmit([] {}), SubmitStatus::ShuttingDown);
    EXPECT_FALSE(pool.submit([] {}));
    EXPECT_EQ(pool.stats().rejected, 0U) << "refusals during shutdown are not overload";
}

TEST(ThreadPool, ShutdownWakesABlockedSubmitter) {
    ThreadPool pool({.threads = 1, .queueCapacity = 1});
    Gate gate;
    occupyAllWorkers(pool, gate);
    ASSERT_EQ(pool.trySubmit([] {}), SubmitStatus::Accepted);  // queue full

    std::atomic<int> result{-1};
    std::thread producer([&] { result = pool.submit([] {}) ? 1 : 0; });
    std::this_thread::sleep_for(20ms);
    ASSERT_EQ(result.load(), -1);

    std::thread stopper([&] { pool.shutdown(); });
    ASSERT_TRUE(eventually([&] { return result.load() != -1; }));
    EXPECT_EQ(result.load(), 0);
    gate.open();
    stopper.join();
    producer.join();
}

TEST(ThreadPool, ShutdownIsIdempotentAndSafeFromManyThreads) {
    ThreadPool pool({.threads = 4, .queueCapacity = 64});
    std::atomic<int> ran{0};
    for (int i = 0; i < 50; ++i) ASSERT_TRUE(pool.submit([&] { ++ran; }));

    std::vector<std::thread> stoppers;
    stoppers.reserve(4);
    for (int i = 0; i < 4; ++i) stoppers.emplace_back([&] { pool.shutdown(); });
    for (auto& t : stoppers) t.join();
    pool.shutdown();
    EXPECT_EQ(ran.load(), 50);
}

TEST(ThreadPool, ShutdownFromOwnWorkerThrowsInsteadOfDeadlocking) {
    ThreadPool pool({.threads = 1, .queueCapacity = 1});
    std::atomic<bool> threwLogicError{false};
    ASSERT_TRUE(pool.submit([&] {
        try {
            pool.shutdown();
        } catch (const std::logic_error&) {
            threwLogicError = true;
        }
    }));
    pool.shutdown();
    EXPECT_TRUE(threwLogicError.load());
}

TEST(ThreadPool, IsWorkerThreadIdentifiesOnlyItsOwnWorkers) {
    ThreadPool a({.threads = 1, .queueCapacity = 1});
    ThreadPool b({.threads = 1, .queueCapacity = 1});
    std::atomic<int> insideA{-1};
    std::atomic<int> bFromA{-1};
    ASSERT_TRUE(a.submit([&] {
        insideA = a.isWorkerThread() ? 1 : 0;
        bFromA = b.isWorkerThread() ? 1 : 0;
    }));
    a.shutdown();
    EXPECT_EQ(insideA.load(), 1);
    EXPECT_EQ(bFromA.load(), 0);
    EXPECT_FALSE(a.isWorkerThread());
}

}  // namespace
}  // namespace hs::concurrency
