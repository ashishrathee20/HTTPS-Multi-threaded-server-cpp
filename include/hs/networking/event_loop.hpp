#pragma once

// Single-threaded reactor: waits for socket readiness, timers and cross-thread tasks.
//
// Threading contract:
//   - run() is called by exactly one thread (the "loop thread").
//   - post(), dispatch(), stop() and isInLoopThread() are safe from any thread.
//   - Everything else (watch, timers, ...) must be called on the loop thread, or
//     before run() starts.
//   - Callbacks always run on the loop thread. An exception escaping a callback is
//     caught and logged; it never terminates the loop.

#include "hs/networking/socket.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace hs::net {

namespace detail {
class Poller;
}

/// Readiness bits used for interest registration and event delivery.
namespace io {
inline constexpr unsigned kRead = 1U << 0;
inline constexpr unsigned kWrite = 1U << 1;
}  // namespace io

class EventLoop {
public:
    using Clock = std::chrono::steady_clock;
    using Task = std::function<void()>;
    /// Receives the ready bits (io::kRead / io::kWrite). Errors and hang-ups are
    /// reported as readable *and* writable so the next I/O call surfaces them.
    using IoCallback = std::function<void(unsigned events)>;
    using WatchId = std::uint64_t;
    using TimerId = std::uint64_t;

    EventLoop();
    ~EventLoop();
    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;
    EventLoop(EventLoop&&) = delete;
    EventLoop& operator=(EventLoop&&) = delete;

    /// Process events until stop() is called. Tasks posted before stop() still run.
    void run();
    /// Ask run() to return after the current iteration. Thread-safe.
    void stop() noexcept;
    [[nodiscard]] bool isInLoopThread() const noexcept;

    /// Queue `task` to run on the loop thread. Thread-safe; wakes the loop.
    void post(Task task);
    /// Run `task` now if called on the loop thread, otherwise post() it.
    void dispatch(Task task);

    /// Start watching `socket`. The socket must outlive the watch.
    [[nodiscard]] WatchId watch(NativeSocket socket, unsigned interest, IoCallback callback);
    void setInterest(WatchId id, unsigned interest);
    /// Stop watching. Safe to call from inside the watch's own callback.
    void unwatch(WatchId id) noexcept;
    [[nodiscard]] std::size_t watchCount() const noexcept { return watches_.size(); }

    /// One-shot timer. Returns an id usable with cancelTimer().
    TimerId runAfter(Clock::duration delay, Task task);
    /// Cancel a pending timer. Unknown or already-fired ids are ignored.
    void cancelTimer(TimerId id) noexcept;

private:
    struct Watch {
        NativeSocket socket;
        unsigned interest;
        // shared_ptr so a callback stays alive while it runs, even if it unwatches itself.
        std::shared_ptr<IoCallback> callback;
    };
    using TimerKey = std::pair<Clock::time_point, TimerId>;

    [[nodiscard]] int nextTimeoutMs();
    void runDueTimers();
    void runPostedTasks();

    std::unique_ptr<detail::Poller> poller_;
    std::atomic<bool> stopRequested_{false};
    std::atomic<std::thread::id> loopThread_;

    std::mutex tasksMutex_;
    std::vector<Task> tasks_;  // guarded by tasksMutex_

    std::unordered_map<WatchId, Watch> watches_;
    WatchId nextWatchId_ = 1;

    std::map<TimerKey, Task> timers_;  // ordered by deadline, then id (FIFO for ties)
    std::unordered_map<TimerId, Clock::time_point> timerDeadlines_;
    TimerId nextTimerId_ = 1;
};

}  // namespace hs::net
