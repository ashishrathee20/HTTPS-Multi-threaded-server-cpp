#pragma once

// Header-only synchronisation helpers for tests. No networking, so concurrency tests
// can use them on every platform.

#include <chrono>
#include <functional>
#include <future>
#include <mutex>
#include <thread>

namespace hs::test {

// Polls `predicate` every 2 ms until it returns true or `timeout` passes.
// Returns the predicate's final value.
[[nodiscard]] inline bool eventually(const std::function<bool()>& predicate,
                                     std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return predicate();
}

// A one-shot barrier: wait() blocks until open() is called, from any thread.
// open() is idempotent. Used to hold a worker inside a task so a test can fill the
// queue deterministically.
class Gate {
public:
    void open() {
        std::call_once(once_, [this] { promise_.set_value(); });
    }
    void wait() const { future_.wait(); }
    template <class Rep, class Period>
    [[nodiscard]] bool waitFor(std::chrono::duration<Rep, Period> d) const {
        return future_.wait_for(d) == std::future_status::ready;
    }

private:
    std::once_flag once_;
    std::promise<void> promise_;
    std::shared_future<void> future_ = promise_.get_future().share();
};

}  // namespace hs::test
