#pragma once

#include "hs/concurrency/bounded_queue.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace hs::concurrency {

struct ThreadPoolOptions {
    std::size_t threads = 0;           // 0 = std::thread::hardware_concurrency() (at least 1)
    std::size_t queueCapacity = 1024;  // tasks waiting for a worker; must be > 0
};

enum class SubmitStatus {
    Accepted,
    QueueFull,     // overloaded: the caller should shed the work (HTTP: 503 + Retry-After)
    ShuttingDown,  // shutdown() has started
};

enum class ShutdownMode {
    Finish,   // run every task already queued, then stop
    Discard,  // drop queued tasks (destroying them unrun); tasks already running still finish
};

// A fixed-size pool of worker threads fed by a BoundedQueue.
//
// It exists so that slow, blocking work (password hashing, disk reads, a
// user handler that sleeps) runs *off* the event-loop threads. An event loop that
// blocks stops serving every connection it owns; a busy worker delays only its
// own task.
//
// Typical hand-off from a connection handler (runs on an I/O thread):
//
//     std::weak_ptr<Connection> weak = conn;
//     if (pool.trySubmit([weak, req] {
//             auto reply = slowWork(req);                         // worker thread
//             if (auto c = weak.lock()) c->send(reply);           // posts back to c's loop
//         }) != SubmitStatus::Accepted) {
//         conn->send(busyResponse);                               // shed load now
//     }
//
// Lifetime rule, when tasks touch a TcpServer's connections:
//   - construct the pool *before* the server, because the server's handler refers to it;
//   - shut it down *before* stopping the server:  pool.shutdown(); server.stop();
// A Connection refers to its event loop, so a task must not still be running once the
// server's loops are gone. Between the two calls the handler keeps working: trySubmit
// returns ShuttingDown and the handler can answer "unavailable" itself.
//
// Exceptions thrown by a task are caught, counted (Stats::failed) and logged; they
// never kill a worker.
class ThreadPool {
public:
    using Task = std::function<void()>;

    struct Stats {
        std::size_t threads = 0;
        std::size_t queued = 0;       // waiting for a worker right now
        std::size_t busy = 0;         // workers running a task right now
        std::uint64_t completed = 0;  // finished normally
        std::uint64_t failed = 0;     // threw
        std::uint64_t rejected = 0;   // trySubmit returned QueueFull
        std::uint64_t discarded = 0;  // dropped unrun by ShutdownMode::Discard
    };

    explicit ThreadPool(ThreadPoolOptions options = {});
    ~ThreadPool();  // shutdown(ShutdownMode::Finish)

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;
    ThreadPool(ThreadPool&&) = delete;
    ThreadPool& operator=(ThreadPool&&) = delete;

    // Never blocks: the right call from an event-loop thread.
    SubmitStatus trySubmit(Task task);

    // Blocks while the queue is full. Returns false once shutdown has started.
    // Never call this from an event-loop thread (it can stall the loop), or from a
    // worker of the same pool (a full queue would deadlock it).
    bool submit(Task task);

    // Stops accepting work, finishes or drops what's queued (see ShutdownMode),
    // waits for running tasks and joins the workers. Idempotent and safe to call
    // from several threads. Throws std::logic_error if called from one of this
    // pool's own workers, which could never join itself.
    void shutdown(ShutdownMode mode = ShutdownMode::Finish);

    [[nodiscard]] bool isWorkerThread() const noexcept;
    [[nodiscard]] Stats stats() const;

private:
    void workerLoop();

    BoundedQueue<Task> queue_;
    std::vector<std::thread> workers_;
    std::mutex shutdownMutex_;  // serialises shutdown(); joins happen under it

    std::atomic<std::size_t> busy_{0};
    std::atomic<std::uint64_t> completed_{0};
    std::atomic<std::uint64_t> failed_{0};
    std::atomic<std::uint64_t> rejected_{0};
    std::atomic<std::uint64_t> discarded_{0};
};

}  // namespace hs::concurrency
