// ThreadPool under contention. Run these under TSan (the `tsan` preset): they are
// written to make races and lost wake-ups show up, and to check that the accounting
// adds up exactly however the threads interleave.

#include "hs/concurrency/thread_pool.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace hs::concurrency {
namespace {

struct Tally {
    std::atomic<std::uint64_t> accepted{0};
    std::atomic<std::uint64_t> queueFull{0};
    std::atomic<std::uint64_t> refused{0};  // ShuttingDown
    std::atomic<std::uint64_t> ran{0};

    void record(SubmitStatus s) {
        switch (s) {
            case SubmitStatus::Accepted:
                ++accepted;
                break;
            case SubmitStatus::QueueFull:
                ++queueFull;
                break;
            case SubmitStatus::ShuttingDown:
                ++refused;
                break;
        }
    }
};

TEST(ThreadPoolStress, SaturationLosesNoTaskAndCountsEveryRejection) {
    constexpr int kProducers = 8;
    constexpr int kPerProducer = 20000;
    Tally tally;
    ThreadPool pool({.threads = 4, .queueCapacity = 32});

    std::vector<std::thread> producers;
    producers.reserve(kProducers);
    for (int p = 0; p < kProducers; ++p) {
        producers.emplace_back([&] {
            for (int i = 0; i < kPerProducer; ++i)
                tally.record(pool.trySubmit([&] { ++tally.ran; }));
        });
    }
    for (auto& t : producers) t.join();
    pool.shutdown();

    const auto s = pool.stats();
    EXPECT_EQ(tally.accepted + tally.queueFull, std::uint64_t{kProducers} * kPerProducer);
    EXPECT_EQ(tally.refused.load(), 0U);
    EXPECT_EQ(tally.ran.load(), tally.accepted.load());
    EXPECT_EQ(s.completed, tally.accepted.load());
    EXPECT_EQ(s.rejected, tally.queueFull.load());
    EXPECT_EQ(s.queued, 0U);
    EXPECT_EQ(s.busy, 0U);
}

// Producers keep submitting (both blocking and non-blocking) while shutdown starts.
// Whatever the interleaving: every accepted task either runs or is discarded, and
// every producer notices the shutdown and exits.
void shutdownUnderLoad(ShutdownMode mode) {
    for (int round = 0; round < 20; ++round) {
        Tally tally;
        ThreadPool pool({.threads = 4, .queueCapacity = 16});

        std::vector<std::thread> producers;
        producers.reserve(6);
        for (int p = 0; p < 6; ++p) {
            producers.emplace_back([&, p] {
                for (;;) {  // until the pool refuses: shutdown has begun
                    auto task = [&] {
                        ++tally.ran;
                        std::this_thread::yield();
                    };
                    if (p % 2 == 0) {
                        const SubmitStatus s = pool.trySubmit(task);
                        tally.record(s);
                        if (s == SubmitStatus::ShuttingDown) return;
                    } else if (pool.submit(task)) {
                        ++tally.accepted;
                    } else {
                        ++tally.refused;
                        return;
                    }
                }
            });
        }

        std::this_thread::sleep_for(5ms);
        pool.shutdown(mode);  // races with every producer
        for (auto& t : producers) t.join();

        const auto s = pool.stats();
        ASSERT_EQ(s.completed + s.discarded, tally.accepted.load()) << "round " << round;
        ASSERT_EQ(tally.ran.load(), s.completed) << "round " << round;
        if (mode == ShutdownMode::Finish) {
            ASSERT_EQ(s.discarded, 0U);
        }
        ASSERT_EQ(s.busy, 0U);
        ASSERT_EQ(s.queued, 0U);
    }
}

TEST(ThreadPoolStress, ShutdownFinishUnderLoad) {
    shutdownUnderLoad(ShutdownMode::Finish);
}
TEST(ThreadPoolStress, ShutdownDiscardUnderLoad) {
    shutdownUnderLoad(ShutdownMode::Discard);
}

// Tasks that submit follow-up tasks to their own pool (fan-out), racing shutdown.
// trySubmit from a worker must never block or deadlock, even once the queue is closed.
TEST(ThreadPoolStress, TasksSubmittingTasksDuringShutdown) {
    for (int round = 0; round < 20; ++round) {
        ThreadPool pool({.threads = 4, .queueCapacity = 64});
        std::atomic<std::uint64_t> spawned{0};
        std::atomic<std::uint64_t> ran{0};

        // Recursive task, held by a std::function that outlives every copy submitted.
        std::function<void(int)> fanOut;
        fanOut = [&](int depth) {
            ++ran;
            if (depth == 0) return;
            for (int i = 0; i < 2; ++i) {
                if (pool.trySubmit([&fanOut, depth] { fanOut(depth - 1); }) ==
                    SubmitStatus::Accepted) {
                    ++spawned;
                }
            }
        };
        for (int i = 0; i < 8; ++i) {
            if (pool.trySubmit([&fanOut] { fanOut(10); }) == SubmitStatus::Accepted) ++spawned;
        }
        std::this_thread::sleep_for(1ms);
        pool.shutdown(round % 2 == 0 ? ShutdownMode::Finish : ShutdownMode::Discard);

        const auto s = pool.stats();
        ASSERT_EQ(s.completed + s.discarded, spawned.load()) << "round " << round;
        ASSERT_EQ(ran.load(), s.completed) << "round " << round;
    }
}

}  // namespace
}  // namespace hs::concurrency
