# Roadmap

**Status (2026-11-30): all 16 phases are done.** That covers 413 tests, the sanitizer and Valgrind runs, native Windows runs, and a measured benchmark against nginx. The [README](../README.md) summarises the result, and the follow-ups that were measured but not done are listed under Phase 13 and in [Limitations](../README.md#limitations).

Each phase ended with:

- a clean `-Werror` build on Linux (GCC and Clang), and the Windows build (MinGW cross-compiled, tests run natively on Windows). Since publishing, GitHub Actions also builds and tests every push, including with MSVC,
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
- ◐ GitHub Actions: GCC/Clang × debug/release/asan-ubsan, Clang tsan, MSVC, clang-format check. Running and green since the repository was published (see [the first CI runs](#after-phase-16-publishing-and-the-first-ci-runs)).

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

## Phase 5: HTTP/1.1 engine ☑ (Linux + Windows)

Verified: 175 tests (80 new) pass under debug, release, ASan+UBSan and TSan on GCC 15.2 and Clang 21, including 5× repeated parallel runs under each sanitizer; natively on Windows 11 (MinGW-w64), 3 full passes; clang-tidy 0 findings. Also exercised with real `curl` (GET, HEAD, POST with `Expect: 100-continue`, chunked upload, keep-alive reuse, HTTP/1.0, 100 parallel requests).

- ☑ `hs::http::Parser`: incremental state machine, fed arbitrary byte slices, consumes only complete units, stops at the end of each request (pipelining). Strict framing rules from [ARCHITECTURE.md](ARCHITECTURE.md#http11-engine), each with a specific status: 400, 413, 414, 431, 501, 505. Trailers are syntax- and limit-checked, then discarded (never merged into headers).
- ☑ `Headers` (ordered, case-insensitive, token-list search), `Request` (raw and decoded path, query), `parseQuery`, strict percent-decoding
- ☑ Content-Length and chunked request bodies. Chunked *encoding* of streamed responses moves to Phase 7, where the streaming-response API is needed for large files.
- ☑ `Response` + `serialize`: the server owns framing (`Content-Length`, `Connection`; handlers can't set them), header names/values validated so handlers can't inject headers, HEAD keeps the GET's Content-Length but sends no body, no body for 1xx/204/304, locale-independent `Date`
- ☑ `HttpServer`: keep-alive (HTTP/1.1 default, HTTP/1.0 opt-in), `Connection: close`, pipelining handled one request at a time per connection so responses stay in order, `Expect: 100-continue` (417 for others), `OPTIONS *`, 501 for unimplemented methods (incl. CONNECT/TRACE), 500 without exception text, header timeout + body timeout → 408 (absolute deadlines: drip-feeding doesn't extend them), optional worker pool with 503 + `Retry-After`, graceful stop that delivers in-flight responses
- ☑ `Connection::pauseReading/resumeReading`: application flow control; buffered input is re-offered after a pause or after output backpressure clears. A client that pipelines without reading can't make the server produce unbounded output (tested: 200 × 256 KiB requests, server stops after a handful until the client reads).
- ☑ Tests: parser unit tests (each rule at least once, every case parsed whole *and* byte-at-a-time with identical results, every split point of a chunked request), request-smuggling corpus (`ParserSmuggling.*`), serializer and header-injection tests, 30 end-to-end server tests over raw sockets.
- ☑ libFuzzer target `fuzz/http_parser_fuzzer` (Clang): differential, every input parsed in one feed, byte by byte, and split at a fuzzer-chosen point; all three must agree. 2.5M executions in 3 min, no findings. Seed corpus in `fuzz/corpus/http_parser`.
- ☑ Mutation-checked: an incremental-only bug (CR accepted before its LF at a chunk end) fails 4 tests *and* is found by the fuzzer; removing the CL+TE check, the duplicate-CL check or the header-count limit each fails tests; disabling output backpressure or post-backpressure redelivery each fails the pipelining test.
- ☑ `examples/http_hello`
- Not claimed: full RFC 9112 compliance. What *is* tested is listed above and in the test names.

## Phase 6: Routing and middleware ☑ (Linux + Windows)

Verified: 218 tests (43 new) across the same Linux matrix and natively on Windows; clang-tidy 0 findings. Exercised with curl through `examples/http_hello`.

- ☑ `hs::routing::Router`: segment trie with static segments, `:param` and trailing `*wildcard`; priority static > param > wildcard with backtracking; the first match that accepts the method wins. Matching decodes each segment separately, so `%2F` stays inside a parameter instead of creating a path segment.
- ☑ 404, 405 with an `Allow` header built from every matching pattern, HEAD falls back to GET, automatic OPTIONS (204 + `Allow`); custom not-found / method-not-allowed / error handlers (the error handler gets a fresh response, never a half-built one)
- ☑ Registration errors are exceptions: malformed patterns, wildcard not last, duplicate routes, conflicting parameter names at the same position
- ☑ Middleware chain `(req, res, next)`: ordered, can short-circuit, can annotate the request (`req.setAttribute`), wraps 404s too; calling `next()` twice is an error
- ☑ Built-in middleware: `securityHeaders` (nosniff, CSP, frame denial, Referrer-Policy, COOP, opt-in HSTS; never overrides a handler's header; addresses S8 in the new engine), `cors` (exact-origin or `*`, preflight handling, `Vary: Origin`, refuses credentials with `*`), `requestLogger` (logfmt; raw path only: never the query string, headers or body)
- ☑ `utils::JsonWriter` + `Response::setJson`: RFC 8259 escaping, safe inside `<script>` (escapes `<`, `>`, `&`, U+2028/9), invalid UTF-8 → U+FFFD, shortest round-trip doubles, NaN/inf and structural misuse rejected
- ☑ Handlers receive a mutable `Request&` (route params, attributes); handlers written against `const Request&` still work
- ☑ Mutation-checked: static-loses-to-param, no backtracking, params not exposed, no HEAD fallback, CORS always `*`, security headers overriding the handler, logging the query string: each fails tests
- Found by the new tests: a dangling `std::string_view` in the router (a `?:` mixing `"/"` and `std::string` produced a temporary). Short paths passed by luck; longer ones decoded garbage.
- ☐ **Moved:** porting the login / file-browser / holiday app to `examples/fileshare_app` (fixing S5, S6, S9, S10, S14) now follows Phase 8. It is a login system, and the new engine has no TLS until then; porting it earlier would mean passwords and session cookies over plain HTTP.
- ☐ Retire `legacy_server` only after the example app reaches feature parity (requires owner approval)

## Phase 7: Static files ☑ (Linux + Windows)

Verified: 275 tests (57 new) across the Linux matrix and natively on Windows; clang-tidy 0 findings. Exercised with curl through `http_hello <port> 0 <dir>`, including `curl -C -` resuming a download via Range.

- ☑ Streamed responses: `BodySource` (known length → Content-Length; unknown → chunked on HTTP/1.1, close-delimited on HTTP/1.0). The server stays at most 256 KiB ahead of the client, refilled through a new `Connection` `onOutputDrained` notification, so a 64 MiB body to a stalled client costs a window, not 64 MiB (tested). A source that throws or ends early cuts the connection, the only honest signal once the status line is out. Pipelined requests wait behind a stream.
- ☑ `security::PathGuard`, three independent layers: syntax (dot segments, empty segments, NUL/control characters, `\`, `:`, Windows-invalid characters, trailing dot/space, device names like `CON`/`nul.txt`, dotfiles), filesystem walk (symlinks refused unless enabled), and canonical containment (component-wise, so `/srv/www-evil` is not inside `/srv/www`) with the syntax rules re-applied to the *real* names (catches Windows 8.3 short names and symlinks to dotfiles). UTF-8 paths converted explicitly, not through the Windows ANSI code page.
- ☑ `filesystem::staticFiles`: MIME types, strong ETag (mtime+size) and Last-Modified, If-None-Match / If-Modified-Since → 304 (INM precedence, future dates ignored), single Range → 206, 416 with `Content-Range: bytes */size`, If-Range (strong match), Accept-Ranges, Cache-Control, index file, 301 to add a directory's trailing slash, optional HTML-escaped directory listing that only shows fetchable entries. Refused and missing paths are the same 404.
- ☑ Tests: a 27-entry traversal corpus at the guard, 17 raw request targets over the wire (encoded, double-encoded, backslash, NUL, ADS, drive letters) asserting the secret outside the root never appears; symlink escape tests (skipped where the OS forbids creating symlinks); conditional/range logic; a 20 MiB file streamed intact; streaming tests in inline and worker modes.
- ☑ Mutation-checked: dotfiles allowed, symlinks followed by default, backslash allowed, device names allowed, If-Modified-Since overriding If-None-Match, If-Range ignored, unescaped listing, unclipped ranges, and streaming without a window are each caught. Removing any *one* traversal layer is survived because the other two still stop every attack in the corpus; removing the backups too is caught. That redundancy is intended.
- ☐ **Moved to Phase 13:** `sendfile` / `TransmitFile`. They are speed optimizations (no optimizations before benchmarks), can't be used once TLS is on, and `TransmitFile` needs overlapped I/O, which fits the IOCP backend rather than WSAPoll.
- Not supported (documented): multiple byte ranges (answered with the full body, which RFC 9110 allows); obsolete RFC 850 / asctime dates in conditional headers (ignored, so the client gets a full response).
- Limitation (documented in `path_guard.hpp`): check-then-open isn't atomic; don't serve a tree that untrusted users can write to.

## Phase 8: TLS ☑ (Linux + Windows)

Verified: 289 tests (14 new TLS tests) across the Linux matrix, and natively on Windows with OpenSSL 3.5.5 cross-built for MinGW (all 14 TLS tests pass there too); clang-tidy 0 findings. Exercised with curl and `openssl s_client` through `http_hello 8443 0 - cert.pem key.pem`: TLS 1.3, ALPN `http/1.1`, `X25519MLKEM768` key exchange (OpenSSL 3.5's hybrid post-quantum default), certificate verification OK.

- ☑ `net::StreamTransform`: a transport-agnostic byte transform inside `Connection` (no OpenSSL in the networking layer). The protocol layer stays plaintext; the HTTP engine needed no changes. Handshake timeout (absolute: trickling handshake bytes doesn't extend it); orderly close sends TLS close_notify before FIN; protocol errors flush the alert and close.
- ☑ `security::TlsContext` / `TlsSession` on OpenSSL memory BIOs: TLS 1.2 minimum (optional TLS 1.3-only), ECDHE + AEAD suites only (Mozilla intermediate), server cipher preference, no compression, no renegotiation, `SSL_MODE_RELEASE_BUFFERS`, ALPN `http/1.1`, certificate/key mismatch refused at startup with OpenSSL's reason, UTF-8-safe file paths
- ☑ Optional dependency: `HS_ENABLE_TLS` (default ON); without OpenSSL the server builds plain-HTTP only. MinGW: OpenSSL 3.5.5 from the official tarball (SHA-256 verified), configured `no-shared no-quic` (Ubuntu's MinGW headers lack a Windows constant the QUIC code uses).
- ☑ Tests (`hs_tls_tests`): certificates generated at runtime (CA + server cert with SAN; no private keys in the repo); the client verifies chain and hostname, with negative controls (wrong hostname, untrusted CA) proving it; TLS 1.3 + ALPN, TLS 1.2 allowed, TLS 1.0/1.1 refused by the server, TLS 1.3-only mode, keep-alive + pipelining + a 6 MiB body, worker pool, close_notify on `Connection: close`, 16 concurrent clients, plaintext HTTP on the TLS port gets no HTTP response, silent and trickling clients dropped by the handshake timeout, garbage records close only that connection
- ☑ Mutation-checked: no handshake timer, no close_notify, TLS errors ignored, no ALPN, TLS 1.3-only ignored: each caught. Lowering the minimum to TLS 1.0 alone is survived because OpenSSL's default security level independently refuses TLS < 1.2; lowering that too is caught.
- ☑ `examples/http_hello` serves HTTPS given a certificate and key, and sends HSTS only then
- ☑ ThreadSanitizer investigation: the parallel TSan runs reported a race inside the system libcrypto (two I/O threads, each with its own session). To decide rather than guess, OpenSSL 3.5.5 was rebuilt with `-fsanitize=thread` and linked statically: the concurrent TLS test then ran 24 times in parallel, plus the whole TLS suite 5 times, with zero reports. So it was a false positive (TSan can't see the atomics inside an uninstrumented libcrypto). `tests/tsan.supp` suppresses only reports originating inside libcrypto/libssl; a race planted in this project's TLS code is still reported with the suppressions active (checked).
- ☑ Build fixes found on the way: a static OpenSSL needs `Threads` and `ZLIB` found before `find_package(OpenSSL)`; the streaming pacing test read 64 MiB under a 20 s limit, too tight for TSan on a loaded machine (now 24 MiB, still 3x the asserted bound, and 60 s).
- Not done: client-certificate authentication (mTLS), OCSP stapling, SNI-based multiple certificates, certificate hot-reload. Listed for later; none is needed for the example app.

## Phase 8b: Example-app migration ☑ (Linux + Windows)

Verified: 331 tests (42 new) across the Linux matrix and natively on Windows; clang-tidy 0 findings. Run for real over HTTPS with curl: login with the form token, file view and download, key save, logout, and a live call to `api.getfestivo.com` (its public certificate verified through the system trust store; the fake key was rejected and reported as such).

**8b-1 (library):**
- ☑ `security::PasswordHasher`: PBKDF2-SHA256 in the legacy `users.txt` format (checked against a hash computed independently with Python), 600k iterations by default, re-hash on login when weaker, constant-time comparison, dummy verification for unknown users (S7)
- ☑ `utils::parseJson`: strict RFC 8259 reader with limits; round-trip fuzz target (5.4M executions, no findings)
- ☑ `client::httpsGet`: verified HTTPS client (system store incl. Windows ROOT, or a CA file), deadlines, size cap, strict framing. Three Windows/dual-stack bugs found and fixed on the way (refused `::1` retried until timeout; `BIO_connect` silently re-enabling blocking mode; refused non-blocking connects signalled through the error set on Windows).

**8b-2 (`examples/fileshare_app`):** the legacy login, per-user file browser and download, and holiday lookup, rebuilt on the router, middleware, static files and TLS, HTTPS only:
- ☑ Accounts: `users.txt` compatible with the legacy server; plaintext entries hashed on start (rewritten atomically, 0600)
- ☑ Sessions: `__Host-session` cookie (Secure, HttpOnly, SameSite=Lax), 256-bit tokens, absolute and idle expiry, new token at every login, logout by POST
- ☑ CSRF (S9): double-submit token on the login form, per-session token (header) on every other POST, plus an Origin check
- ☑ XSS (S5, S6): pages use `textContent` only; no inline scripts or styles, so the strict CSP applies; a user's own HTML/SVG is served with `Content-Security-Policy: sandbox`, so it can't run script on the app's origin
- ☑ Files: one `PathGuard` per request rooted at the user's folder (isolation, traversal, dotfiles, symlinks); RFC 6266 download names; streaming, ETag and Range inherited from Phase 7
- ☑ Festivo key (S10): accepted only in a POST body, stored in `secrets/` (outside anything served, 0600), never returned (only a hint), never accepted from a URL; S14: no raw upstream body is echoed; upstream status reported honestly (rejected key → 400, unreachable → 502)
- ☑ Tests (`hs_fileshare_tests`, 21): account upgrade and legacy hashes, login and CSRF, cookie attributes, CSP-compatible pages, isolation and a traversal corpus per user, sandboxed viewing, download names, logout, fresh sessions, idle expiry, key handling, holiday lookup with a fake upstream
- ☑ Mutation-checked: CSRF always passing, login token unchecked, Origin unchecked, logout keeping the session, files served from the shared root, no sandbox, full key returned, idle timeout ignored, plaintext kept: each caught
- ☑ Found by testing in a real browser (Chrome on Windows), after every automated test had passed: the login form was refused as cross-site. The cause was the `Referrer-Policy: no-referrer` default from Phase 6: under it, browsers send `Origin: null` on same-site *form* POSTs (Fetch spec), which the Origin check rejected. curl doesn't apply referrer policy, so no test saw it. Fixed by making `same-origin` the library default (other sites still get no referrer); a new test encodes the browser's behavior. Login refusals now also name the exact failed check, which is what made this diagnosable in one round trip.
- Not covered by an automated test: the timing equality of unknown-user logins (too noisy to assert); the code path is unit-tested
- ☐ Rate limiting logins (S3): Phase 9
- ☐ Retire `legacy_server`: the port is at feature parity, but retiring it is the owner's decision

## Phase 9: Security hardening ☑ (Linux + Windows)

Verified: 347 tests (15 new) across the Linux matrix and natively on Windows; clang-tidy 0 findings. Live check against the real app with default limits: five wrong passwords took ~90 ms each (PBKDF2), the sixth was refused in 3.7 ms with `429` and `Retry-After: 60`, so throttled attempts never reach the hash.

- ☑ `security::RateLimiter`: token bucket per key (burst + sustained rate), 16 independently locked shards, memory bounded by `maxKeys` (drops fully refilled buckets first, then the least recently used; never refuses a newcomer for lack of room, which would let an attacker cycling addresses lock everyone out), injectable clock
- ☑ `middleware::rateLimit`: `429 Too Many Requests` + `Retry-After`, keyed by client address by default
- ☑ `Request::remoteAddress` from the socket. `X-Forwarded-For` and similar headers are deliberately not trusted (any client can forge them). IPv4-mapped IPv6 addresses (`::ffff:1.2.3.4` from a dual-stack listener) are reduced to plain IPv4 so one client never counts as two.
- ☑ Per-address connection cap in `TcpServer` (`maxConnectionsPerIp`), moved here from Phase 3: one host can't take every slot; slots are released on close
- ☑ Sign-in throttling in `fileshare_app` (fixes S3): per address (burst 20, then 1 / 30 s) and per account (5, then 1 / min, cleared by a correct password), checked before any PBKDF2 work. Refilling buckets rather than hard lockouts bound how long an attacker can block a victim's account.
- ☑ Dummy-hash verification for unknown users (S7): done in Phase 8b. Security headers (S8): done in Phase 6; HSTS on in the HTTPS app.
- ☑ `tests/security/attacks_test.cpp`: connection flood from one address, request flood (429 + Retry-After), budget not reset by reconnecting, mapped-address normalization on a dual-stack listener. Slowloris, header floods, oversized bodies, smuggling and traversal are tested next to the code that stops them (`http_server_test`, `parser_test`, `static_files_test`, `tls_test`).
- ☑ Mutation-checked: limiter never refusing, per-address cap off, slots never released, mapped addresses not normalized, login throttle removed, success not clearing the account budget, newcomers refused when full: each caught.
- Not done: trusted-proxy configuration (honoring `X-Forwarded-For` only from listed proxies), and distributed rate limiting across several server processes. Both matter only behind a load balancer.

## Phase 10: Cache ☑ (Linux + Windows)

Verified: 359 tests (12 new) across the Linux matrix and natively on Windows; clang-tidy 0 findings.

- ☑ `cache::LruCache<K, V>` (header-only): sharded (independent locks), least-recently-used eviction bounded by **bytes** rather than entry count, optional TTL, hit / miss / eviction / expiration counters, injectable clock. An entry larger than a shard's budget is refused instead of flushing everything. O(1) get / put / evict (list + hash index).
- ☑ Opt-in small-file cache in `staticFiles` (`options.cache = makeFileCache()`, files up to 64 KiB by default): every hit is checked against the file's current size and modification time, so an edited file is never served stale; a file that changes while being read is neither cached nor served from memory. Hits stream from a shared buffer (no per-request copy); ranges, HEAD, ETag and 304 behave exactly as without the cache.
- ☑ Tests: eviction order, byte budget, oversized entries, replacement, TTL expiry, counters, concurrent readers/writers under TSan; static files: hit after the first request, an edited file of the *same size* (only the timestamp differs) served fresh, ranges and 304 from the cache, the size limit.
- ☑ Mutation-checked: serving a hit without the freshness check, evicting the most recent entry, not releasing bytes, ignoring the TTL, flushing the shard for an oversized entry, never consulting the cache: each caught.
- **Off by default.** The roadmap's rule stands: it is switched on only if the Phase 13 benchmarks show a win. The OS page cache already keeps hot files in memory, so the gain may be small.

## Phase 11: Monitoring ☑ (Linux + Windows)

Verified: 374 tests (15 new) across the Linux matrix and natively on Windows; clang-tidy 0 findings. Live with `http_hello`: request IDs on every response, `/metrics` showing real traffic, one access-log line per request, the query string never logged.

- ☑ `monitoring::Registry`: counters, gauges, histograms and labeled families (lock-free updates; a lock only to create a new label combination), scrape-time callbacks, Prometheus text format 0.0.4 with escaped label values and validated names
- ☑ `monitoring::Logger`: logfmt lines with UTC timestamps and levels, written by a background thread through a bounded queue. A full queue drops and counts lines instead of blocking the caller. Values are quoted and escaped so data can't forge lines or fields; secret-looking field names are redacted.
- ☑ Middleware: `requestId()` (keeps a well-formed incoming `X-Request-Id`, replaces anything else), `httpMetrics()` (requests by method and status, latency histogram, in-flight gauge), `accessLog()` (method, raw path, status, bytes, duration, client, request ID), and `metricsHandler()` for `GET /metrics`
- ☑ `registerServerMetrics()` (connections, rejections, parse errors, timeouts, 503s, handler and stream errors, worker queue depth and busy workers) and `registerCacheMetrics()` (hits, misses, evictions, expirations, entries, bytes)
- ☑ Mutation-checked: junk request IDs accepted, no redaction, log values unquoted, exclusive histogram buckets, drops not counted, label values unescaped, the query string logged: each caught.

## Phase 12: Test consolidation ☑ (Linux + Windows + Valgrind; CI green since publishing)

Verified: 387 tests (13 new) across the Linux matrix and natively on Windows; clang-tidy and clang-format clean. See [TESTING.md](TESTING.md) for how to run every check.

- ☑ Coverage: a `coverage` preset (GCC `--coverage`, atomic counters for the multithreaded tests) and `scripts/coverage_report.py`, which needs only `gcov`. Line coverage went from 91.6% to **93.2%** and function coverage to **97.8%**. Deliberately uncovered paths, such as fd exhaustion and OS-call failures, are listed with reasons in TESTING.md.
- ☑ Gaps filled with behavior tests:
  - a throwing handler is still counted, logged and not left in flight
  - a failing TLS transform releases its connection and per-address slots
  - FIFOs in the web root are never opened
  - an unreadable file is a 403
  - malformed percent-encoding is a 400
  - wildcard-name conflicts are rejected
  - an existing `Vary` header is extended
  - histogram families, NaN/±Inf, HELP escaping, cache metrics, logger escapes and levels, and a throwing log sink
- ☑ Mutation-checked: all 9 planted bugs caught. Removing the FIFO check hangs a worker thread: the new test is the only guard, since the file-size lookup doesn't refuse FIFOs as assumed.
- ☑ CI workflow extended:
  - a coverage job that fails below 90% of lines
  - the JSON fuzzer added to the fuzz smoke run
  - the standard `vm.mmap_rnd_bits=28` fix for sanitizers on ubuntu-24.04 runners

  Each command was run locally first. Since publishing, the workflow runs on every push.
- ☑ CI also gets a Valgrind job over every suite.
- ☑ Valgrind Memcheck (3.26, no suppressions): all 387 tests, 0 errors, 0 bytes definitely or indirectly lost, including the OpenSSL suites. Added as a CI job.

## Phase 13: Benchmarks ☑ (measured on WSL2; see [BENCHMARKS.md](BENCHMARKS.md))

- ☑ `benchmarks/`: Google Benchmark micro-benchmarks for the parser, router, serializer, cache and metrics, plus a calibration benchmark that shows how to read the multi-threaded rows.
- ☑ `scripts/bench.sh` runs `wrk`. It pins the server and client to disjoint physical cores, warms up, repeats each case 3 times, and records the environment and every raw output.
- ☑ Thread-per-connection baseline (`benchmarks/threaded_server.cpp`), comparison only: same parser, router and handlers, different I/O model. At 1024 connections it reaches 269k req/s with a p99 of 349 ms, against 494k req/s and 5.1 ms for the event loop.
- ☑ Event loop vs worker pool at 1, 2, 4 and 8 threads, with nginx 1.28 as the reference on the same files and CPUs. The event loop reaches **535k req/s** at 8 threads, against nginx's 518k.
- ☑ Profiled with callgrind and fixed three hot spots: a zero-filled 64 KiB buffer per file response, zero-filling on every socket read, and `Date` formatted per response.
  - Instructions per request: 3.2–3.7× fewer.
  - Throughput, measured before and after on the same machine: +23% to +52% for dynamic responses.
  - Static files: no change, as predicted, because their cost is filesystem system calls.
- ☑ File cache decision: **stays off by default**. It gains 18–20% for small files, because path validation and staleness checks still run every request.
- ☐ Follow-ups (measured, not done):
  - `sendfile` / `TransmitFile` for large files (1 MiB: 10.2k vs nginx 15.9k req/s)
  - one `stat` per static request instead of four
  - per-thread counter cells: metrics cost 11% at 535k req/s, counters slow ~100× under 8-thread contention

## Phase 14: Packaging

### 14a: the `hs_server` binary ☑ (Linux + Windows)

- ☑ `hs_server` (`apps/hs_server/`): serves a directory over HTTP or HTTPS. It is assembled from the tested pieces: static files, TLS, request IDs, access log, security headers, optional rate limiting, metrics and file cache, and a `/healthz` endpoint.
- ☑ Configuration: built-in defaults, then a TOML file (toml++ 3.4.0, pinned), then command-line flags.
  - Unknown sections or keys, wrong types and out-of-range values are errors that give the file, line and column.
  - Cross-checks: the root exists, the TLS files are readable, HSTS requires TLS, and so on.
  - `--check-config` validates and prints the effective settings.
  - Exit codes: 0 = OK, 1 = runtime error, 2 = bad configuration.
- ☑ Secure defaults: metrics off; dotfiles, symlinks and traversal refused; security headers and request IDs always on.
- ☑ Graceful `SIGTERM`/`SIGINT` with a configurable drain period.
- ☑ [`config/server.example.toml`](../config/server.example.toml): every key with its default. A test checks that the example's values equal the defaults in the code.
- ☑ [CLI.md](CLI.md): the reference for flags, keys and operations.
- ☑ `cmake --install`: the binary, the example config and the docs. Nothing from third-party dependencies is installed.
- ☑ 24 tests: config parsing, errors, CLI precedence, validation, and the real `ServerApp` over sockets (plain and HTTPS).
- ☑ Mutation-checked: 9/9 caught, including unknown keys ignored, a default drifting from the example, metrics on by default, dotfiles served, TLS or rate limit ignored, and flags applied in the wrong order.

### 14b: images and releases ☑ (built and run locally; CI green, release workflow not yet triggered)

- ☑ Multi-stage `Dockerfile`: builds on Debian 13 with GCC 14 (`-Werror`), runs on `debian:trixie-slim` with only `libssl3t64` added.
  - Image size: 119 MB.
  - Runs as uid 10001, non-root.
  - `HEALTHCHECK` on `/healthz` using bash's `/dev/tcp`, so no curl is needed.
  - `SIGTERM` gives a graceful stop.
  - `.dockerignore` keeps `.git`, build trees and any `*.pem`/`*.key` files out of the context.
  - Verified with Docker Desktop: served a read-only mount, refused `.env`, status `healthy`, `docker stop` in 0.3 s with exit code 0.
- ☑ CPack: `hs-server-<version>-linux-x86_64.tar.gz` and `hs-server_<version>_amd64.deb`, installing under `/usr`.
  - Dependencies are computed by `dpkg-shlibdeps`: libc6, libgcc-s1, libssl3t64, libstdc++6.
  - The `.deb` was installed, run, served a request, stopped and removed cleanly in fresh Ubuntu 26.04 and 24.04 containers.
  - The maintainer field defaults to the name only (`HS_PACKAGE_CONTACT` to change it).
- ☑ `release.yml`, on a `v*` tag:
  - refuses a tag that doesn't match the CMake version
  - builds and runs the full test suite, then packages with `SHA256SUMS`
  - smoke-tests the image before pushing it to `ghcr.io`
  - creates the GitHub Release

  `ci.yml` also builds and smoke-tests the image on every push, and passes. `release.yml` runs only on a version tag, and none has been pushed yet.
- Not shipped: a Windows `.zip`. It would have to bundle OpenSSL DLLs, which isn't verified here, and a build without TLS would be misleading. Windows users build from source (MinGW verified locally).

## Phase 15: Examples ☑ (built and smoke-run locally and in CI)

- ☑ Eight focused examples, one concept each, public API only:
  - `basic_http`, `https`, `static_site`, `json_api`, `file_download`
  - `worker_pool` (planned as "concurrent_clients"; it shows the real concern: blocking handlers on a bounded pool with 503 backpressure)
  - `middleware`, `metrics`
- ☑ Kept alongside: `http_hello` (everything at once), `echo_server` (raw TCP) and `fileshare_app` (a complete app).
- ☑ [examples/README.md](../examples/README.md): what each example shows and how to try it.
- ☑ `scripts/smoke_examples.sh`: starts each example on a free port and checks 73 claims. It then stops each one with SIGINT and requires exit status 0. Examples of what it checks:
  - escaped JSON, 201/204/400/404/415
  - the worker pool finishing 8 × 400 ms in two waves (~0.8 s), and 503 + `Retry-After` when the queue is full
  - `ETag`/304, byte ranges, refused traversal and dotfiles
  - HSTS, an untrusted certificate refused, and a missing certificate refused at startup
  - API-key auth, CORS, the rate limiter's 429, and custom metrics and logs
- ☑ Passed 3× on the debug build, and once each on release and ASan+UBSan.
- ☑ `ci.yml` builds the examples and runs the smoke script on every push.

## Phase 16: Documentation ☑

- ☑ README rewritten for the finished project: overview with measured highlights, diagram, quick start (binary, Docker, library), features, performance, security, testing, limitations, building, layout, a documentation index.
- ☑ [ARCHITECTURE.md](ARCHITECTURE.md) rewritten "as built":
  - a request's path, threading and ownership rules, and a table of every resource limit
  - TLS, HTTP, routing, static files and observability
  - design decisions with their measured evidence
  - an honest list of deviations from the original plan, and the original audit kept as an appendix
- ☑ [API.md](API.md): a guide to the public headers, using only real signatures, with the lifetime and threading rules.
- ☑ [CONTRIBUTING.md](../CONTRIBUTING.md): setup, the checks a change must pass, rules for code, tests (including mutation checks) and documentation ("numbers must be measured"), and how to report security problems privately.
- ☑ [SECURITY.md](SECURITY.md): the status and the controls table now describe what's implemented, with real defaults. Two claims that had drifted from the code were corrected:
  - "each path-guard layer alone stops the corpus"; in fact any two layers do
  - a per-IP connection cap on by default; in fact it's off, for proxy deployments
- ☑ Coverage now includes `apps/`. Two new tests cover `describe()` and every command-line flag: `server_app.cpp` went from 77.8% to 98% of lines.

---

## After Phase 16: publishing and the first CI runs

The repository was published on 2026-11-30 ([HTTPS-Multi-threaded-server-cpp](https://github.com/ashishrathee20/HTTPS-Multi-threaded-server-cpp)). Before the push:
- The history was scanned for keys, certificates and credential files; none were found.
- The commit email was changed to a GitHub noreply address.
- Default test credentials in a legacy script were replaced in every commit.

CI then ran on GitHub's machines for the first time, and needed five runs to go green. Each failure was something the local checks couldn't see:

| Run | Found | Fix |
|---|---|---|
| 1 | **MSVC:** `const auto*` holding a `std::array` iterator, which is a pointer in libstdc++ and libc++ but a class in MSVC's library | Hold an iterator (`auto`) |
| 1 | **GCC 13** (the runners' compiler) at `-O3`: a false `-Wnull-dereference` inside libstdc++ in a test helper | Read the file another way; reproduced and checked with GCC 13 in a container first |
| 1 | **Valgrind:** a timer test assumed registering three timers takes under 20 ms | Check firing order against each timer's measured deadline window |
| 2 | **MSVC:** `file_clock::to_sys` (optional in C++20; MSVC has only `to_utc`) | `std::chrono::clock_cast` |
| 2 | **OpenSSL 4.1** on the Windows runner deprecates `SSL_set1_host`, which became an error with `/WX` | `OPENSSL_API_COMPAT=30000`: the code targets the 3.0 API. Migrating off `SSL_set1_host` is a follow-up |
| 3 | **MSVC:** `<windows.h>` `min`/`max` macros; OpenSSL 4 returns subject names as `const` | `NOMINMAX` for all targets; build the test certificate's name with `X509_NAME_new` |
| 4 | **MSVC:** its traditional preprocessor mis-lexes raw string literals in macro arguments | `/Zc:preprocessor` |
| 2–4 | **Valgrind:** a pool-shutdown stress test took 6–9 minutes, and once stalled for 45+ minutes. Valgrind runs one thread at a time, so the test's spinning producers starved the thread calling `shutdown()`. The pool itself only waits on condition variables | `--fair-sched=yes` (measured: 548 s → 2 s), plus a 90-minute job limit |

**Run 5 passed all 15 jobs:**
- MSVC: 411 tests (all except the two POSIX-only ones)
- Valgrind: 0 errors on every suite, in 8.5 minutes instead of 24+

## Explicit non-goals and stretch items

- **IOCP backend.** This is a stretch goal after Phase 13. WSAPoll gives correct Windows support first. The memory-BIO TLS design (see [ARCHITECTURE.md](ARCHITECTURE.md#tls-openssl-with-memory-bios)) keeps IOCP possible without touching TLS.
- **HTTP/2 and HTTP/3.** Out of scope.
- **Exhaustive RFC 9112 compliance.** Not claimed. The README will list exactly which behaviors are tested.
