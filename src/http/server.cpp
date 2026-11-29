#include "hs/http/server.hpp"

#include "hs/utils/strings.hpp"

#include <algorithm>
#include <any>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace hs::http {

namespace {

constexpr std::string_view kAllowedMethods = "GET, HEAD, POST, PUT, DELETE, OPTIONS, PATCH";
constexpr std::string_view kContinue = "HTTP/1.1 100 Continue\r\n\r\n";

bool isImplemented(Method m) {
    switch (m) {
        case Method::Get:
        case Method::Head:
        case Method::Post:
        case Method::Put:
        case Method::Delete:
        case Method::Options:
        case Method::Patch:
            return true;
        case Method::Connect:
        case Method::Trace:
        case Method::Other:
            break;
    }
    return false;
}

// The Date header has one-second resolution, so each thread formats it once per
// second instead of once per response (snprintf was ~20% of a small request).
const std::string& currentHttpDate() {
    thread_local std::int64_t cachedSecond = -1;
    thread_local std::string cached;
    const auto now = std::chrono::system_clock::now();
    const std::int64_t second =
        std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
    if (second != cachedSecond) {
        cached = httpDate(now);
        cachedSecond = second;
    }
    return cached;
}

std::string serializeFor(const Response& res, bool head, bool keepAlive, bool http10) {
    return serialize(res, {.headRequest = head,
                           .keepAlive = keepAlive,
                           .http10Client = http10,
                           .date = currentHttpDate()});
}

// How far ahead of the client a streamed body may run, and the read size per step.
constexpr std::size_t kStreamWindow = std::size_t{256} * 1024;
constexpr std::size_t kStreamChunk = std::size_t{64} * 1024;

}  // namespace

// Per-connection HTTP state. Lives in Connection::context(); loop thread only.
struct HttpServer::ConnState {
    explicit ConnState(const ParserLimits& limits) : parser(limits) {}

    enum class Phase { None, Header, Body };

    Parser parser;
    bool inFlight = false;      // a request is with a worker; reading is paused
    bool closing = false;       // a final response was sent; ignore further input
    bool continueSent = false;  // 100-continue handled for the current request
    Phase phase = Phase::None;
    net::EventLoop::TimerId timer = 0;

    // A response body being streamed; while set, inFlight is true and reading is paused.
    struct Stream {
        std::shared_ptr<BodySource> source;
        std::optional<std::uint64_t> remaining;  // known length still to send
        bool chunked = false;
        bool close = false;
        // Deliberately uninitialized (std::vector would zero-fill it): read() overwrites
        // exactly the bytes it returns, and only those are sent.
        std::unique_ptr<char[]> buffer;  // NOLINT(*-avoid-c-arrays): see above
        std::size_t bufferSize = 0;
    };
    std::optional<Stream> stream;
};

HttpServer::HttpServer(HttpServerOptions options, Handler handler)
    : options_(std::move(options)),
      handler_(std::make_shared<const Handler>(std::move(handler))),
      pool_(options_.workerThreads > 0
                ? std::make_unique<concurrency::ThreadPool>(
                      concurrency::ThreadPoolOptions{.threads = options_.workerThreads,
                                                     .queueCapacity = options_.workerQueueCapacity})
                : nullptr),
      tcp_(options_.tcp, makeConnectionHandler()) {
    if (!*handler_) throw std::invalid_argument("HttpServer needs a handler");
    // An incomplete head stays in the connection's input buffer until it's complete,
    // so the buffer has to be able to hold the largest head the parser accepts.
    const ParserLimits& l = options_.limits;
    if (l.maxRequestLine + l.maxHeaderBytes > options_.tcp.connection.maxBufferedInput) {
        throw std::invalid_argument("maxBufferedInput is smaller than the largest request head");
    }
}

HttpServer::~HttpServer() {
    try {
        stop();
    } catch (const std::exception& e) {
        std::cerr << "[http] stop failed during destruction: " << e.what() << '\n';
    }
}

void HttpServer::start() {
    if (stopped_) throw std::logic_error("HttpServer cannot be restarted after stop()");
    tcp_.start();
}

void HttpServer::stop(std::chrono::milliseconds drainTimeout) {
    // Order matters: finish worker tasks while the event loops still exist (their
    // replies are posted to those loops), then drain and close the connections.
    if (pool_) pool_->shutdown(concurrency::ShutdownMode::Finish);
    tcp_.stop(drainTimeout);
    stopped_ = true;
}

HttpServer::Stats HttpServer::stats() const {
    return {.requests = requests_.load(),
            .parseErrors = parseErrors_.load(),
            .timeouts = timeouts_.load(),
            .rejectedBusy = rejectedBusy_.load(),
            .handlerErrors = handlerErrors_.load(),
            .streamErrors = streamErrors_.load(),
            .workerQueueDepth = pool_ ? pool_->stats().queued : 0,
            .busyWorkers = pool_ ? pool_->stats().busy : 0};
}

HttpServer::ConnState& HttpServer::state(const net::ConnectionPtr& conn) {
    return *std::any_cast<std::shared_ptr<ConnState>&>(conn->context());
}

net::ConnectionHandler HttpServer::makeConnectionHandler() {
    net::ConnectionHandler h;
    h.onOpen = [this](const net::ConnectionPtr& conn) {
        conn->context() = std::make_shared<ConnState>(options_.limits);
    };
    h.onData = [this](const net::ConnectionPtr& conn, std::string& input) { process(conn, input); };
    h.onClose = [](const net::ConnectionPtr& conn) {
        if (auto* st = std::any_cast<std::shared_ptr<ConnState>>(&conn->context())) {
            cancelTimer(conn, **st);
            (*st)->stream.reset();  // release the body source (e.g. close the file) now
        }
    };
    h.onOutputDrained = [this](const net::ConnectionPtr& conn) {
        if (auto* st = std::any_cast<std::shared_ptr<ConnState>>(&conn->context())) {
            if ((*st)->stream) pump(conn, **st);
        }
    };
    return h;
}

void HttpServer::process(const net::ConnectionPtr& conn, std::string& input) {
    ConnState& st = state(conn);
    while (!st.inFlight && !st.closing) {
        // A client that pipelines requests without reading the responses: stop
        // producing output. The connection offers the input again once it drains.
        if (conn->bufferedOutput() > conn->limits().maxBufferedOutput) return;

        const std::size_t used = st.parser.feed(input);
        input.erase(0, used);

        if (st.parser.failed()) {
            ++parseErrors_;
            reject(conn, st, st.parser.error().status, st.parser.error().reason);
            return;
        }

        if (!st.parser.complete()) {
            if (st.parser.headersComplete() && !st.continueSent) {
                // Headers are in and a body is expected: answer Expect before reading it.
                st.continueSent = true;
                const Request& r = st.parser.request();
                const auto expect = r.headers.get("expect");
                if (expect && r.version == Version{1, 1}) {
                    if (!utils::iequals(*expect, "100-continue")) {
                        reject(conn, st, StatusCode::ExpectationFailed, "unsupported expectation");
                        return;
                    }
                    conn->send(kContinue);
                }
            }
            updateTimer(conn, st, input);
            return;
        }

        cancelTimer(conn, st);
        Request request = st.parser.takeRequest();
        st.parser.reset();
        st.continueSent = false;
        dispatch(conn, st, std::move(request));
    }
}

void HttpServer::dispatch(const net::ConnectionPtr& conn, ConnState& st, Request request) {
    ++requests_;
    request.remoteAddress = net::clientAddress(conn->peer());
    const bool head = request.methodId == Method::Head;

    if (!isImplemented(request.methodId)) {
        reject(conn, st, StatusCode::NotImplemented, "method not implemented");
        return;
    }
    // Expect is only defined for HTTP/1.1; a 1.0 request's Expect is ignored.
    if (const auto expect = request.headers.get("expect");
        expect && request.version == Version{1, 1} && !utils::iequals(*expect, "100-continue")) {
        reject(conn, st, StatusCode::ExpectationFailed, "unsupported expectation");
        return;
    }

    const bool keepAlive = request.keepAlive();
    const bool http10 = request.version == Version{1, 0};

    if (request.methodId == Method::Options && request.target == "*") {
        Response res(StatusCode::NoContent);
        res.setHeader("Allow", kAllowedMethods);
        deliver(conn, st, prepare(res, head, keepAlive, http10));
        return;
    }

    if (!pool_) {
        const Response res = runHandler(request);
        deliver(conn, st, prepare(res, head, keepAlive, http10));
        return;
    }

    // Hand off to a worker. Reading pauses until the reply is back, so later
    // pipelined requests wait in the buffer and responses stay in order.
    st.inFlight = true;
    conn->pauseReading();
    const std::weak_ptr<net::Connection> weak = conn;
    auto task = [this, weak, request = std::move(request), head, keepAlive, http10]() mutable {
        const Response res = runHandler(request);
        // Serialize on the worker; only the socket writes happen on the loop.
        auto prepared = std::make_shared<Prepared>(prepare(res, head, keepAlive, http10));
        const net::ConnectionPtr c = weak.lock();
        if (!c) return;  // the client went away; nothing to deliver
        c->loop().post([this, weak, prepared] {
            const net::ConnectionPtr c2 = weak.lock();
            if (!c2 || c2->isClosed()) return;
            ConnState& s2 = state(c2);
            s2.inFlight = false;
            const bool close = prepared->close;
            const bool streaming = prepared->source != nullptr;
            deliver(c2, s2, std::move(*prepared));
            if (!close && !streaming) c2->resumeReading();  // re-offers any pipelined input
        });
    };
    if (pool_->trySubmit(std::move(task)) != concurrency::SubmitStatus::Accepted) {
        st.inFlight = false;
        ++rejectedBusy_;
        reject(conn, st, StatusCode::ServiceUnavailable, "server busy, retry later", head);
    }
}

Response HttpServer::runHandler(Request& request) {
    Response res;
    try {
        (*handler_)(request, res);
        return res;
    } catch (const std::exception& e) {
        std::cerr << "[http] handler threw: " << e.what() << '\n';
    } catch (...) {
        std::cerr << "[http] handler threw a non-exception\n";
    }
    // Never send exception text to the client: it can leak internals.
    ++handlerErrors_;
    return Response(StatusCode::InternalServerError, "internal server error\n",
                    "text/plain; charset=utf-8");
}

HttpServer::Prepared HttpServer::prepare(const Response& res, bool head, bool keepAlive,
                                         bool http10) {
    Prepared p;
    const BodyFraming framing = framingFor(res, http10);
    const bool bodyAllowed = statusAllowsBody(res.status());
    p.close =
        !keepAlive || res.closeRequested() || (bodyAllowed && framing == BodyFraming::UntilClose);
    p.bytes = serializeFor(res, head, keepAlive, http10);
    if (!head && bodyAllowed && res.bodySource()) {
        p.source = res.bodySource();
        p.chunked = framing == BodyFraming::Chunked;
    }
    return p;
}

void HttpServer::deliver(const net::ConnectionPtr& conn, ConnState& st, Prepared p) {
    conn->send(p.bytes);
    if (!p.source) {
        if (p.close) finish(conn, st, true);
        return;
    }
    // Stream the body: requests behind this one wait until it's done (in order).
    ConnState::Stream stream;
    stream.remaining = p.source->size();
    stream.source = std::move(p.source);
    stream.chunked = p.chunked;
    stream.close = p.close;
    // One step's worth, but never more than the body: a 1 KiB file shouldn't cost a
    // 64 KiB allocation, and zero-filling it was most of a small file's CPU time.
    stream.bufferSize = static_cast<std::size_t>(
        std::min<std::uint64_t>(kStreamChunk, stream.remaining.value_or(kStreamChunk)));
    stream.buffer =
        std::make_unique_for_overwrite<char[]>(stream.bufferSize);  // NOLINT(*-avoid-c-arrays)
    st.stream = std::move(stream);
    st.inFlight = true;
    conn->pauseReading();
    pump(conn, st);
}

// Sends the next part of a streamed body, keeping at most kStreamWindow bytes
// queued ahead of the client. Called again by onOutputDrained when that drains.
void HttpServer::pump(const net::ConnectionPtr& conn, ConnState& st) {
    while (st.stream && !conn->isClosed() && conn->bufferedOutput() < kStreamWindow) {
        ConnState::Stream& s = *st.stream;
        std::size_t want = s.bufferSize;
        if (s.remaining)
            want = static_cast<std::size_t>(std::min<std::uint64_t>(want, *s.remaining));

        std::size_t n = 0;
        if (want > 0) {
            try {
                n = s.source->read({s.buffer.get(), want});
            } catch (const std::exception& e) {
                std::cerr << "[http] body source failed: " << e.what() << '\n';
                n = 0;
                s.remaining = s.remaining.value_or(0) + 1;  // force the "ended early" path
            }
            n = std::min(n, want);  // a misbehaving source can't overrun the buffer or length
        }

        if (n == 0) {
            if (s.remaining && *s.remaining > 0) {
                // The status line promised more bytes than we can send: the only honest
                // option is to cut the connection so the client sees the truncation.
                ++streamErrors_;
                st.stream.reset();
                st.closing = true;
                cancelTimer(conn, st);
                conn->close();
                return;
            }
            if (s.chunked) conn->send("0\r\n\r\n");  // last-chunk, no trailers
            const bool close = s.close;
            st.stream.reset();
            st.inFlight = false;
            finish(conn, st, close);
            if (!close) conn->resumeReading();  // continue with pipelined requests
            return;
        }

        if (s.remaining) *s.remaining -= n;
        const std::string_view data(s.buffer.get(), n);
        if (s.chunked) {
            std::string framed;
            framed.reserve(n + 16);
            std::array<char, 16> hex{};
            const auto [end, ec] = std::to_chars(hex.data(), hex.data() + hex.size(), n, 16);
            framed.append(hex.data(), end);
            framed += "\r\n";
            framed.append(data);
            framed += "\r\n";
            conn->send(framed);
        } else {
            conn->send(data);
        }
    }
}

void HttpServer::finish(const net::ConnectionPtr& conn, ConnState& st, bool close) {
    if (!close) return;
    st.closing = true;
    cancelTimer(conn, st);
    conn->closeAfterFlush();  // lingering close: the response survives unread input
}

void HttpServer::reject(const net::ConnectionPtr& conn, ConnState& st, StatusCode status,
                        std::string_view reason, bool head) {
    Response res(status, std::string(reason) + "\n", "text/plain; charset=utf-8");
    if (status == StatusCode::ServiceUnavailable) {
        res.setHeader("Retry-After", std::to_string(options_.retryAfter.count()));
    }
    deliver(conn, st, prepare(res, head, /*keepAlive=*/false, /*http10=*/false));
}

void HttpServer::updateTimer(const net::ConnectionPtr& conn, ConnState& st,
                             const std::string& input) {
    using Phase = ConnState::Phase;
    Phase want = Phase::None;
    if (!st.parser.idle() || !input.empty()) {
        want = st.parser.headersComplete() ? Phase::Body : Phase::Header;
    }
    if (want == st.phase) return;

    cancelTimer(conn, st);
    const auto timeout = want == Phase::Header ? options_.headerTimeout : options_.bodyTimeout;
    if (want == Phase::None || timeout.count() <= 0) return;

    st.phase = want;
    const std::weak_ptr<net::Connection> weak = conn;
    st.timer = conn->loop().runAfter(timeout, [this, weak] {
        const net::ConnectionPtr c = weak.lock();
        if (!c || c->isClosed()) return;
        ConnState& s = state(c);
        s.timer = 0;
        s.phase = Phase::None;
        if (s.inFlight || s.closing) return;
        ++timeouts_;
        reject(c, s, StatusCode::RequestTimeout, "request timed out");
    });
}

void HttpServer::cancelTimer(const net::ConnectionPtr& conn, ConnState& st) {
    if (st.timer != 0) conn->loop().cancelTimer(st.timer);
    st.timer = 0;
    st.phase = ConnState::Phase::None;
}

}  // namespace hs::http
