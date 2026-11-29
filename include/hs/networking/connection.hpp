#pragma once

// One accepted TCP connection: buffered, non-blocking reads and writes on its
// owning event loop.
//
// Lifecycle: Open → (Draining → Lingering) → Closed
//   Draining  : no more reads; pending output is being flushed.
//   Lingering : output flushed and FIN sent; unread input is discarded until the
//               peer closes (or a short timer fires). Closing a socket with unread
//               input makes the kernel send RST, which can destroy response bytes the
//               client hasn't read yet. Lingering avoids that.

#include "hs/networking/endpoint.hpp"
#include "hs/networking/event_loop.hpp"
#include "hs/networking/socket.hpp"
#include "hs/networking/stream_transform.hpp"

#include <any>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace hs::net {

class Connection;
class TcpServer;
using ConnectionPtr = std::shared_ptr<Connection>;

/// Callbacks a protocol layer (e.g. the HTTP engine) plugs into the TCP server.
/// All of them run on the connection's event-loop thread. Exceptions thrown by a
/// callback close that connection; they never reach the event loop.
struct ConnectionHandler {
    /// Once, after the connection is registered with its loop.
    std::function<void(const ConnectionPtr&)> onOpen;
    /// After new bytes arrive. `input` holds every unconsumed byte; erase what you
    /// consume and leave the rest (e.g. a partial request) for the next call.
    std::function<void(const ConnectionPtr&, std::string& input)> onData;
    /// Exactly once, when the connection closes for any reason.
    std::function<void(const ConnectionPtr&)> onClose;
    /// After pending output has been completely written to the socket. Posted, so it
    /// never runs inside another callback. Lets a protocol layer stream a large body
    /// a window at a time instead of buffering all of it.
    std::function<void(const ConnectionPtr&)> onOutputDrained;
};

struct ConnectionLimits {
    std::size_t readChunkSize = std::size_t{16} * 1024;
    /// Close the connection if the handler leaves more than this unconsumed.
    std::size_t maxBufferedInput = std::size_t{1024} * 1024;
    /// Pause reading above this much pending output; resume below half of it.
    std::size_t maxBufferedOutput = std::size_t{4} * 1024 * 1024;
    /// Close after this long without any successful read or write. 0 disables it.
    std::chrono::milliseconds idleTimeout{60'000};
    /// Upper bound on the Lingering phase.
    std::chrono::milliseconds lingerTimeout{2'000};
    /// With a StreamTransform (TLS): close unless the handshake completes within this.
    /// Absolute, so a client trickling handshake bytes can't hold a connection open.
    std::chrono::milliseconds handshakeTimeout{10'000};
};

class Connection : public std::enable_shared_from_this<Connection> {
public:
    using Id = std::uint64_t;
    using ClosedCallback = std::function<void(const ConnectionPtr&)>;

    enum class CloseReason {
        None,        ///< still open
        PeerClosed,  ///< the client closed (FIN) or finished a lingering close
        Error,       ///< socket error, or a handler threw
        IdleTimeout,
        InputLimit,  ///< handler left more than maxBufferedInput unconsumed
        Local,       ///< close() / closeAfterFlush() called by the application
        ServerShutdown,
        TlsError,          ///< the StreamTransform reported a protocol error
        HandshakeTimeout,  ///< the StreamTransform handshake took too long
    };

    /// Created by TcpServer. `onClosed` is the server's bookkeeping hook.
    /// `transform` may be null (plain TCP).
    Connection(EventLoop& loop, Socket socket, Id id, Endpoint peer, const ConnectionLimits& limits,
               std::shared_ptr<const ConnectionHandler> handler, ClosedCallback onClosed,
               std::unique_ptr<StreamTransform> transform = nullptr);
    ~Connection();
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;
    Connection(Connection&&) = delete;
    Connection& operator=(Connection&&) = delete;

    /// Loop thread: register with the loop and call onOpen.
    void start();

    /// Queue bytes for sending. Thread-safe (data is copied when called off-loop).
    /// Ignored once the connection is closed.
    void send(std::string_view data);
    /// Close immediately, discarding pending output. Thread-safe.
    void close();
    /// Stop reading, flush pending output, then close gracefully. Thread-safe.
    void closeAfterFlush();

    /// Loop thread: stop reading from the socket (application flow control, e.g.
    /// while a request is being handled). Buffered input is kept, and TCP
    /// backpressure reaches the peer once the kernel buffers fill.
    void pauseReading();
    /// Loop thread: undo pauseReading(). If unconsumed input is buffered, onData is
    /// called for it again from a posted task (never re-entrantly), so pipelined
    /// requests that arrived meanwhile get processed without new bytes arriving.
    void resumeReading();

    [[nodiscard]] Id id() const noexcept { return id_; }
    [[nodiscard]] const Endpoint& peer() const noexcept { return peer_; }
    [[nodiscard]] EventLoop& loop() const noexcept { return loop_; }
    /// Thread-safe: true once the connection has fully closed. A worker can check it
    /// to skip expensive work for a client that has already gone.
    [[nodiscard]] bool isClosed() const noexcept { return closed_.load(std::memory_order_acquire); }

    // Loop thread only:
    [[nodiscard]] bool isOpen() const noexcept { return state_ == State::Open; }
    [[nodiscard]] CloseReason closeReason() const noexcept { return closeReason_; }
    /// True once a transform's handshake is done (always true without one).
    [[nodiscard]] bool secureChannelReady() const noexcept {
        return !transform_ || transform_->handshakeComplete();
    }
    [[nodiscard]] std::size_t bufferedOutput() const noexcept {
        return output_.size() - outputOffset_;
    }
    [[nodiscard]] const ConnectionLimits& limits() const noexcept { return limits_; }
    /// Per-connection protocol state (e.g. an HTTP parser).
    [[nodiscard]] std::any& context() noexcept { return context_; }

private:
    friend class TcpServer;

    enum class State { Created, Open, Draining, Lingering, Closed };

    void handleEvents(unsigned events);
    void handleRead();
    bool readPlain(bool& received, bool& peerClosed);
    bool readTransformed(bool& received, bool& peerClosed);
    void writeWire(std::string_view data);
    bool deliverInput();
    void scheduleRedelivery();
    void scheduleDrainNotification();
    void discardInput();
    void flush();
    void updateInterest();
    void beginDrain(CloseReason reason);
    void beginLinger();
    void armIdleTimer(EventLoop::Clock::duration delay);
    void onIdleTimer();
    void closeNow(CloseReason reason);

    EventLoop& loop_;
    Socket socket_;
    const Id id_;
    const Endpoint peer_;
    const ConnectionLimits limits_;
    const std::shared_ptr<const ConnectionHandler> handler_;
    ClosedCallback onClosed_;
    std::unique_ptr<StreamTransform> transform_;

    State state_ = State::Created;
    CloseReason closeReason_ = CloseReason::None;
    CloseReason drainReason_ = CloseReason::None;
    bool readingPaused_ = false;  // backpressure: too much unsent output
    bool appPaused_ = false;      // pauseReading()
    bool redeliveryPending_ = false;
    bool drainNotifyPending_ = false;
    bool shutdownSent_ = false;        // transform close_notify queued
    std::atomic<bool> closed_{false};  // mirrors state_ == Closed for other threads

    EventLoop::WatchId watchId_ = 0;
    EventLoop::TimerId idleTimer_ = 0;
    EventLoop::TimerId lingerTimer_ = 0;
    EventLoop::TimerId handshakeTimer_ = 0;
    EventLoop::Clock::time_point lastActivity_;

    std::string input_;
    std::string output_;
    std::string raw_;               // scratch: undecoded bytes from the socket (transform only)
    std::string wire_;              // scratch: transform output for the socket
    std::size_t outputOffset_ = 0;  // bytes of output_ already sent
    std::any context_;
};

}  // namespace hs::net
