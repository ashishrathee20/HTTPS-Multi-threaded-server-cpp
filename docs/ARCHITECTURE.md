# Architecture

This document has two parts:

1. **Current architecture.** What the code in this repository does today, as audited on 2026-11-29.
2. **Target architecture.** The design the project is moving toward, and why each major decision was made.

The [roadmap](ROADMAP.md) describes how we get from one to the other. The [security audit](SECURITY.md) lists every vulnerability found.

---

## Part 1: Current architecture (as audited)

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

---

## Part 2: Target architecture

### Design goals, in priority order

1. **Correct and safe.** Strict HTTP framing, bounded resources, no undefined behavior, no data races.
2. **Testable.** Every layer can be unit-tested without sockets, and the parser and router are pure.
3. **Portable.** Linux and Windows code lives only in `networking/platform/*`.
4. **Fast enough to measure honestly.** Optimizations happen only after the benchmarks exist.

### Concurrency model: event loop + worker pool (reactor)

```
                 ┌──────────────────────────── I/O threads (N, default = cores, small) ─────────────┐
 listen socket → │ EventLoop: epoll (Linux) / WSAPoll → IOCP later (Windows)                        │
                 │   accept → Connection { socket, TLS session, read buffer, parser, write queue }  │
                 │   readable  → TLS decrypt → incremental HttpParser.feed()                        │
                 │   request complete → submit(job) ─────────────┐                                  │
                 │   writable  → drain write queue (partial-write safe, TLS encrypt)                │
                 │   timers    → idle / header / body timeouts                                      │
                 └───────────────────────────────────────────────┼──────────────────────────────────┘
                                                                 ▼
                 ┌──────────────── Worker pool (fixed M, bounded MPMC queue) ──────────────────────┐
                 │  Middleware chain → Router → Handler(Request const&, Response&)                  │
                 │  Response posted back to the owning loop (loop.post(), wakeup via eventfd/pipe)  │
                 │  Queue full → loop answers 503 + Retry-After directly (backpressure)             │
                 └─────────────────────────────────────────────────────────────────────────────────┘
```

**Why this model:**

- **The event loop never blocks.** Reads, writes, handshakes and timeouts are all non-blocking, so slow clients cost a buffer, not a thread. That closes the slowloris problem by design.
- **User handlers may block.** Handlers can do file I/O, call upstream APIs, or hash passwords. Running them on a bounded pool keeps that work off the loop and caps total threads at N + M.
- **Thread-per-connection stays available** as a selectable mode (`concurrency.model = "thread_pool"`), so Phase 13 can benchmark both architectures with the same HTTP stack.

### TLS: memory-BIO design

OpenSSL reads from and writes to a pair of **memory BIOs**, not the socket. The connection moves ciphertext between the socket and the BIOs.

**Why:** IOCP is completion-based. It hands you filled buffers, so OpenSSL can't own the file descriptor there. Using memory BIOs on every platform gives one TLS state machine for epoll, WSAPoll and IOCP, and makes it testable without sockets. The cost is one extra memcpy per record, which is acceptable and will be measured.

Configuration: TLS 1.2 minimum, 1.3 preferred, server cipher preference, no compression or renegotiation, `SSL_CTX_check_private_key` at startup, and cert paths from config.

### HTTP/1.1 engine

- **An incremental, hand-written state machine** (`http/Parser`). It's fed arbitrary byte slices and never assumes one `recv` holds a whole request. It allocates no memory beyond the request object, and it's built and fuzzed in isolation.
- **Strict framing to prevent request smuggling.** The parser rejects:
  - both `Content-Length` and `Transfer-Encoding` in one request,
  - multiple or differing `Content-Length` values,
  - any `Transfer-Encoding` other than a final `chunked`,
  - obs-fold, whitespace before the colon, bare LF in the request line, and non-token header names.

  Each case gets a specific 400, 413, 414, 431 or 501 response, and the connection closes after any framing error.
- **Keep-alive by default on HTTP/1.1,** with `Connection: close` honored and pipelined requests processed in order.
- **HEAD** shares the GET handlers, and the body is suppressed when the response is serialized.

### Routing and middleware

```cpp
Server server(config);
server.use(middleware::requestLogger());
server.use(middleware::cors({.allowOrigins = {"https://example.com"}}));
server.get("/api/users/:id", [](const Request& req, Response& res) {
    res.json({{"id", req.param("id")}});
});
server.serveStatic("/static", "./public");
server.run();
```

- **The router is a segment trie** supporting static segments, `:param` and a trailing `*wildcard`. If a path matches but the method doesn't, the router answers 405 with an `Allow` header. If nothing matches, it answers 404. Both responses can be overridden.
- **Middleware is a chain of `(req, res, next)`,** with no inheritance hierarchy.
- **The existing login, dashboard, file browser and holiday app becomes `examples/fileshare_app/`,** built on this public API. Nothing is lost: it turns into the flagship example and an integration test target.

### Module layout

| Module | Contents |
|---|---|
| `core/` | `Server` facade, `Config` (file + CLI), lifecycle and shutdown |
| `networking/` | `Socket` (RAII handle), `Acceptor`, `EventLoop` interface, `Connection`, plus `platform/{epoll,wsapoll,iocp}` |
| `concurrency/` | `ThreadPool`, `BoundedQueue<T>`, cancellation token |
| `http/` | `Parser`, `Request`, `Response`, `Headers` (case-insensitive), `StatusCode`, `Mime`, URL/query decoding, chunked encoder |
| `security/` | `TlsContext`, `TlsSession` (memory BIO), `PasswordHasher`, `RateLimiter` (token bucket), `PathGuard` |
| `routing/` | `Router` (trie), route params |
| `middleware/` | logger, CORS, auth, security headers, rate limit |
| `filesystem/` | `StaticFileHandler`: Range, ETag, conditional GET, streaming, sendfile/TransmitFile |
| `cache/` | `LruCache<K,V>`: sharded, TTL, byte budget, hit/miss counters |
| `monitoring/` | structured logger, `Metrics` registry, Prometheus `/metrics` |
| `utils/` | string helpers, time, small JSON writer |

Dependencies: OpenSSL, GoogleTest and Google Benchmark (pinned with CMake `FetchContent`), and nothing else. JSON output uses a small purpose-built writer, which avoids adding a dependency for something that only needs to serialize.
