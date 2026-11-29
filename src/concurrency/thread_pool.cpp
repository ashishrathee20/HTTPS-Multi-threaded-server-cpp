#include "hs/concurrency/thread_pool.hpp"

#include <algorithm>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>

namespace hs::concurrency {

namespace {

// Which pool, if any, the current thread works for. Lets shutdown() detect the
// self-join deadlock without keeping a list of thread ids.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): per-thread by design
thread_local const ThreadPool* tCurrentPool = nullptr;

std::size_t resolveThreadCount(std::size_t requested) {
    if (requested != 0) return requested;
    return std::max<std::size_t>(1, std::thread::hardware_concurrency());
}

void logTaskError(const std::exception* e) {
    std::cerr << "[thread_pool] task threw"
              << (e != nullptr ? std::string(": ") + e->what() : std::string()) << '\n';
}

}  // namespace

ThreadPool::ThreadPool(ThreadPoolOptions options) : queue_(options.queueCapacity) {
    const std::size_t count = resolveThreadCount(options.threads);
    workers_.reserve(count);
    try {
        for (std::size_t i = 0; i < count; ++i) workers_.emplace_back([this] { workerLoop(); });
    } catch (...) {
        // Thread creation failed part-way: stop the ones that did start.
        queue_.close();
        for (auto& t : workers_) t.join();
        throw;
    }
}

ThreadPool::~ThreadPool() {
    try {
        shutdown(ShutdownMode::Finish);
    } catch (const std::exception& e) {
        // Only reachable if the pool is destroyed from its own worker: a program bug.
        std::cerr << "[thread_pool] destructor: " << e.what() << '\n';
        std::terminate();
    }
}

SubmitStatus ThreadPool::trySubmit(Task task) {
    switch (queue_.tryPush(std::move(task))) {
        case PushResult::Ok:
            return SubmitStatus::Accepted;
        case PushResult::Full:
            rejected_.fetch_add(1, std::memory_order_relaxed);
            return SubmitStatus::QueueFull;
        case PushResult::Closed:
            break;
    }
    return SubmitStatus::ShuttingDown;
}

bool ThreadPool::submit(Task task) {
    return queue_.push(std::move(task));
}

void ThreadPool::shutdown(ShutdownMode mode) {
    if (isWorkerThread()) {
        throw std::logic_error("ThreadPool::shutdown called from one of its own workers");
    }
    const std::scoped_lock lock(shutdownMutex_);
    queue_.close();
    if (mode == ShutdownMode::Discard) {
        auto dropped = queue_.takeAll();
        const std::size_t count = dropped.size();
        dropped.clear();  // destroy captures outside the queue lock, *before* reporting them gone
        discarded_.fetch_add(count, std::memory_order_release);
    }
    for (auto& t : workers_) {
        if (t.joinable()) t.join();
    }
}

bool ThreadPool::isWorkerThread() const noexcept {
    return tCurrentPool == this;
}

ThreadPool::Stats ThreadPool::stats() const {
    Stats s;
    s.threads = workers_.size();  // fixed after construction
    s.queued = queue_.size();
    s.busy = busy_.load(std::memory_order_relaxed);
    s.completed = completed_.load(std::memory_order_acquire);
    s.failed = failed_.load(std::memory_order_acquire);
    s.rejected = rejected_.load(std::memory_order_relaxed);
    s.discarded = discarded_.load(std::memory_order_acquire);
    return s;
}

void ThreadPool::workerLoop() {
    tCurrentPool = this;
    while (std::optional<Task> task = queue_.pop()) {
        busy_.fetch_add(1, std::memory_order_relaxed);
        bool ok = false;
        try {
            (*task)();
            ok = true;
        } catch (const std::exception& e) {
            logTaskError(&e);
        } catch (...) {
            logTaskError(nullptr);
        }
        // Release the task's captures (e.g. a Connection) before it counts as finished,
        // so a caller that saw `completed` go up knows the captures are gone too.
        task.reset();
        (ok ? completed_ : failed_).fetch_add(1, std::memory_order_release);
        busy_.fetch_sub(1, std::memory_order_relaxed);
    }
    tCurrentPool = nullptr;
}

}  // namespace hs::concurrency
