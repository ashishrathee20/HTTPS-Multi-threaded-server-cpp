#include "hs/networking/tcp_server.hpp"

#include "networking/accept_helpers.hpp"
#include <algorithm>
#include <exception>
#include <future>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <utility>

namespace hs::net {

struct TcpServer::Worker {
    EventLoop loop;
    std::thread thread;
    // Only touched on this worker's loop thread.
    std::unordered_map<Connection::Id, ConnectionPtr> connections;
};

namespace {

// Run `fn` on `loop` and wait for it to finish, propagating any exception.
void runSync(EventLoop& loop, const std::function<void()>& fn) {
    std::promise<void> done;
    std::future<void> result = done.get_future();
    loop.post([&] {
        try {
            fn();
            done.set_value();
        } catch (...) {
            done.set_exception(std::current_exception());
        }
    });
    result.get();
}

std::vector<ConnectionPtr> snapshot(const std::unordered_map<Connection::Id, ConnectionPtr>& map) {
    std::vector<ConnectionPtr> out;
    out.reserve(map.size());
    for (const auto& [id, conn] : map) out.push_back(conn);
    return out;
}

// Accepts per readiness event, so the acceptor loop also gets to serve its own
// connections during a connection storm.
constexpr int kMaxAcceptsPerEvent = 64;

}  // namespace

TcpServer::TcpServer(TcpServerOptions options, ConnectionHandler handler)
    : options_(std::move(options)),
      handler_(std::make_shared<const ConnectionHandler>(std::move(handler))) {}

TcpServer::~TcpServer() {
    try {
        stop();
    } catch (const std::exception& e) {
        std::cerr << "[tcp-server] error during shutdown: " << e.what() << '\n';
    }
}

void TcpServer::start() {
    const std::scoped_lock lock(lifecycleMutex_);
    if (state_.load() != State::Idle) throw std::logic_error("TcpServer::start() called twice");

    // Bind before spawning threads: a bad address fails fast with nothing to clean up.
    listener_ = Socket::listen(options_.bind, options_.backlog);
    localEndpoint_ = listener_.localEndpoint();
    reserve_ = std::make_unique<detail::DescriptorReserve>();

    std::size_t threads = options_.ioThreads;
    if (threads == 0) threads = std::max(1U, std::thread::hardware_concurrency());
    for (std::size_t i = 0; i < threads; ++i) workers_.push_back(std::make_unique<Worker>());
    for (const auto& worker : workers_) {
        worker->thread = std::thread([&loop = worker->loop] {
            try {
                loop.run();
            } catch (const std::exception& e) {
                // Only a broken poller (epoll_wait failing) gets here.
                std::cerr << "[tcp-server] event loop terminated: " << e.what() << '\n';
            }
        });
    }

    try {
        Worker& acceptor = *workers_.front();
        runSync(acceptor.loop, [this, &acceptor] {
            listenWatch_ = acceptor.loop.watch(listener_.native(), io::kRead,
                                               [this](unsigned /*events*/) { onAcceptable(); });
        });
    } catch (...) {
        shutdownWorkers();
        listener_.close();
        throw;
    }
    state_.store(State::Running);
}

void TcpServer::stop(std::chrono::milliseconds drainTimeout) {
    const std::scoped_lock lock(lifecycleMutex_);
    if (state_.load() != State::Running) return;
    for (const auto& worker : workers_) {
        if (worker->loop.isInLoopThread()) {
            throw std::logic_error("TcpServer::stop() must not be called from an I/O thread");
        }
    }

    // 1. Stop accepting. Adoptions already posted to other loops are queued ahead
    //    of the drain request below, so no connection slips through.
    Worker& acceptor = *workers_.front();
    runSync(acceptor.loop, [this, &acceptor] {
        acceptor.loop.unwatch(listenWatch_);
        listener_.close();
    });

    // 2. Ask every connection to flush its pending output and close.
    for (const auto& worker : workers_) {
        worker->loop.post([&w = *worker] {
            for (const ConnectionPtr& conn : snapshot(w.connections)) {
                conn->beginDrain(Connection::CloseReason::ServerShutdown);
            }
        });
    }

    // 3. Wait for them, up to the drain timeout.
    const auto deadline = std::chrono::steady_clock::now() + drainTimeout;
    while (active_.load() > 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    // 4. Force-close stragglers, then stop the loops.
    for (const auto& worker : workers_) {
        runSync(worker->loop, [&w = *worker] {
            for (const ConnectionPtr& conn : snapshot(w.connections)) {
                conn->closeNow(Connection::CloseReason::ServerShutdown);
            }
        });
    }
    shutdownWorkers();
    state_.store(State::Stopped);
}

void TcpServer::shutdownWorkers() noexcept {
    for (const auto& worker : workers_) worker->loop.stop();
    for (const auto& worker : workers_) {
        if (worker->thread.joinable()) worker->thread.join();
    }
}

Endpoint TcpServer::localEndpoint() const {
    return localEndpoint_;
}

TcpServer::Stats TcpServer::stats() const noexcept {
    return Stats{accepted_.load(std::memory_order_relaxed),
                 rejected_.load(std::memory_order_relaxed),
                 active_.load(std::memory_order_relaxed)};
}

// Runs on the acceptor loop (worker 0).
void TcpServer::onAcceptable() {
    for (int i = 0; i < kMaxAcceptsPerEvent; ++i) {
        AcceptResult result = listener_.accept();
        if (result.status == IoStatus::WouldBlock) return;
        if (result.status == IoStatus::Error) {
            if (detail::isDescriptorExhaustion(result.error)) {
                reserve_->shedOne(listener_);
                rejected_.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if (detail::isTransientAcceptError(result.error)) continue;
            std::cerr << "[tcp-server] accept failed: " << detail::describeSocketError(result.error)
                      << '\n';
            return;
        }

        // Only this thread increments active_, so check-then-increment is race-free.
        if (active_.load() >= options_.maxConnections) {
            rejected_.fetch_add(1, std::memory_order_relaxed);
            continue;  // result.socket closes here
        }
        Endpoint peer = result.socket.peerEndpoint();
        std::string address = clientAddress(peer);
        if (options_.maxConnectionsPerIp > 0) {
            const std::scoped_lock lock(perIpMutex_);
            std::size_t& open = perIp_[address];
            if (open >= options_.maxConnectionsPerIp) {
                rejected_.fetch_add(1, std::memory_order_relaxed);
                continue;  // the entry stays: it already counts this address's connections
            }
            ++open;
        }
        active_.fetch_add(1);
        accepted_.fetch_add(1, std::memory_order_relaxed);

        result.socket.setNoDelay(true);
        Worker& worker = *workers_[nextWorker_++ % workers_.size()];
        // std::function requires copyable captures, so the move-only Socket travels
        // in a shared_ptr. If the task never runs, the socket still gets closed.
        auto socket = std::make_shared<Socket>(std::move(result.socket));
        worker.loop.post(
            [this, &worker, socket, peer = std::move(peer), address = std::move(address)] {
                adopt(worker, std::move(*socket), peer, address);
            });
    }
}

// Runs on `worker`'s loop.
void TcpServer::releaseAddress(const std::string& address) {
    if (options_.maxConnectionsPerIp == 0) return;
    const std::scoped_lock lock(perIpMutex_);
    const auto it = perIp_.find(address);
    if (it != perIp_.end() && --it->second == 0) perIp_.erase(it);
}

void TcpServer::adopt(Worker& worker, Socket socket, const Endpoint& peer,
                      const std::string& address) {
    std::unique_ptr<StreamTransform> transform;
    if (options_.transform) {
        try {
            transform = options_.transform();
        } catch (const std::exception& e) {
            std::cerr << "[tcp_server] cannot create transform: " << e.what() << '\n';
            active_.fetch_sub(1);
            releaseAddress(address);
            return;  // `socket` closes here
        }
    }
    const Connection::Id id = nextConnectionId_.fetch_add(1, std::memory_order_relaxed);
    auto conn = std::make_shared<Connection>(
        worker.loop, std::move(socket), id, peer, options_.connection, handler_,
        [this, &worker, address](const ConnectionPtr& closed) {
            worker.connections.erase(closed->id());
            active_.fetch_sub(1);
            releaseAddress(address);
        },
        std::move(transform));
    worker.connections.emplace(id, conn);
    conn->start();
}

}  // namespace hs::net
