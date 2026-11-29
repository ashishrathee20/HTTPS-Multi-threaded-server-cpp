#include "hs/networking/connection.hpp"

#include <array>
#include <exception>
#include <iostream>
#include <utility>

namespace hs::net {

namespace {

// Bounded reads per readiness event, so one fast sender can't starve the other
// connections on the same loop. Level-triggered polling reports the rest next time.
constexpr int kMaxReadsPerEvent = 4;

void logHandlerError(const char* callback, const std::exception* e) {
    std::cerr << "[connection] " << callback << " threw"
              << (e != nullptr ? std::string(": ") + e->what() : std::string()) << '\n';
}

}  // namespace

Connection::Connection(EventLoop& loop, Socket socket, Id id, Endpoint peer,
                       const ConnectionLimits& limits,
                       std::shared_ptr<const ConnectionHandler> handler, ClosedCallback onClosed)
    : loop_(loop),
      socket_(std::move(socket)),
      id_(id),
      peer_(std::move(peer)),
      limits_(limits),
      handler_(std::move(handler)),
      onClosed_(std::move(onClosed)) {}

// ---- lifecycle ----------------------------------------------------------------

void Connection::start() {
    const ConnectionPtr self = shared_from_this();
    lastActivity_ = EventLoop::Clock::now();

    try {
        const std::weak_ptr<Connection> weak = self;
        watchId_ = loop_.watch(socket_.native(), io::kRead, [weak](unsigned events) {
            if (const ConnectionPtr conn = weak.lock()) conn->handleEvents(events);
        });
    } catch (const std::exception& e) {
        // Never opened: the user handler sees neither onOpen nor onClose.
        std::cerr << "[connection] cannot register socket: " << e.what() << '\n';
        state_ = State::Closed;
        closed_.store(true, std::memory_order_release);
        closeReason_ = CloseReason::Error;
        socket_.close();
        if (onClosed_) onClosed_(self);
        return;
    }

    state_ = State::Open;
    if (limits_.idleTimeout.count() > 0) armIdleTimer(limits_.idleTimeout);

    if (handler_->onOpen) {
        try {
            handler_->onOpen(self);
        } catch (const std::exception& e) {
            logHandlerError("onOpen", &e);
            closeNow(CloseReason::Error);
        } catch (...) {
            logHandlerError("onOpen", nullptr);
            closeNow(CloseReason::Error);
        }
    }
}

void Connection::close() {
    loop_.dispatch([self = shared_from_this()] { self->closeNow(CloseReason::Local); });
}

void Connection::closeAfterFlush() {
    loop_.dispatch([self = shared_from_this()] { self->beginDrain(CloseReason::Local); });
}

void Connection::beginDrain(CloseReason reason) {
    if (state_ != State::Open) return;
    state_ = State::Draining;
    drainReason_ = reason;
    if (bufferedOutput() == 0) {
        beginLinger();
    } else {
        updateInterest();  // stop reading, keep writing
    }
}

void Connection::beginLinger() {
    // The peer already sent FIN: nothing more will arrive, so close straight away.
    if (drainReason_ == CloseReason::PeerClosed) {
        closeNow(CloseReason::PeerClosed);
        return;
    }
    state_ = State::Lingering;
    socket_.shutdownWrite();
    loop_.setInterest(watchId_, io::kRead);
    const std::weak_ptr<Connection> weak = shared_from_this();
    lingerTimer_ = loop_.runAfter(limits_.lingerTimeout, [weak] {
        if (const ConnectionPtr conn = weak.lock()) {
            conn->lingerTimer_ = 0;
            conn->closeNow(conn->drainReason_);
        }
    });
}

void Connection::closeNow(CloseReason reason) {
    if (state_ == State::Closed) return;
    const ConnectionPtr self = shared_from_this();  // keep alive through the callbacks below

    state_ = State::Closed;
    closed_.store(true, std::memory_order_release);
    closeReason_ = reason;
    loop_.cancelTimer(idleTimer_);
    loop_.cancelTimer(lingerTimer_);
    if (watchId_ != 0) loop_.unwatch(watchId_);  // deregister *before* closing the descriptor
    watchId_ = 0;
    socket_.close();
    std::string().swap(input_);
    std::string().swap(output_);
    outputOffset_ = 0;

    if (handler_->onClose) {
        try {
            handler_->onClose(self);
        } catch (const std::exception& e) {
            logHandlerError("onClose", &e);
        } catch (...) {
            logHandlerError("onClose", nullptr);
        }
    }
    if (onClosed_) onClosed_(self);  // server bookkeeping; may drop the last owner
}

// ---- I/O ------------------------------------------------------------------------

void Connection::handleEvents(unsigned events) {
    if (state_ == State::Lingering) {
        if ((events & io::kRead) != 0) discardInput();
        return;
    }
    // While reading is paused, a reset is still noticed via the write path.
    if ((events & io::kRead) != 0 && state_ == State::Open && !readingPaused_ && !appPaused_) {
        handleRead();
    }
    if ((events & io::kWrite) != 0 && (state_ == State::Open || state_ == State::Draining)) {
        flush();
    }
}

void Connection::handleRead() {
    bool received = false;
    bool peerClosed = false;

    for (int i = 0; i < kMaxReadsPerEvent; ++i) {
        const std::size_t before = input_.size();
        input_.resize(before + limits_.readChunkSize);
        const IoResult r = socket_.read({input_.data() + before, limits_.readChunkSize});
        input_.resize(before + (r.status == IoStatus::Ok ? r.bytes : 0));

        if (r.status == IoStatus::Ok) {
            received = true;
            if (r.bytes < limits_.readChunkSize) break;  // socket drained
            continue;
        }
        if (r.status == IoStatus::WouldBlock) break;
        if (r.status == IoStatus::Closed) {
            peerClosed = true;
            break;
        }
        closeNow(CloseReason::Error);
        return;
    }

    if (received) {
        lastActivity_ = EventLoop::Clock::now();
        if (!deliverInput()) return;
    }

    if (peerClosed) beginDrain(CloseReason::PeerClosed);
}

// Hands buffered input to onData. Returns false if the connection closed meanwhile.
bool Connection::deliverInput() {
    if (handler_->onData && !input_.empty()) {
        try {
            handler_->onData(shared_from_this(), input_);
        } catch (const std::exception& e) {
            logHandlerError("onData", &e);
            closeNow(CloseReason::Error);
            return false;
        } catch (...) {
            logHandlerError("onData", nullptr);
            closeNow(CloseReason::Error);
            return false;
        }
    }
    if (state_ == State::Closed) return false;  // the handler closed it
    if (input_.size() > limits_.maxBufferedInput) {
        closeNow(CloseReason::InputLimit);
        return false;
    }
    return true;
}

void Connection::pauseReading() {
    if (appPaused_) return;
    appPaused_ = true;
    updateInterest();
}

void Connection::resumeReading() {
    if (!appPaused_) return;
    appPaused_ = false;
    updateInterest();
    scheduleRedelivery();
}

// Re-offers input that is already buffered (no new bytes needed). Posted, so it
// never runs inside the handler call that triggered it.
void Connection::scheduleRedelivery() {
    if (redeliveryPending_ || input_.empty()) return;
    redeliveryPending_ = true;
    const std::weak_ptr<Connection> weak = shared_from_this();
    loop_.post([weak] {
        const ConnectionPtr conn = weak.lock();
        if (!conn) return;
        conn->redeliveryPending_ = false;
        if (conn->state_ == State::Open && !conn->appPaused_ && !conn->readingPaused_) {
            conn->deliverInput();
        }
    });
}

void Connection::discardInput() {
    std::array<char, 4096> scratch{};
    for (int i = 0; i < kMaxReadsPerEvent; ++i) {
        const IoResult r = socket_.read(scratch);
        if (r.status == IoStatus::Ok) continue;
        if (r.status == IoStatus::WouldBlock) return;
        closeNow(drainReason_);  // peer closed (or errored): the lingering close is complete
        return;
    }
}

void Connection::send(std::string_view data) {
    if (!loop_.isInLoopThread()) {
        loop_.post([self = shared_from_this(), copy = std::string(data)] { self->send(copy); });
        return;
    }
    if (data.empty() || (state_ != State::Open && state_ != State::Draining)) return;

    // Fast path: nothing queued, so try the socket directly and only buffer the rest.
    if (bufferedOutput() == 0) {
        const IoResult r = socket_.write(data);
        if (r.status == IoStatus::Ok) {
            data.remove_prefix(r.bytes);
            lastActivity_ = EventLoop::Clock::now();
        } else if (r.status == IoStatus::Error || r.status == IoStatus::Closed) {
            closeNow(CloseReason::Error);
            return;
        }
    }
    if (!data.empty()) output_.append(data);
    updateInterest();
}

void Connection::flush() {
    while (bufferedOutput() > 0) {
        const IoResult r = socket_.write({output_.data() + outputOffset_, bufferedOutput()});
        if (r.status == IoStatus::Ok) {
            outputOffset_ += r.bytes;
            lastActivity_ = EventLoop::Clock::now();
            continue;
        }
        if (r.status == IoStatus::WouldBlock) break;
        closeNow(CloseReason::Error);
        return;
    }

    // Reclaim sent bytes without an O(n) erase after every partial write.
    if (outputOffset_ == output_.size()) {
        output_.clear();
        outputOffset_ = 0;
    } else if (outputOffset_ > output_.size() / 2) {
        output_.erase(0, outputOffset_);
        outputOffset_ = 0;
    }

    if (state_ == State::Draining && bufferedOutput() == 0) {
        beginLinger();
        return;
    }
    if (bufferedOutput() == 0) scheduleDrainNotification();
    updateInterest();
}

void Connection::scheduleDrainNotification() {
    if (!handler_->onOutputDrained || drainNotifyPending_ || state_ != State::Open) return;
    drainNotifyPending_ = true;
    const std::weak_ptr<Connection> weak = shared_from_this();
    loop_.post([weak] {
        const ConnectionPtr conn = weak.lock();
        if (!conn) return;
        conn->drainNotifyPending_ = false;
        if (conn->state_ != State::Open) return;
        try {
            conn->handler_->onOutputDrained(conn);
        } catch (const std::exception& e) {
            logHandlerError("onOutputDrained", &e);
            conn->closeNow(CloseReason::Error);
        } catch (...) {
            logHandlerError("onOutputDrained", nullptr);
            conn->closeNow(CloseReason::Error);
        }
    });
}

void Connection::updateInterest() {
    if (state_ != State::Open && state_ != State::Draining) return;

    // Backpressure with hysteresis: a peer that doesn't read its responses can't
    // make us buffer unbounded output, because we stop reading its requests.
    const std::size_t pending = bufferedOutput();
    if (!readingPaused_ && pending > limits_.maxBufferedOutput) {
        readingPaused_ = true;
    } else if (readingPaused_ && pending <= limits_.maxBufferedOutput / 2) {
        readingPaused_ = false;
        // A protocol layer may have stopped consuming while output was backed up;
        // give it the buffered input again now that there's room.
        if (state_ == State::Open && !appPaused_) scheduleRedelivery();
    }

    unsigned interest = 0;
    if (state_ == State::Open && !readingPaused_ && !appPaused_) interest |= io::kRead;
    if (pending > 0) interest |= io::kWrite;
    loop_.setInterest(watchId_, interest);
}

// ---- idle timeout ---------------------------------------------------------------

void Connection::armIdleTimer(EventLoop::Clock::duration delay) {
    const std::weak_ptr<Connection> weak = shared_from_this();
    idleTimer_ = loop_.runAfter(delay, [weak] {
        if (const ConnectionPtr conn = weak.lock()) conn->onIdleTimer();
    });
}

void Connection::onIdleTimer() {
    // One timer per connection, re-armed lazily. Activity just bumps lastActivity_
    // instead of rescheduling the timer on every read or write.
    idleTimer_ = 0;
    if (state_ == State::Closed) return;
    const auto idle = EventLoop::Clock::now() - lastActivity_;
    if (idle >= limits_.idleTimeout) {
        closeNow(CloseReason::IdleTimeout);
    } else {
        armIdleTimer(limits_.idleTimeout - idle);
    }
}

}  // namespace hs::net
