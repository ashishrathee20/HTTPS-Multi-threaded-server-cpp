# hs: a multithreaded HTTP/HTTPS server in modern C++

[![CI](https://github.com/ashishrathee20/HTTPS-Multi-threaded-server-cpp/actions/workflows/ci.yml/badge.svg)](https://github.com/ashishrathee20/HTTPS-Multi-threaded-server-cpp/actions/workflows/ci.yml)

An HTTP/1.1 server and library written from the socket layer up in C++20:
- event-loop I/O on epoll (Linux) and WSAPoll (Windows), with an optional worker pool
- a strict, fuzzed HTTP parser
- TLS through OpenSSL memory BIOs
- routing and middleware, static files with three-layer path-traversal protection
- Prometheus metrics, and a packaged static-file server (`hs_server`)

It began as a single-file Windows HTTPS file server, which is kept in [`legacy/`](legacy/). It was rebuilt in 16 phases, each verified before the next ([docs/ROADMAP.md](docs/ROADMAP.md)).

**Highlights.** All measured; see the linked documents:

- **535k requests/s** for small responses with 8 threads, against nginx 1.28's 518k on the same setup ([BENCHMARKS.md](docs/BENCHMARKS.md)).
- **At 1024 connections:** 494k req/s with a p99 latency of 5 ms. A thread-per-connection design built from the same parser and handlers manages 269k req/s with a p99 of 349 ms.
- **413 tests** run on every push in GitHub Actions:
  - GCC and Clang × debug, release and ASan+UBSan, Clang ThreadSanitizer, and Valgrind
  - MSVC on Windows
- **92.9% line coverage**, a fuzzed parser, and mutation-checked security rules ([TESTING.md](docs/TESTING.md)).
- **Every resource is bounded:** connections, buffers, queues, time, request sizes and log volume. Overload produces 503/429/408, not exhaustion ([ARCHITECTURE.md](docs/ARCHITECTURE.md#bounds-every-resource-has-a-limit)).

## How it works

```
             ┌──────────── N I/O threads (event loops) ───────────┐       ┌── M worker threads (optional) ──┐
 clients ──▶ │ accept → Connection ⇄ [TLS memory BIOs] ⇄ buffers  │ ────▶ │ Router: middleware → handler    │
             │ incremental HTTP parser, timeouts, keep-alive      │ ◀──── │ bounded queue; full → 503       │
             │ streamed responses, at most 256 KiB ahead           │ post  └─────────────────────────────────┘
             └────────────────────────────────────────────────────┘
```

Each connection belongs to one loop thread, so connection code takes no locks. Handlers run on the loop by default, or on a bounded worker pool when they block. Responses travel back to the owning loop with `post()`. The full design and the evidence behind each decision are in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## Quick start

**Run the server** on a folder:

```bash
sudo apt install build-essential cmake ninja-build libssl-dev
cmake --preset release && cmake --build --preset release
./build/release/apps/hs_server --root ./public          # http://localhost:8080
```

**With Docker:**

```bash
docker build -t hs-server .
docker run --rm -p 8080:8080 -v "$PWD/public:/srv/www:ro" hs-server
```

**HTTPS, metrics and a config file:**

```bash
scripts/gen-dev-cert.sh                                  # self-signed cert.pem / key.pem (local use)
./build/release/apps/hs_server --root ./public --listen 0.0.0.0:8443 \
    --tls-cert cert.pem --tls-key key.pem --metrics
./build/release/apps/hs_server -c config/server.example.toml --root ./public --check-config
```

[docs/CLI.md](docs/CLI.md) lists every flag and configuration key. A typo in the config file is an error with its line and column, not silently ignored.

**Or use it as a library:**

```cpp
hs::routing::Router router;
router.use(hs::middleware::securityHeaders());
router.get("/hello/:name", [](hs::http::Request& req, hs::http::Response& res) {
    res.setBody("Hello, " + std::string(req.param("name").value_or("you")) + "\n");
});
router.get("/static/*path", hs::filesystem::staticFiles({.root = "public"}));

hs::http::HttpServerOptions options;
options.tcp.bind = {"0.0.0.0", 8080};
hs::http::HttpServer server(options, router.handler());
server.start();
```

There are [eight runnable examples](examples/README.md), one concept each:
- a minimal server, HTTPS, static files
- a JSON API, streaming downloads
- a worker pool, middleware, metrics

`scripts/smoke_examples.sh` runs them all and checks 73 behaviours. The [API guide](docs/API.md) covers the rest.

## Features

| Area | What's there |
|---|---|
| HTTP/1.1 | Keep-alive, pipelining (in order), chunked bodies in both directions, `Expect: 100-continue`, automatic `HEAD`/`OPTIONS`/405 + `Allow`, `Date` |
| Robustness | Strict parser (no request smuggling), size limits (414/431/413), header/body/idle/handshake timeouts, output backpressure, bounded worker queue (503 + `Retry-After`), connection caps, descriptor-exhaustion shedding |
| TLS | OpenSSL 3, TLS 1.2+ (or 1.3 only), AEAD suites, key/certificate check at startup, handshake timeout, `close_notify` |
| Routing | Trie with `:param` and `*wildcard`, per-segment decoding, middleware chain with short-circuiting |
| Middleware | Security headers (CSP, HSTS), CORS, token-bucket rate limiting, request IDs, access log, HTTP metrics |
| Static files | Three-layer path guard, no dotfiles or symlinks by default, `ETag`/`Last-Modified`/304, byte ranges, listings, an optional revalidated cache, streaming |
| Observability | Prometheus metrics (counters, gauges, histograms, labelled families), logfmt logs with redaction, server and cache statistics |
| Also included | Strict JSON reader and HTML-safe writer, PBKDF2 password hashing, an HTTPS client that verifies certificates, a sharded LRU cache |
| Shipping | `hs_server` with TOML config and CLI; Docker image (non-root, health check); `.deb` and `.tar.gz` via CPack; CI and release workflows |

## Performance

On a Ryzen 7 5800H under WSL2, with the server pinned to 4 cores (8 threads) and `wrk` on the other 4; median of 3 runs:

| Workload | hs | nginx 1.28 |
|---|---:|---:|
| Small response, 256 connections | **535k req/s**, p99 1.2 ms | 518k req/s, p99 1.1 ms |
| Small response, 1024 connections | **494k req/s**, p99 5.1 ms | — (thread-per-connection: 269k, p99 349 ms) |
| 1 KiB static file | 60k req/s | **128k req/s** |
| 1 MiB static file | 10.2k req/s | **15.9k req/s** |

Profiling with callgrind found three hot spots, now fixed. They raised dynamic-response throughput by 23–52% (measured before and after). Static files remain behind nginx: path validation costs filesystem system calls per request, and large files are copied rather than sent with `sendfile`. [BENCHMARKS.md](docs/BENCHMARKS.md) has the method, raw data, limitations and how to reproduce every number.

## Security

[docs/SECURITY.md](docs/SECURITY.md) has the full threat model.

**The original server's audit found 15 issues:**
- **S1–S14:** fixed in the new engine or in the ported application, with tests.
- **S15:** personal data left in the legacy source files, pending your decision as owner.

**Defences in place:**
- strict framing against smuggling, and bounded resources against denial of service
- defence-in-depth path checks, and security headers
- in the example web app: CSRF protection, `__Host-` cookies, timing-safe password checks and a strict CSP
- logs and metrics that never carry secrets

**Limits:** this is a learning project with no external security review. Run it behind a reverse proxy you trust before exposing it to the internet.

## Testing

| | |
|---|---|
| Tests | 413 tests: unit, integration (real sockets), TLS, application, attacks, stress |
| Builds | Debug, release, ASan+UBSan, TSan (5× repeats locally), Valgrind Memcheck; Windows with MSVC (CI) and MinGW (run natively) |
| Coverage | 92.9% of lines, 98.4% of functions (`scripts/coverage_report.py`, gcov only) |
| Fuzzing | libFuzzer on the HTTP parser and JSON reader |
| Mutation checks | Each phase broke its security and correctness checks on purpose and confirmed a test failed |
| Static analysis | clang-tidy (whole codebase, 0 findings), clang-format, `-Werror` |

See [docs/TESTING.md](docs/TESTING.md) for how to run each, and what is deliberately not covered.

## Limitations

Things this project doesn't do, or hasn't verified:

- **Only HTTP/1.1.** There's no HTTP/2 or HTTP/3, and no WebSockets. Full RFC 9112 compliance is not claimed; the tests define what's verified.
- **On Windows the poller is WSAPoll,** which costs O(n) per wait. It's fine for hundreds to a few thousand connections; IOCP would be needed beyond that.
- **Static files are 1.6–2× slower than nginx,** for the measured reasons above. `sendfile` and a single `stat` per request are the known follow-ups.
- **Metrics counters contend under heavy multi-thread load,** so the metrics middleware costs about 11% at 535k req/s.
- **The benchmarks ran under WSL2,** with client and server on one machine.
- **The release workflow hasn't run yet.** It starts when a version tag is pushed, and none has been. CI runs on every push and passes.
- **No Windows binary is published.** Windows users build from source.

## Building from source

Prerequisites:
- a C++20 compiler. CI tests GCC 13, Clang 18 and MSVC (Visual Studio 2022); locally also GCC 15, Clang 21 and MinGW GCC 13, and the container build uses GCC 14
- CMake ≥ 3.25, Ninja, OpenSSL 3. The code targets the OpenSSL 3.0 API, and CI also builds it against OpenSSL 4.1 on Windows.

GoogleTest, Google Benchmark and toml++ are fetched at pinned versions.

| Preset | Purpose |
|---|---|
| `debug`, `release` | Development and optimized builds |
| `asan-ubsan`, `tsan` | Sanitizer builds |
| `coverage` | GCC coverage, for `scripts/coverage_report.py` |
| `bench` | Release + benchmarks (`scripts/bench.sh`, micro-benchmarks) |
| `msvc` | Windows, Visual Studio 2022 (also builds the legacy server) |
| `mingw-cross` | Windows `.exe` files cross-built on Linux; under WSL they run natively |

```bash
cmake --preset debug && cmake --build --preset debug && ctest --preset debug
```

[CONTRIBUTING.md](CONTRIBUTING.md) has the full set of checks to run before a change.

## Project layout

```
include/hs/   public headers, one folder per module
src/          implementation; platform code only in src/networking/platform/
apps/         hs_server, the packaged binary
examples/     runnable examples (see examples/README.md)
tests/        unit/, integration/, security/, stress/, support/
benchmarks/   micro-benchmarks, load-test servers, recorded results
fuzz/         libFuzzer targets and seed corpora
config/       server.example.toml
scripts/      bench.sh, smoke_examples.sh, coverage_report.py, gen-dev-cert.sh
docs/         architecture, API, security, testing, benchmarks, CLI, roadmap
legacy/       the original Windows server
```

## Documentation

| Document | Contents |
|---|---|
| [ARCHITECTURE.md](docs/ARCHITECTURE.md) | Design, request path, threading rules, limits, decisions with evidence, deviations from the plan |
| [API.md](docs/API.md) | A guide to the public headers, with examples and rules |
| [CLI.md](docs/CLI.md) | `hs_server` flags, configuration keys, Docker, operations |
| [SECURITY.md](docs/SECURITY.md) | Audit findings, controls, threat model, limitations |
| [TESTING.md](docs/TESTING.md) | Test suites, sanitizers, coverage, fuzzing, mutation checks, Valgrind |
| [BENCHMARKS.md](docs/BENCHMARKS.md) | Measured performance, method, profiling, reproduction |
| [ROADMAP.md](docs/ROADMAP.md) | The 16 phases and what each one verified |
| [CONTRIBUTING.md](CONTRIBUTING.md) | How to build, check and submit changes |

## The original server (legacy)

[`legacy/`](legacy/) contains the original single-file Windows app: a login page, per-user file browser and download, and a holiday lookup. The `msvc` preset builds it (Visual Studio and OpenSSL for Windows required), and it binds to `127.0.0.1` only. Its known issues are in [SECURITY.md](docs/SECURITY.md); don't expose it to a network.

The same app, rebuilt on the new engine with all of those issues fixed, is [`examples/fileshare_app`](examples/fileshare_app/):

```bash
mkdir -p data/user_data/alice && echo "alice:choose-a-password" > data/users.txt   # hashed on first start
scripts/gen-dev-cert.sh
./build/release/examples/fileshare_app --data data --cert cert.pem --key key.pem --port 8443
```

With a self-signed certificate the browser warns once and then works. To get the normal padlock on Windows, trust your development certificate for your user only, and remove it later with `certmgr.msc`:
`certutil -user -addstore Root "\\wsl.localhost\Ubuntu\home\<you>\path\to\cert.pem"`.

## License

[MIT](LICENSE) © 2026 Ashish Rathee
