#include "hs/networking/event_loop.hpp"

#include "networking/poller.hpp"
#include <algorithm>
#include <cassert>
#include <exception>
#include <iostream>

namespace hs::net {

namespace {

// Runs a callback, containing any exception so one faulty handler can't take down
// every connection on this loop. (Routed through the structured logger in Phase 11.)
template <typename F>
void invokeSafely(F&& fn) noexcept {
    try {
        std::forward<F>(fn)();
    } catch (const std::exception& e) {
        std::cerr << "[event-loop] callback threw: " << e.what() << '\n';
    } catch (...) {
        std::cerr << "[event-loop] callback threw a non-standard exception\n";
    }
}

}  // namespace

EventLoop::EventLoop() : poller_(std::make_unique<detail::Poller>()) {}

EventLoop::~EventLoop() = default;

bool EventLoop::isInLoopThread() const noexcept {
    return loopThread_.load(std::memory_order_acquire) == std::this_thread::get_id();
}

void EventLoop::run() {
    loopThread_.store(std::this_thread::get_id(), std::memory_order_release);

    std::vector<detail::PollEvent> events;
    events.reserve(256);
    while (!stopRequested_.load(std::memory_order_acquire)) {
        events.clear();
        poller_->wait(nextTimeoutMs(), events);

        for (const detail::PollEvent& ev : events) {
            // Look up by watch id, not socket: if an earlier callback in this batch
            // closed a socket and a new one reused the descriptor number, the stale
            // event doesn't match the new watch's id and is dropped.
            const auto it = watches_.find(ev.token);
            if (it == watches_.end()) continue;
            const std::shared_ptr<IoCallback> callback = it->second.callback;
            invokeSafely([&] { (*callback)(ev.events); });
        }
        runDueTimers();
        runPostedTasks();
    }
    runPostedTasks();  // honour work posted before stop()

    loopThread_.store(std::thread::id{}, std::memory_order_release);
}

void EventLoop::stop() noexcept {
    stopRequested_.store(true, std::memory_order_release);
    poller_->wakeup();
}

void EventLoop::post(Task task) {
    {
        const std::scoped_lock lock(tasksMutex_);
        tasks_.push_back(std::move(task));
    }
    poller_->wakeup();
}

void EventLoop::dispatch(Task task) {
    if (isInLoopThread()) {
        task();
    } else {
        post(std::move(task));
    }
}

EventLoop::WatchId EventLoop::watch(NativeSocket socket, unsigned interest, IoCallback callback) {
    const WatchId id = nextWatchId_++;
    poller_->add(socket, id, interest);
    watches_.emplace(id,
                     Watch{socket, interest, std::make_shared<IoCallback>(std::move(callback))});
    return id;
}

void EventLoop::setInterest(WatchId id, unsigned interest) {
    const auto it = watches_.find(id);
    if (it == watches_.end() || it->second.interest == interest) return;
    poller_->modify(it->second.socket, id, interest);
    it->second.interest = interest;
}

void EventLoop::unwatch(WatchId id) noexcept {
    const auto it = watches_.find(id);
    if (it == watches_.end()) return;
    poller_->remove(it->second.socket);
    watches_.erase(it);
}

EventLoop::TimerId EventLoop::runAfter(Clock::duration delay, Task task) {
    const TimerId id = nextTimerId_++;
    const Clock::time_point deadline = Clock::now() + delay;
    timers_.emplace(TimerKey{deadline, id}, std::move(task));
    timerDeadlines_.emplace(id, deadline);
    return id;
}

void EventLoop::cancelTimer(TimerId id) noexcept {
    const auto it = timerDeadlines_.find(id);
    if (it == timerDeadlines_.end()) return;
    timers_.erase(TimerKey{it->second, id});
    timerDeadlines_.erase(it);
}

int EventLoop::nextTimeoutMs() {
    {
        const std::scoped_lock lock(tasksMutex_);
        if (!tasks_.empty()) return 0;
    }
    if (timers_.empty()) return -1;

    const auto remaining = timers_.begin()->first.first - Clock::now();
    if (remaining <= Clock::duration::zero()) return 0;
    // Round *up*: rounding down would wake 1 ms early and spin until the deadline.
    const auto ms = std::chrono::ceil<std::chrono::milliseconds>(remaining).count();
    return static_cast<int>(std::min<std::chrono::milliseconds::rep>(ms, 60'000));
}

void EventLoop::runDueTimers() {
    if (timers_.empty()) return;
    const Clock::time_point now = Clock::now();

    // Snapshot first: a timer that schedules a zero-delay timer must not keep this
    // loop busy forever; the new timer runs on the next iteration.
    std::vector<TimerKey> due;
    for (auto it = timers_.begin(); it != timers_.end() && it->first.first <= now; ++it) {
        due.push_back(it->first);
    }
    for (const TimerKey& key : due) {
        auto node = timers_.extract(key);
        if (node.empty()) continue;  // cancelled by an earlier timer in this batch
        timerDeadlines_.erase(key.second);
        invokeSafely(node.mapped());
    }
}

void EventLoop::runPostedTasks() {
    std::vector<Task> batch;
    {
        const std::scoped_lock lock(tasksMutex_);
        batch.swap(tasks_);
    }
    for (const Task& task : batch) {
        invokeSafely(task);
    }
}

}  // namespace hs::net
