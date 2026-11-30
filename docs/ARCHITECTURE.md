# Architecture

How the server is built and why. This describes the code as it is.
- [Deviations from the original plan](#deviations-from-the-original-plan) lists every place the result differs from the design drawn up before it was written.
- [The appendix](#appendix-the-original-server-audited-2026-11-29) keeps the audit of the original Windows server the project started from.

## Overview

```
                      ┌─────────────── I/O threads (N event loops; default: one per core) ───────────────┐
 clients ──TCP──▶     │ TcpServer: accept on loop 0 → hand each connection to a loop (round robin)        │
                      │   per-IP cap, max connections, fd-exhaustion shedding                             │
                      │ Connection (owned by exactly one loop):                                           │
                      │   socket ⇄ [StreamTransform: TLS via OpenSSL memory BIOs] ⇄ input/output buffers  │
                      │   non-blocking read/write, output cap pauses reading, idle/handshake timeouts     │
                      │ HttpServer: incremental Parser → one request at a time per connection            │
                      │   header/body timeouts (408), 100-continue, keep-alive, pipelining in order       │
                      └───────────────┬─────────────────────────────────────────────▲─────────────────────┘
                                      │ workers = 0: run the handler right here      │ response posted back
                                      │ workers > 0: submit to the pool ────────┐    │ (loop.post + wakeup)
                                      ▼                                        ▼    │
                      ┌──────── handler chain ─────────┐        ┌──── ThreadPool (M threads) ────┐
                      │ Router: middleware → trie      │        │ BoundedQueue; full → 503 +     │
                      │ match → handler(req, res)      │        │ Retry-After, answered by loop  │
                      └────────────────────────────────┘        └────────────────────────────────┘
                      Response: string body, or a BodySource streamed by the loop ≤ 256 KiB ahead of the client
```

The library is layered bottom-up. Each layer only knows the ones below it:

| Layer | Headers (`include/hs/`) | Role |
|---|---|---|
| utilities | `utils/strings`, `utils/json`, `utils/json_value` | Case-insensitive helpers, percent-decoding, a JSON writer that escapes for HTML contexts, a strict JSON reader |
| concurrency | `concurrency/bounded_queue`, `thread_pool` | MPMC queue with a hard bound, a fixed pool that reports when it's full |
| networking | `networking/socket`, `event_loop`, `connection`, `tcp_server`, `stream_transform`, `endpoint` | RAII sockets, reactor loops (epoll / WSAPoll), connections with backpressure, the accept path |
| HTTP | `http/parser`, `request`, `response`, `headers`, `status`, `server`, `static_support` | Strict incremental parser, serializer, the HTTP/1.1 connection state machine, ETag/Range/date helpers |
| routing | `routing/router` | Segment trie with `:param` and `*wildcard`, middleware chain, automatic 404/405/HEAD/OPTIONS |
| features | `middleware/middleware`, `filesystem/static_files`, `security/*`, `cache/lru_cache`, `monitoring/*`, `client/https_client` | Security headers, CORS, rate limiting, request IDs, access logs, metrics; static files with a 3-layer path guard; TLS; password hashing; a sharded LRU cache; an HTTPS client |
| applications | `apps/hs_server`, `examples/*` | The packaged server and the examples, built only on the public headers |

Platform code lives only in `src/networking/platform/`:
- **Linux:** `epoll_poller.cpp` (level-triggered epoll, with an `eventfd` for wakeups) and `socket_posix.cpp`
- **Windows:** `wsapoll_poller.cpp` (WSAPoll, with a self-connected UDP socket for wakeups) and `socket_win32.cpp`

Everything above them is shared.

## A request's path

1. **Accept.** Loop 0 accepts in a bounded batch per readiness event. Each new connection is refused if it would exceed `maxConnections` or the per-address cap. On `EMFILE`/`ENFILE`, the server sheds a connection using a reserve descriptor instead of spinning. The socket gets `TCP_NODELAY` and is posted to its owner loop.
2. **Read.** On readiness, the `Connection` reads up to `readChunkSize` at a time into a per-thread scratch buffer and appends only what arrived. With TLS, ciphertext goes into the transform's memory BIO and plaintext comes out; handshake records go straight back to the socket.
3. **Parse.** `HttpServer` feeds the input to the connection's `Parser`, which consumes only complete lines and keeps partial input for the next read. A framing error is answered (400/413/414/431/501/505) and the connection closes after the response.
4. **Dispatch.** Reading pauses while a request is with the handler, so later pipelined requests wait in the buffer, and responses can't be reordered or piled up.
   - With `workers = 0`, the handler runs on the loop thread.
   - With a pool, the request moves to a worker. If the queue is full, the loop answers 503 itself.
5. **Handle.** `Router::handle` runs the middleware chain, then the matched handler; each middleware calls `next()` at most once. A handler that throws becomes a 500 with no exception text sent.
6. **Respond.** The response is serialized with `Date` (cached per second per thread), framing headers and `Connection`. A string body goes out with the headers. A `BodySource` is pumped by the loop in steps of up to 64 KiB, never more than 256 KiB ahead of what the client has taken.
7. **Next.** On keep-alive, the connection resumes reading and handles the next buffered request. Otherwise it closes after flushing, lingering briefly so the client reads the response before seeing a reset.

## Threading and ownership rules

- **Each connection belongs to exactly one loop thread.** All of its state is touched only there, so connection code needs no locks. Other threads reach a connection only through `EventLoop::post()`, which queues a task and wakes the loop.
- **Workers never touch connections.** A worker gets the request by value, builds a `Response`, and posts it back. The posted task holds a `weak_ptr` to the connection: if the client left meanwhile, the response is dropped.
- **Shared structures lock internally,** with narrow scopes:
  - the thread pool's queue
  - the rate limiter (16 shards)
  - the LRU cache (16 shards)
  - the metrics registry (only to create a new label combination; updates are atomic)
  - the logger (a bounded queue to one writer thread; it drops and counts lines rather than blocking)
- **Lifetimes are explicit.** The router must outlive the server whose handler points into it, and the examples and `hs_server` declare things in that order. `HttpServer::stop()` stops accepting, lets in-flight responses finish for a grace period, then closes everything and joins the threads.
- **Signals:** programs block `SIGINT`/`SIGTERM` before starting any thread and `sigwait` for them in `main`, so no handler code runs in signal context. On Windows the console control handler does the same.

## Bounds: every resource has a limit

| Resource | Limit | When exceeded |
|---|---|---|
| Connections | `maxConnections` (10 000), optional per client address | Closed at accept |
| File descriptors | — | One connection is shed using a reserve descriptor; accepting continues |
| Request line / headers / header count | 8 KiB / 16 KiB / 100 | 414 / 431 / 431 |
| Request body | `maxBodySize` (1 MiB) | 413, before reading it |
| Time to send headers / body | 10 s / 30 s | 408 (slowloris defence) |
| Idle keep-alive connection | 60 s | Closed |
| TLS handshake | 10 s, absolute | Closed: trickling bytes doesn't extend it |
| Unconsumed input | 1 MiB | Closed |
| Pending output | 4 MiB | Reading pauses until it drains to half |
| Streamed body | 256 KiB ahead of the client | The source isn't read until the client catches up |
| Worker queue | `workerQueueCapacity` (1024) | 503 + `Retry-After` |
| Requests per client | Token bucket (optional middleware) | 429 + `Retry-After` |
| Rate-limiter / cache memory | 100 000 keys / byte budget | Oldest entries evicted |
| Log lines in flight | 8192 | Dropped and counted, never blocking a request |
| JSON input | Depth 64, 4 MiB | Parse error |

## TLS: OpenSSL with memory BIOs

OpenSSL never touches the socket. The connection moves ciphertext between the socket and a pair of memory BIOs (`StreamTransform`), and the rest of the stack sees only plaintext.

**Why this design:**
- one TLS state machine works with any I/O backend, including a future IOCP one
- it can be tested without sockets
- the handshake runs inside the event loop with no extra threads

**Configuration:**
- TLS 1.2 minimum, or 1.3 only
- AEAD cipher suites
- no compression or renegotiation, and server cipher preference
- ALPN `http/1.1`
- the key is checked against the certificate at startup (`TlsContext::create` throws)
- on shutdown, clients get `close_notify`

## HTTP/1.1 engine

The parser is a hand-written incremental state machine. It is fuzzed with libFuzzer and was mutation-tested. It rejects the classic request-smuggling ambiguities:
- `Content-Length` together with `Transfer-Encoding`
- duplicate or malformed `Content-Length`
- a `Transfer-Encoding` whose last coding isn't `chunked`
- `Transfer-Encoding` in HTTP/1.0
- obs-fold, whitespace before a colon, bare CR or LF
- non-token field names, control characters in values
- a missing or repeated `Host`

Trailer fields are syntax-checked and discarded rather than merged into the headers, since merging them is itself a smuggling vector.

HTTP/1.1 is keep-alive by default; HTTP/1.0 is keep-alive only on request. `Expect: 100-continue` gets an interim response before the body is read. HEAD shares the GET handler and has its body suppressed. `OPTIONS *` and per-route `OPTIONS` are answered automatically. Exhaustive RFC 9112 compliance is **not** claimed; [TESTING.md](TESTING.md) and the tests define what is verified.

## Routing and middleware

```cpp
hs::routing::Router router;
router.use(hs::middleware::requestId());
router.use(hs::middleware::securityHeaders());
router.get("/api/users/:id", [](hs::http::Request& req, hs::http::Response& res) {
    hs::utils::JsonWriter w;
    w.beginObject().key("id").value(req.param("id").value_or("")).endObject();
    res.setJson(w.str());
});
router.get("/static/*path", hs::filesystem::staticFiles({.root = "public"}));

hs::http::HttpServerOptions options;
options.tcp.bind = {"0.0.0.0", 8080};
hs::http::HttpServer server(options, router.handler());  // router outlives server
server.start();
```

- **Matching.** The router is a trie of path segments, each segment percent-decoded on its own, so `%2F` stays inside a parameter. Static segments beat `:param`, which beats `*wildcard`, with backtracking.
- **Errors.**
  - a path that matches with the wrong method: 405 with an `Allow` header listing every method any matching pattern accepts
  - no match: 404
  - malformed percent-encoding: 400
- **Middleware** is `void(Request&, Response&, const Next&)`. It can change the request, call `next()`, change the response afterwards, or answer without calling `next()`. There's no inheritance hierarchy.
- **Built-in middleware:**
  - security headers: CSP, `nosniff`, framing, Referrer-Policy, optional HSTS
  - CORS
  - token-bucket rate limiting
  - request IDs
  - an access log (path only, never the query)
  - HTTP metrics

## Static files

`filesystem::staticFiles` resolves the requested path through **three independent checks**. Any two of them stop every attack in the test corpus, so removing one layer doesn't open a hole. That was verified by removing each layer in turn.
1. **Lexical:** each segment is refused if it is empty, `.` or `..`, contains a control character (including NUL) or one of `\ : < > " | ? *`, ends in a dot or space, or is a Windows device name (`CON`, `NUL`, ...). Dotfiles are refused unless allowed.
2. **The real filesystem, one component at a time:** a symlink is refused unless symlinks are allowed.
3. **The canonical result:** it must stay inside the root, and the real names must pass the same rules. This catches Windows 8.3 short names.

Only regular files are served, so a FIFO can't hang a worker.

Responses carry:
- `ETag` (size + modification time) and `Last-Modified`
- conditional requests with RFC precedence: `If-None-Match` over `If-Modified-Since`
- single byte ranges with `If-Range` (a multi-range request gets the whole file)

Directory listings are HTML-escaped. The optional cache keeps small files in memory and revalidates every hit against the file's current size and modification time, so an edited file is never served stale.

## Observability

- `monitoring::Registry`: counters, gauges, histograms, labelled families and scrape-time callbacks, rendered in the Prometheus text format.
- `monitoring::Logger`: logfmt with escaping, so data can't forge lines. Secret-looking field names are redacted.
- `registerServerMetrics()`: connections, rejections, parse errors, timeouts, 503s, worker queue depth and busy workers.
- The **costs are measured** in [BENCHMARKS.md](BENCHMARKS.md): the metrics middleware costs 11% at 535k req/s, because the shared atomic counters contend.

## The packaged server

`apps/hs_server` composes the pieces above from a TOML configuration with command-line overrides ([CLI.md](CLI.md)). It's assembled in a library (`ServerApp`), so the integration tests run exactly what ships. It's packaged as a container image, a `.deb` and a `.tar.gz`.

## Design decisions, with evidence

| Decision | Why | Evidence |
|---|---|---|
| Event loop, with an optional worker pool | Slow clients cost a buffer, not a thread; blocking handlers still have a place to run | At 1024 connections: 494k req/s and p99 5 ms, against 269k req/s and p99 349 ms for thread-per-connection |
| Handlers on the I/O threads by default | Handing off to a pool costs more than a trivial handler | Plaintext at 8 threads: 535k vs 235k req/s |
| Memory-BIO TLS | One TLS path for every backend, testable without sockets | 30 TLS tests; TSan-clean with an instrumented OpenSSL |
| Strict parser, no leniency | Lenient parsers are where smuggling lives | Fuzzed; each rule mutation-checked |
| Three path-guard layers | Defence in depth for the most attacked code | Any two stop the corpus (removal of each layer was mutation-tested). The cost: small static files are 2× behind nginx |
| File cache off by default | It gains little because validation still runs | +18–20% for small files only |
| Bounded everything | Overload must degrade, not exhaust memory | See the table above; each limit has a test |

## Deviations from the original plan

The design was written before the code (Phase 0). Where the result differs, and why:

- **No `Server` facade.** The plan sketched `Server server(config); server.get(...); server.run()`. The built design composes `Router` and `HttpServer` explicitly, which keeps routing testable without sockets and keeps lifetimes visible. `apps/hs_server` provides the configuration-driven facade.
- **No selectable thread-per-connection mode in the server.** It exists as a separate baseline (`benchmarks/threaded_server.cpp`) using the same parser, router and handlers, which is what the comparison needed.
- **No IOCP backend.** Windows uses WSAPoll, which costs O(n) per wait. That's fine for hundreds to a few thousand connections. The memory-BIO TLS design keeps IOCP possible.
- **No `sendfile`/`TransmitFile` yet.** Files are copied through user space, so 1 MiB files are 1.6× behind nginx. Measured, and listed as a follow-up.
- **Additions not in the plan:**
  - a strict JSON *reader* (the fileshare app needed one)
  - an HTTPS client, used by the fileshare app's holiday API and verified against the system trust store
  - toml++ as a dependency for `hs_server`'s configuration
- **Handler signature** is `void(Request&, Response&)` rather than taking a `const Request&`, so middleware can annotate requests with parameters and attributes.

---

## Appendix: the original server (audited 2026-11-29)

The project started as a single-file Windows HTTPS server. This is the audit that motivated the rewrite, unchanged. Every security finding it lists is fixed in the new engine or the ported app; see [SECURITY.md](SECURITY.md).

### Overview

The codebase is about 2,800 lines in total, about 1,200 of them C++ server logic. It builds as a single Windows executable and has no build system: the README gives a single `g++` command.

```
main.cpp ──► runServer(port)                         server.cpp (~1,200 lines)
                │
                ├─ load users.txt → g_users (global map)
                ├─ SSL_CTX from ./cert.pem, ./key.pem
                ├─ socket/bind 127.0.0.1:port (IPv4, hard-coded)
                └─ accept loop (main thread)
                      ├─ ::accept()                    blocking
                      ├─ SSL_accept()                  blocking, ON THE ACCEPT THREAD
                      └─ std::thread(handleClient).detach()   one thread per connection, unbounded
                                │
                                └─ handleClient → handleRequest
                                      ├─ SSL_read loop until \r\n\r\n + Content-Length (cap 64 KiB)
                                      ├─ ad-hoc parse: method, path, headers (case-sensitive)
                                      ├─ if/else route chain (~12 routes)
                                      └─ sendResponse(): one SSL_write, always Connection: close
```

### Modules

| File | Responsibility |
|---|---|
| `main.cpp` | Prompts on stdin for a port, then calls `runServer`. |
| `server.cpp` | Everything else: globals, TLS setup, accept loop, request reading, HTTP parsing, routing, auth/sessions, password hashing, per-user file serving, Festivo API client (WinHTTP), JSON building. |
| `server.h` | Declares `runServer(port)`. |
| `pages_{login,dashboard,holiday}.cpp/.h` | Return full HTML pages, inline CSS and JS included, as raw string literals. |
| `login.html`, `dashboard.html`, `holiday.html` | **Stale copies.** The server never reads these files, and their content no longer matches the embedded pages. |
| `test_holiday_api.py` | A manual script that checks the Festivo key and the local `/holiday/next` endpoint. Not an automated test. |
| `users.txt` | Credentials, auto-migrated to PBKDF2 hashes at startup. |
| `rsp_headers.txt` | A captured response, left over from debugging. |

### Routes

| Method | Path | Auth | Behavior |
|---|---|---|---|
| GET | `/`, `/login` | – | Login page, or a redirect to `/dashboard` if a session exists |
| POST | `/login` | – | Verifies the form credentials and sets the `session_token` cookie |
| GET | `/logout` | – | Deletes the session and clears the cookie |
| GET | `/dashboard`, `/holiday` | session | HTML pages |
| GET | `/session` | session | JSON listing of `user_data/<user>/` |
| GET | `/files/<path>`, `/download/<path>` | session | Serves a file from the user's folder (inline or as an attachment) |
| GET/POST | `/holiday/key` | session | Reads or saves the user's Festivo API key (stored as plaintext on disk) |
| GET | `/holiday/next` | session | Queries Festivo for archival years 2021–2025 and returns the next holiday |

### Current capabilities

- TLS termination via OpenSSL, with the cert and key read from the working directory.
- Concurrent clients, using one OS thread per connection.
- Cookie-based sessions: 256-bit CSPRNG tokens, HttpOnly/Secure/SameSite=Lax, 8-hour expiry, guarded by a mutex.
- Salted PBKDF2-SHA256 password storage.
- Per-user file browsing and download, with a path-containment check (`weakly_canonical` prefix comparison).
- An outbound HTTPS client (WinHTTP) for one third-party API.

### Missing capabilities

| Area | Missing |
|---|---|
| Build | CMake, Linux build, CI, Docker, tests. `#pragma comment(lib…)` only works with MSVC, and the README's `g++` command links MSVC `.lib` files, so it likely doesn't work as written. |
| Networking | Non-blocking I/O, event loop, timeouts, connection limits, IPv6, a configurable bind address, keep-alive. |
| Concurrency | Thread pool, bounded queue, backpressure, clean shutdown (detached threads outlive `SSL_CTX_free`/`WSACleanup`). |
| HTTP | A real parser: case-insensitive headers, chunked encoding, request-line and version validation, header and size limits, correct HEAD behavior, PUT/DELETE/OPTIONS, 413/414/431 responses, partial-write handling. |
| Routing | Any reusable API. Routes are a hand-written if/else chain with the request-close boilerplate copied into each branch. |
| Static files | Streaming (whole files are buffered in memory several times over), Range/206, ETag, Last-Modified, 304, Cache-Control. |
| Observability | Logging beyond `std::cout`, metrics, request IDs. |
| Config | Port comes from stdin. Bind address, cert paths, limits and directories are all hard-coded. |

### Performance bottlenecks

These are found by reading the code, not by measuring. No benchmarks exist yet.

1. **The TLS handshake runs on the accept thread.** One slow or stalled client blocks every new connection.
2. **Thread per connection, unbounded.** Each connection costs about 1 MB of stack reservation plus a context switch, and there's no upper limit.
3. **No keep-alive.** Every request pays for a TCP and TLS handshake.
4. **Whole-file buffering.** `sendFile` reads the file into an `ostringstream`, copies it into a `std::string` body, then copies it again into the response string, so memory is about 3× the file size. Lengths go through `int` casts, so files over 2 GB break.
5. **Each response goes out in a single `SSL_write`,** with no check for short writes.
6. **Every authenticated request sweeps the whole session table** while holding the global mutex. That's fine at hobby scale and O(n) under contention.
7. **`/holiday/next` makes up to 5 sequential blocking upstream HTTPS calls on a request thread,** with no caching.

### Code-quality notes

- `server.cpp` mixes about eight responsibilities, so none of them can be unit-tested.
- There's dead code: `getClientIP`, `sendStaticFile`, `userFolderName`, and the root `.html` files.
- The JSON is built by hand with `ostringstream`, and the upstream JSON is parsed by hand with brace counting.
- The two copies of the URL-decode logic disagree with the spec: they decode `+` as a space inside paths and turn invalid `%XY` into `\0`.
