# Roadmap

Each phase ends with:

- a clean build on Linux (GCC and Clang) and Windows (MSVC),
- passing tests, including the sanitizer jobs where relevant,
- an updated version of this file.

A feature is ticked only when it's implemented **and** tested.

Status key: ☐ not started · ◐ in progress · ☑ done and tested

---

## Phase 0: Pre-audit hardening ◐

The critical fixes to the original server are applied (listed as F1–F10 in [SECURITY.md](SECURITY.md)). They **compile without errors** under the MinGW-w64 cross-compiler (`-fsyntax-only`, using OpenSSL 3.5 headers). They have **not been run yet**: that needs a Windows build with OpenSSL, which the `msvc` CI job provides once the repository is on GitHub.

## Phase 1: Audit ☑

- ☑ [ARCHITECTURE.md](ARCHITECTURE.md) (current and target design)
- ☑ [SECURITY.md](SECURITY.md) (findings S1–S15)
- ☑ This roadmap

## Phase 2: Build system and skeleton ◐

- ☑ CMake (C++20), presets: `debug`, `release`, `asan-ubsan`, `tsan`, `msvc`. All four Linux presets build with `-Werror` and pass tests on GCC 15.2; Clang 21 debug is also green.
- ☑ GoogleTest pinned via `FetchContent`. Google Benchmark is deferred to Phase 13, when there is something to benchmark.
- ☑ `include/hs/<module>/` + `src/<module>/` layout. Module folders are created as each module lands, never as empty placeholders.
- ☑ First real module: `hs/utils/strings` (ASCII case folding, OWS trimming, RFC 9110 token check, strict percent-decoding). These are building blocks for the Phase 5 parser, covered by 14 unit tests.
- ☑ `.clang-format`, `.clang-tidy`, warnings-as-errors switch (`HS_WARNINGS_AS_ERRORS`)
- ☑ `scripts/gen-dev-cert.sh` (ECDSA P-256, SAN for localhost/127.0.0.1/::1, refuses to overwrite)
- ◐ Legacy server moved to `legacy/` as the `legacy_server` target (Windows only). Compiles with MinGW; MSVC build is unverified until CI runs.
- ◐ GitHub Actions: GCC/Clang × debug/release/asan-ubsan, Clang tsan, MSVC, clang-format check. Written, but **not yet run**, because the repository isn't on GitHub yet.

## Phase 3: Core networking ☑ (Linux + Windows)

Verified:
- **Linux**, GCC 15.2 and Clang 21: 60 tests pass under debug, release, ASan+UBSan and TSan, including 5× repeated parallel runs under each sanitizer.
- **Windows 11**, natively: the same 60 tests, cross-compiled with MinGW-w64 GCC (`mingw-cross` preset) and run on the host via WSL interop, in 3 full passes. The MSVC build of the networking code is still unverified until the CI job runs.

- ☑ RAII move-only `Socket`: non-blocking, close-on-exec, IPv4/IPv6 (dual-stack `::`), configurable bind address and port, port 0 → ephemeral
- ☑ `EventLoop`: level-triggered epoll + eventfd wakeup; thread-safe `post`/`dispatch`/`stop`; one-shot timers (ordered map, O(log n)); events matched by registration id, so descriptor reuse can't misroute them; exceptions in callbacks are contained
- ☑ `Connection`: buffered non-blocking I/O with partial-write handling, bounded reads per event (fairness), output backpressure with hysteresis, input limit, lazy idle timer, lingering close (so close() with unread input can't RST away unsent response bytes)
- ☑ `TcpServer`: N I/O threads, acceptor hands connections out round-robin; global connection limit; EMFILE handled with a reserved spare descriptor (no busy loop)
- ☑ Graceful shutdown: stop accepting → drain pending output → force-close after a timeout → join threads; idempotent; destructor-safe
- ☑ Tests: echo, 1-byte fragmentation, partial-message buffering, 16 MiB slow reader, 64 concurrent clients × 20 round trips, backpressure bound (mutation-checked: fails if pausing is disabled), connection limit, idle timeout, activity keep-alive, input limit, client RST, half-close, graceful drain of 32 MiB, forced drain timeout, start/stop edge cases, IPv6, churn + stop-under-load stress
- ☑ `examples/echo_server`: graceful Ctrl+C via `sigwait` (Linux) / `SetConsoleCtrlHandler` (Windows). Echo verified on both; the Windows Ctrl+C path hasn't been exercised by hand yet.
- ☑ **Windows backend**: WSAPoll + self-connected UDP wake socket, `SO_EXCLUSIVEADDRUSE` (prevents port hijacking), non-inheritable handles, a `winsock` error category mapping WSA codes to portable `std::errc`. Bugs found on real Windows and fixed:
  - wake socket created without `WSA_FLAG_OVERLAPPED` → a synchronous handle, so a cross-thread `send()` blocked behind the in-progress `WSAPoll()` and the loop could never be woken (isolated with a standalone probe);
  - a socket closed while registered made WSAPoll fail the whole wait (`WSAENOTSOCK`) and killed the loop; now dropped and reported like epoll does. Covered by `SocketClosedWhileWatchedDoesNotKillTheLoop`: removing *both* recovery paths makes it crash 3/3.
  - Scalability: WSAPoll is O(n) per wait. Fine for thousands of connections; IOCP remains the stretch backend.
- ☐ Per-IP connection limit, moved to Phase 9 with rate limiting
- ☐ Handshake / header / body timeouts belong to the protocol layers: Phases 5 and 8 build them on these timers
- Design note: a timer wheel was planned. The ordered-map timers are O(log n) per operation, and the idle timer is re-armed lazily (one timer per connection, not one per I/O event). A wheel will replace it only if Phase 13 profiling shows timers matter.

## Phase 4: Concurrency ☑ (Linux + Windows)

Verified: 95 tests (35 new) pass under debug, release, ASan+UBSan and TSan on GCC 15.2 and Clang 21, including 5× repeated parallel runs under each sanitizer; and natively on Windows 11 (MinGW-w64), 3 full passes. clang-tidy: 0 findings.

- ☑ `BoundedQueue<T>`: mutex + two condition variables; non-blocking `tryPush` (Ok / Full / Closed) and blocking `push`; `close()` lets consumers drain, then returns `nullopt`; a failed push never consumes its argument
- ☑ `ThreadPool`: fixed size, `trySubmit` (never blocks: for I/O threads) and blocking `submit`; exceptions contained and counted per task; `shutdown(Finish | Discard)`, idempotent, safe from several threads, throws instead of deadlocking when called from its own worker
- ☑ Loop ↔ worker hand-off: a worker replies with `Connection::send`, which posts to the connection's loop (the existing eventfd / UDP wakeup). New thread-safe `Connection::isClosed()` so a worker can skip work for a client that's gone. (TSan caught a test reading the loop-only `isOpen()` from a worker; that's what prompted it.)
- ☑ Load shedding: a full queue is reported at once (`QueueFull`), never queued without bound. Tested end to end over TCP. The HTTP **503 + `Retry-After`** response itself lands with the HTTP layer in Phase 5.
- ☑ Counters: pool `queued`, `busy`, `completed`, `failed`, `rejected`, `discarded`; server `accepted`, `rejected`, `active`. Phase 11 exports them.
- ☑ Tests: FIFO, capacity, move-only values, close/wake semantics for producers and consumers, MPMC exactly-once delivery; pool parallelism, saturation, discard releasing captures, shutdown races; over TCP: the loop keeps answering while every worker is blocked, saturation → immediate "busy", reply to a closed connection dropped safely, shutdown order. Stress (TSan): 8 producers × 20k submissions with exact accounting, shutdown racing producers (both modes, 20 rounds each), tasks spawning tasks during shutdown.
- ☑ Mutation-checked: removing the capacity check fails 5 tests; not waking producers on `close()`, or consumers ignoring `closed`, makes the tests hang (caught by the 120 s ctest timeout).
- Lifetime rule (documented in `thread_pool.hpp`, tested): construct the pool before the `TcpServer`, shut it down before stopping the server.
- ☐ Alternative blocking thread-per-connection model: moved to Phase 13. It only exists to be benchmarked against the event loop, so it's built alongside the benchmarks.

## Phase 5: HTTP/1.1 engine ☐

- ☐ Incremental parser with the strict framing rules in [ARCHITECTURE.md](ARCHITECTURE.md#http11-engine)
- ☐ Case-insensitive `Headers`, query parsing, strict percent-decoding
- ☐ Content-Length and chunked decoding; chunked encoding for streamed responses
- ☐ Keep-alive, pipelining, `Connection: close`, HEAD
- ☐ GET, POST, PUT, DELETE, HEAD, OPTIONS
- ☐ Limits → 400, 413, 414, 431, 501, 505
- ☐ Parser unit tests (≥ 1 per rule), byte-at-a-time feeding tests, smuggling corpus, libFuzzer target (Clang)

## Phase 6: Routing, middleware, example-app migration ☐

- ☐ Trie router: `:param`, `*wildcard`, 404/405 with `Allow`, custom error handlers
- ☐ Middleware chain: logger, CORS, auth (session cookie), security headers
- ☐ `Response::json()` with a small JSON writer
- ☐ Port the login, dashboard, files and holiday features to `examples/fileshare_app` on the new API, fixing S5, S6, S9, S10 and S14
- ☐ Retire `legacy_server` only after the example app reaches feature parity (requires owner approval)

## Phase 7: Static files ☐

- ☐ `PathGuard` (canonical prefix check, NUL/dotfile rejection, symlink policy)
- ☐ Streaming in fixed chunks; `sendfile` (Linux, plaintext), `TransmitFile` (Windows, plaintext)
- ☐ Range / 206 / 416, multi-range → 200 full body (documented)
- ☐ ETag (size + mtime), Last-Modified, `If-None-Match` / `If-Modified-Since` → 304, Cache-Control
- ☐ Optional directory listing (HTML-escaped)
- ☐ Security tests: traversal corpus (encoded, double-encoded, backslash, UNC, symlink escape)

## Phase 8: TLS ☐

- ☐ `TlsContext` (TLS 1.2+, secure defaults, `check_private_key`, config paths)
- ☐ `TlsSession` on memory BIOs; non-blocking handshake on the loop
- ☐ `scripts/gen-dev-cert.sh`
- ☐ Tests: valid handshake against a generated CA, TLS 1.0/1.1 rejected, wrong-key cert rejected at startup, handshake timeout

## Phase 9: Security hardening ☐

- ☐ Token-bucket rate limiter (per IP), auth-specific limits (fixes S3), dummy-hash verification (fixes S7)
- ☐ Security-headers middleware (fixes S8)
- ☐ `tests/security/`: slowloris, header flood, oversized body, connection flood, smuggling

## Phase 10: Cache ☐

- ☐ Sharded `LruCache` with TTL, byte budget, invalidation on mtime change, hit/miss counters
- ☐ Used for small static files. Turned on only if Phase 13 benchmarks show a win.

## Phase 11: Monitoring ☐

- ☐ Structured logger (JSON lines or logfmt, with levels, timestamps and request IDs); async sink
- ☐ Metrics registry → `GET /metrics` in Prometheus text format (connections, requests by status, latency histogram, queue depth, cache hit rate)
- ☐ Redaction rules (see [SECURITY.md](SECURITY.md))

## Phase 12: Test consolidation ☐

- ☐ Coverage report; fill gaps across unit, integration, stress and security tests
- ☐ ASan, UBSan and TSan runs green in CI; Valgrind job on Linux

## Phase 13: Benchmarks ☐

- ☐ `benchmarks/` with Google Benchmark micro-benchmarks (parser, router, cache)
- ☐ `scripts/bench.sh` running `wrk` / `hey`, which records the environment (CPU, kernel, compiler, flags) and raw output
- ☐ Blocking thread-per-connection server model (bounded), built only as the comparison baseline
- ☐ Event-loop vs thread-pool comparison at 1, 2, 4 and 8 workers; nginx baseline using the same file set
- ☐ [BENCHMARKS.md](BENCHMARKS.md) with measured numbers only, plus the commands to reproduce them

## Phase 14: Packaging ☐

- ☐ Multi-stage Dockerfile (non-root, distroless or slim runtime)
- ☐ `config/server.example.toml` and a CLI reference
- ☐ Release workflow

## Phase 15: Examples ☐

basic_http, https, static_site, json_api, file_download, concurrent_clients, middleware, metrics. Each one is built and smoke-run in CI.

## Phase 16: Documentation ☐

README (overview, diagram, quick start, configuration, benchmarks, limitations), API.md, BENCHMARKS.md, CONTRIBUTING.md.

---

## Explicit non-goals and stretch items

- **IOCP backend.** This is a stretch goal after Phase 13. WSAPoll gives correct Windows support first. The memory-BIO TLS design (see [ARCHITECTURE.md](ARCHITECTURE.md#tls-memory-bio-design)) keeps IOCP possible without touching TLS.
- **HTTP/2 and HTTP/3.** Out of scope.
- **Exhaustive RFC 9112 compliance.** Not claimed. The README will list exactly which behaviors are tested.
