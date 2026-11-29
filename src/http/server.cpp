#include "hs/http/server.hpp"

#include "hs/utils/strings.hpp"

#include <any>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>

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

std::string serializeFor(const Response& res, bool head, bool keepAlive, bool http10) {
    const std::string date = httpDate(std::chrono::system_clock::now());
    return serialize(res, {.headRequest = head,
                           .keepAlive = keepAlive,
                           .http10Client = http10 && keepAlive,
                           .date = date});
}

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
            .handlerErrors = handlerErrors_.load()};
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
        deliver(conn, st, serializeFor(res, head, keepAlive, http10), !keepAlive);
        return;
    }

    if (!pool_) {
        const Response res = runHandler(request);
        deliver(conn, st, serializeFor(res, head, keepAlive, http10),
                !keepAlive || res.closeRequested());
        return;
    }

    // Hand off to a worker. Reading pauses until the reply is back, so later
    // pipelined requests wait in the buffer and responses stay in order.
    st.inFlight = true;
    conn->pauseReading();
    const std::weak_ptr<net::Connection> weak = conn;
    auto task = [this, weak, request = std::move(request), head, keepAlive, http10]() mutable {
        const Response res = runHandler(request);
        const bool close = !keepAlive || res.closeRequested();
        auto bytes =
            std::make_shared<const std::string>(serializeFor(res, head, keepAlive, http10));
        const net::ConnectionPtr c = weak.lock();
        if (!c) return;  // the client went away; nothing to deliver
        c->loop().post([weak, bytes, close] {
            const net::ConnectionPtr c2 = weak.lock();
            if (!c2 || c2->isClosed()) return;
            ConnState& s = state(c2);
            s.inFlight = false;
            deliver(c2, s, *bytes, close);
            if (!close) c2->resumeReading();  // re-offers any pipelined input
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

void HttpServer::deliver(const net::ConnectionPtr& conn, ConnState& st, const std::string& bytes,
                         bool close) {
    conn->send(bytes);
    if (close) {
        st.closing = true;
        cancelTimer(conn, st);
        conn->closeAfterFlush();  // lingering close: the response survives unread input
    }
}

void HttpServer::reject(const net::ConnectionPtr& conn, ConnState& st, StatusCode status,
                        std::string_view reason, bool head) {
    Response res(status, std::string(reason) + "\n", "text/plain; charset=utf-8");
    if (status == StatusCode::ServiceUnavailable) {
        res.setHeader("Retry-After", std::to_string(options_.retryAfter.count()));
    }
    deliver(conn, st, serializeFor(res, head, /*keepAlive=*/false, /*http10=*/false), true);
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
