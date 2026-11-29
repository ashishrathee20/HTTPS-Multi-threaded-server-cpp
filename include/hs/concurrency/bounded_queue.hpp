#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>

namespace hs::concurrency {

enum class PushResult {
    Ok,
    Full,    // only from tryPush: no room right now
    Closed,  // close() was called; nothing more is accepted
};

// A fixed-capacity multi-producer / multi-consumer FIFO queue.
//
// A mutex plus two condition variables ("not empty" for consumers, "not full" for
// blocking producers). The capacity is the point: when work arrives faster than it
// can be processed, the queue fills and producers find out *immediately*
// (tryPush -> Full) instead of memory growing without bound. That is what lets the
// server answer 503 rather than fall over.
//
// close() starts shutdown: pushes fail from then on, and consumers keep popping
// until the queue is empty, then get std::nullopt.
//
// Failed pushes never move from their argument, so the caller still owns the value
// and can, for example, reply "busy" to the request it described.
template <class T>
class BoundedQueue {
public:
    explicit BoundedQueue(std::size_t capacity) : capacity_(capacity) {
        if (capacity == 0) throw std::invalid_argument("BoundedQueue capacity must be > 0");
    }

    BoundedQueue(const BoundedQueue&) = delete;
    BoundedQueue& operator=(const BoundedQueue&) = delete;
    BoundedQueue(BoundedQueue&&) = delete;
    BoundedQueue& operator=(BoundedQueue&&) = delete;
    ~BoundedQueue() = default;

    // Never blocks.
    PushResult tryPush(T&& value) {
        {
            const std::scoped_lock lock(mutex_);
            if (closed_) return PushResult::Closed;
            if (items_.size() >= capacity_) return PushResult::Full;
            items_.push_back(std::move(value));
        }
        notEmpty_.notify_one();
        return PushResult::Ok;
    }

    // Blocks while full. Returns false (value untouched) if the queue is or becomes closed.
    bool push(T&& value) {
        {
            std::unique_lock lock(mutex_);
            notFull_.wait(lock, [this] { return closed_ || items_.size() < capacity_; });
            if (closed_) return false;
            items_.push_back(std::move(value));
        }
        notEmpty_.notify_one();
        return true;
    }

    // Blocks until an item is available, or the queue is closed *and* empty.
    std::optional<T> pop() {
        std::optional<T> out;
        {
            std::unique_lock lock(mutex_);
            notEmpty_.wait(lock, [this] { return closed_ || !items_.empty(); });
            if (items_.empty()) return std::nullopt;  // closed and drained
            out.emplace(std::move(items_.front()));
            items_.pop_front();
        }
        notFull_.notify_one();
        return out;
    }

    // Never blocks.
    std::optional<T> tryPop() {
        std::optional<T> out;
        {
            const std::scoped_lock lock(mutex_);
            if (items_.empty()) return std::nullopt;
            out.emplace(std::move(items_.front()));
            items_.pop_front();
        }
        notFull_.notify_one();
        return out;
    }

    // Idempotent. Wakes every blocked producer and consumer.
    void close() {
        {
            const std::scoped_lock lock(mutex_);
            closed_ = true;
        }
        notEmpty_.notify_all();
        notFull_.notify_all();
    }

    // Removes everything currently queued. The caller destroys the items outside
    // the lock, so their destructors can't deadlock against the queue.
    std::deque<T> takeAll() {
        std::deque<T> out;
        {
            const std::scoped_lock lock(mutex_);
            out.swap(items_);
        }
        notFull_.notify_all();
        return out;
    }

    [[nodiscard]] std::size_t size() const {
        const std::scoped_lock lock(mutex_);
        return items_.size();
    }
    [[nodiscard]] bool closed() const {
        const std::scoped_lock lock(mutex_);
        return closed_;
    }
    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

private:
    const std::size_t capacity_;
    mutable std::mutex mutex_;
    std::condition_variable notEmpty_;
    std::condition_variable notFull_;
    std::deque<T> items_;
    bool closed_ = false;
};

}  // namespace hs::concurrency
