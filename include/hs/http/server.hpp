#pragma once

#include "hs/concurrency/thread_pool.hpp"
#include "hs/http/parser.hpp"
#include "hs/http/request.hpp"
#include "hs/http/response.hpp"
#include "hs/networking/tcp_server.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

namespace hs::http {

struct HttpServerOptions {
    net::TcpServerOptions tcp;  // bind address, I/O threads, connection limits, idle timeout
    ParserLimits limits;

    /// 0: handlers run on the I/O threads and must never block.
    /// >0: handlers run on a pool of this many workers; a full queue answers 503.
    std::size_t workerThreads = 0;
    std::size_t workerQueueCapacity = 1024;
    std::chrono::seconds retryAfter{1};  // sent with 503

    /// From a request's first byte until its headers are complete. Defeats slowloris.
    std::chrono::milliseconds headerTimeout{10'000};
    /// From the end of the headers until the body is complete.
    std::chrono::milliseconds bodyTimeout{30'000};
};

/// Gets a mutable request so routing and middleware can annotate it (params,
/// attributes). A callable taking `const Request&` works too.
using Handler = std::function<void(Request&, Response&)>;

// HTTP/1.1 on top of TcpServer.
//
// Per connection, requests are handled strictly one at a time: while a request is
// with the handler, reading is paused and later pipelined requests wait in the
// buffer. That keeps responses in request order without any reordering logic, and
// means a client can't queue unbounded work. Keep-alive is the default for HTTP/1.1.
//
// Responses the server generates itself: 400/413/414/431/501/505 for malformed
// requests (the parser's reason goes in the body; the connection is closed),
// 408 on header/body timeout, 417 for an unknown Expect, 503 + Retry-After when the
// worker queue is full, 500 if the handler throws (no exception text is sent).
// "Expect: 100-continue" gets an interim 100 response before the body is read.
// "OPTIONS *" is answered directly with the supported methods.
class HttpServer {
public:
    struct Stats {
        std::uint64_t requests = 0;        // complete requests handed to the handler
        std::uint64_t parseErrors = 0;     // rejected as malformed
        std::uint64_t timeouts = 0;        // 408
        std::uint64_t rejectedBusy = 0;    // 503 from a full worker queue
        std::uint64_t handlerErrors = 0;   // 500 from a throwing handler
        std::uint64_t streamErrors = 0;    // body source failed mid-response (connection closed)
        std::size_t workerQueueDepth = 0;  // requests waiting for a worker
        std::size_t busyWorkers = 0;       // workers running a handler
    };

    HttpServer(HttpServerOptions options, Handler handler);
    ~HttpServer();  // stop()

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;
    HttpServer(HttpServer&&) = delete;
    HttpServer& operator=(HttpServer&&) = delete;

    void start();
    /// Finishes in-flight handlers, then drains and closes connections. Idempotent;
    /// the server can't be restarted afterwards.
    void stop(std::chrono::milliseconds drainTimeout = std::chrono::seconds(5));

    [[nodiscard]] net::Endpoint localEndpoint() const { return tcp_.localEndpoint(); }
    [[nodiscard]] Stats stats() const;
    [[nodiscard]] net::TcpServer::Stats connectionStats() const { return tcp_.stats(); }

private:
    struct ConnState;

    net::ConnectionHandler makeConnectionHandler();
    void process(const net::ConnectionPtr& conn, std::string& input);
    void dispatch(const net::ConnectionPtr& conn, ConnState& st, Request request);
    Response runHandler(Request& request);
    // A serialized response head (or whole response) plus an optional body to stream.
    struct Prepared {
        std::string bytes;
        std::shared_ptr<BodySource> source;  // set: stream it after `bytes`
        bool chunked = false;
        bool close = false;
    };
    static Prepared prepare(const Response& res, bool head, bool keepAlive, bool http10);
    void deliver(const net::ConnectionPtr& conn, ConnState& st, Prepared p);
    void pump(const net::ConnectionPtr& conn, ConnState& st);
    static void finish(const net::ConnectionPtr& conn, ConnState& st, bool close);
    void reject(const net::ConnectionPtr& conn, ConnState& st, StatusCode status,
                std::string_view reason, bool head = false);
    void updateTimer(const net::ConnectionPtr& conn, ConnState& st, const std::string& input);
    static void cancelTimer(const net::ConnectionPtr& conn, ConnState& st);
    static ConnState& state(const net::ConnectionPtr& conn);

    HttpServerOptions options_;
    std::shared_ptr<const Handler> handler_;
    std::unique_ptr<concurrency::ThreadPool> pool_;  // null when handlers run inline
    net::TcpServer tcp_;                             // after pool_: its handler uses it
    bool stopped_ = false;

    std::atomic<std::uint64_t> requests_{0};
    std::atomic<std::uint64_t> parseErrors_{0};
    std::atomic<std::uint64_t> timeouts_{0};
    std::atomic<std::uint64_t> rejectedBusy_{0};
    std::atomic<std::uint64_t> handlerErrors_{0};
    std::atomic<std::uint64_t> streamErrors_{0};
};

}  // namespace hs::http
