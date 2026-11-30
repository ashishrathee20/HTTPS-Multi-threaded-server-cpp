#include "hs/networking/event_loop.hpp"

#include <gtest/gtest.h>

#include "test_client.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace hs::net {
namespace {

// Runs an EventLoop on a background thread for the duration of a test.
class LoopThread {
public:
    LoopThread() : thread_([this] { loop.run(); }) {}
    ~LoopThread() { stopAndJoin(); }
    LoopThread(const LoopThread&) = delete;
    LoopThread& operator=(const LoopThread&) = delete;
    LoopThread(LoopThread&&) = delete;
    LoopThread& operator=(LoopThread&&) = delete;

    void stopAndJoin() {
        loop.stop();
        if (thread_.joinable()) thread_.join();
    }

    // Run fn on the loop and wait for its result.
    template <typename F>
    auto sync(F fn) {
        std::packaged_task<decltype(fn())()> task(std::move(fn));
        auto result = task.get_future();
        loop.post([&task] { task(); });
        return result.get();
    }

    EventLoop
        loop;  // NOLINT(cppcoreguidelines-non-private-member-variables-in-classes): test fixture

private:
    std::thread thread_;
};

TEST(EventLoop, PostedTaskRunsOnLoopThread) {
    LoopThread t;
    const bool onLoop = t.sync([&] { return t.loop.isInLoopThread(); });
    EXPECT_TRUE(onLoop);
    EXPECT_FALSE(t.loop.isInLoopThread());
}

TEST(EventLoop, PostedTasksRunInOrder) {
    LoopThread t;
    std::vector<int> order;
    for (int i = 0; i < 100; ++i) t.loop.post([&order, i] { order.push_back(i); });
    t.sync([] { return 0; });
    ASSERT_EQ(order.size(), 100U);
    for (int i = 0; i < 100; ++i) EXPECT_EQ(order[static_cast<std::size_t>(i)], i);
}

TEST(EventLoop, StopFromAnotherThreadEndsRun) {
    EventLoop loop;
    std::thread runner([&] { loop.run(); });
    std::this_thread::sleep_for(20ms);  // let it block in the poller
    loop.stop();
    runner.join();  // would hang if stop() didn't wake the poller
    SUCCEED();
}

TEST(EventLoop, TasksPostedBeforeStopStillRun) {
    EventLoop loop;
    std::atomic<bool> ran{false};
    loop.post([&] { ran = true; });
    loop.stop();
    loop.run();  // returns immediately, but drains the queue first
    EXPECT_TRUE(ran);
}

TEST(EventLoop, DispatchRunsInlineOnLoopThread) {
    LoopThread t;
    const bool inline_ = t.sync([&] {
        bool ran = false;
        t.loop.dispatch([&] { ran = true; });
        return ran;  // must already be true: dispatch didn't defer
    });
    EXPECT_TRUE(inline_);
}

// Timers registered out of order must fire in deadline order. Each deadline is
// bracketed by the clock just before and just after its runAfter() call, because
// registration itself can take a while (under Valgrind, tens of milliseconds), which
// moves the deadlines. Whenever one deadline is certainly earlier than another, that
// timer must fire first. On a normal machine this means exactly 1, 2, 3.
TEST(EventLoop, TimersFireInDeadlineOrder) {
    using Clock = std::chrono::steady_clock;
    struct Registered {
        int id;
        Clock::time_point earliest;  // deadline is in [earliest, latest]
        Clock::time_point latest;
    };
    LoopThread t;
    std::promise<void> done;
    auto fired = std::make_shared<std::vector<int>>();
    std::vector<Registered> timers;
    t.sync([&] {
        const auto add = [&](std::chrono::milliseconds delay, int id) {
            const auto before = Clock::now();
            t.loop.runAfter(delay, [&done, fired, id] {
                fired->push_back(id);
                if (fired->size() == 3) done.set_value();
            });
            timers.push_back({id, before + delay, Clock::now() + delay});
        };
        add(60ms, 3);
        add(20ms, 1);
        add(40ms, 2);
        return 0;
    });
    ASSERT_EQ(done.get_future().wait_for(5s), std::future_status::ready);
    ASSERT_EQ(fired->size(), 3U);
    const auto position = [&](int id) { return std::ranges::find(*fired, id) - fired->begin(); };
    for (const Registered& a : timers) {
        for (const Registered& b : timers) {
            if (a.latest < b.earliest) {
                EXPECT_LT(position(a.id), position(b.id))
                    << "timer " << a.id << " was due before timer " << b.id;
            }
        }
    }
}

TEST(EventLoop, TimerDoesNotFireEarly) {
    LoopThread t;
    std::promise<std::chrono::steady_clock::duration> elapsed;
    const auto start = std::chrono::steady_clock::now();
    t.sync([&] {
        return t.loop.runAfter(
            50ms, [&] { elapsed.set_value(std::chrono::steady_clock::now() - start); });
    });
    auto future = elapsed.get_future();
    ASSERT_EQ(future.wait_for(2s), std::future_status::ready);
    EXPECT_GE(future.get(), 50ms);
}

TEST(EventLoop, CancelledTimerNeverFires) {
    LoopThread t;
    std::atomic<bool> fired{false};
    t.sync([&] {
        const auto id = t.loop.runAfter(20ms, [&] { fired = true; });
        t.loop.cancelTimer(id);
        t.loop.cancelTimer(id);      // double cancel is harmless
        t.loop.cancelTimer(999999);  // unknown id is harmless
        return 0;
    });
    std::this_thread::sleep_for(80ms);
    EXPECT_FALSE(fired);
}

TEST(EventLoop, TimerCanCancelALaterTimerDueInTheSameBatch) {
    LoopThread t;
    std::atomic<bool> secondFired{false};
    std::promise<void> done;
    EventLoop::TimerId second = 0;  // outlives the timers that reference it
    t.sync([&] {
        t.loop.runAfter(10ms, [&] { t.loop.cancelTimer(second); });
        second = t.loop.runAfter(10ms, [&] { secondFired = true; });
        t.loop.runAfter(30ms, [&] { done.set_value(); });
        return 0;
    });
    ASSERT_EQ(done.get_future().wait_for(2s), std::future_status::ready);
    EXPECT_FALSE(secondFired);
}

TEST(EventLoop, ZeroDelayTimerScheduledFromTimerDoesNotStarveTheLoop) {
    LoopThread t;
    std::atomic<int> ticks{0};
    std::function<void()> tick = [&] {
        ++ticks;
        t.loop.runAfter(0ms, tick);  // reschedules itself forever
    };
    t.sync([&] { return t.loop.runAfter(0ms, tick); });
    // Posted tasks must still get a turn while the timer keeps rescheduling itself.
    const bool posted = t.sync([] { return true; });
    EXPECT_TRUE(posted);
    t.stopAndJoin();
    EXPECT_GT(ticks.load(), 0);
}

TEST(EventLoop, ExceptionInCallbackDoesNotKillTheLoop) {
    LoopThread t;
    t.loop.post([] { throw std::runtime_error("boom"); });
    t.sync([&] { return t.loop.runAfter(0ms, [] { throw 42; }); });
    const bool alive = t.sync([] { return true; });
    EXPECT_TRUE(alive);
}

// ---- socket watches (a loopback TCP pair stands in for a client connection) ------

using test::SocketPair;

TEST(EventLoop, SocketClosedWhileWatchedDoesNotKillTheLoop) {
    // Breaks the "socket must outlive its watch" contract on purpose. epoll drops the
    // closed descriptor; WSAPoll fails the whole wait. Either way the loop must keep
    // serving everything else.
    //
    // The socket is made readable and never read, so the level-triggered loop is
    // spinning through waits when the socket disappears: the close races with the
    // poller, which is how this failure showed up originally.
    LoopThread t;
    auto victim = std::make_unique<SocketPair>();
    std::atomic<long> callbacks{0};
    t.sync([&] { return t.loop.watch(victim->a(), io::kRead, [&](unsigned) { ++callbacks; }); });
    victim->sendByteToA();
    ASSERT_TRUE(test::eventually([&] { return callbacks.load() > 100; }));  // spinning

    victim.reset();  // closed behind the loop's back, mid-spin
    std::this_thread::sleep_for(30ms);
    const long afterClose = callbacks.load();
    for (int i = 0; i < 5; ++i) {
        const bool alive = t.sync([] { return true; });
        ASSERT_TRUE(alive);
        std::this_thread::sleep_for(10ms);
    }
    // The dead entry must not keep being reported (a 100% CPU spin on a closed socket).
    EXPECT_LT(callbacks.load() - afterClose, 5);
}

TEST(EventLoop, WatchReportsReadable) {
    SocketPair pair;  // declared first: must outlive the loop watching it
    LoopThread t;
    std::promise<unsigned> events;
    t.sync([&] {
        return t.loop.watch(pair.a(), io::kRead, [&, once = false](unsigned ev) mutable {
            if (!once) events.set_value(ev);
            once = true;
        });
    });
    pair.sendByteToA();
    auto future = events.get_future();
    ASSERT_EQ(future.wait_for(2s), std::future_status::ready);
    EXPECT_NE(future.get() & io::kRead, 0U);
}

TEST(EventLoop, WritableInterestCanBeToggled) {
    SocketPair pair;  // declared first: must outlive the loop watching it
    LoopThread t;
    std::atomic<int> writableEvents{0};
    const auto id = t.sync([&] {
        return t.loop.watch(pair.a(), 0, [&](unsigned ev) {
            if ((ev & io::kWrite) != 0) ++writableEvents;
        });
    });
    std::this_thread::sleep_for(30ms);
    EXPECT_EQ(writableEvents.load(), 0);  // no interest, no events

    t.sync([&] {
        t.loop.setInterest(id, io::kWrite);
        return 0;
    });
    EXPECT_TRUE([&] {
        for (int i = 0; i < 200 && writableEvents.load() == 0; ++i)
            std::this_thread::sleep_for(5ms);
        return writableEvents.load() > 0;
    }());
    t.sync([&] {
        t.loop.unwatch(id);
        return 0;
    });
}

TEST(EventLoop, UnwatchFromInsideOwnCallbackIsSafe) {
    SocketPair pair;  // declared first: must outlive the loop watching it
    LoopThread t;
    std::promise<void> called;
    EventLoop::WatchId id = 0;
    t.sync([&] {
        id = t.loop.watch(pair.a(), io::kRead, [&](unsigned) {
            t.loop.unwatch(id);  // destroys the registration while its callback is running
            called.set_value();
        });
        return 0;
    });
    pair.sendByteToA();
    ASSERT_EQ(called.get_future().wait_for(2s), std::future_status::ready);
    EXPECT_EQ(t.sync([&] { return t.loop.watchCount(); }), 0U);
}

}  // namespace
}  // namespace hs::net
