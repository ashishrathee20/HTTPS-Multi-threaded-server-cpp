# HTTPS Multithreaded Server (C++20)

A multithreaded HTTP/HTTPS server written from the socket layer up in modern C++. It's a learning project in networking, concurrency, TLS and systems security.

> **Status: under active redesign.** The original Windows file server works and lives in [`legacy/`](legacy/). A new cross-platform engine (event loop + worker pool, strict HTTP/1.1 parser, OpenSSL TLS) is being built phase by phase. See [docs/ROADMAP.md](docs/ROADMAP.md) for exactly what's done and what's still to do. Features are listed here only once they're implemented and tested.

| Document | Contents |
|---|---|
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | The current design, the target design, and why |
| [docs/SECURITY.md](docs/SECURITY.md) | Audit findings, fixes, and the security model |
| [docs/ROADMAP.md](docs/ROADMAP.md) | Phase-by-phase plan and progress |

---

## Building (new engine, Linux / WSL)

**Prerequisites:** a C++20 compiler (GCC 12+ or Clang 16+), CMake ≥ 3.25, Ninja, and OpenSSL 3 development headers. GoogleTest is downloaded automatically at configure time.

```bash
# Ubuntu / WSL
sudo apt install build-essential cmake ninja-build libssl-dev clang clang-tidy clang-format

cmake --preset debug          # configure → build/debug
cmake --build --preset debug  # build
ctest --preset debug          # run the tests
```

| Preset | Purpose |
|---|---|
| `debug` | Development build |
| `release` | Optimized build |
| `asan-ubsan` | AddressSanitizer + UndefinedBehaviorSanitizer |
| `tsan` | ThreadSanitizer (for concurrency work) |
| `msvc` | Windows, Visual Studio 2022 (also builds `legacy_server`) |
| `mingw-cross` | Cross-compile for Windows from Linux. Under WSL, `ctest --preset mingw-cross` runs the tests natively on the Windows host. Needs `sudo apt install g++-mingw-w64-x86-64-posix`; for HTTPS, an OpenSSL 3 build for MinGW in `~/opt/openssl-mingw` (otherwise TLS is left out). |

Networking backends: **epoll** on Linux, **WSAPoll** on Windows. Other platforms build the utilities only.

Add `-DHS_WARNINGS_AS_ERRORS=ON` to the configure step to fail on any compiler warning, which is what CI does. To use Clang, set `CXX=clang++` before configuring.

Run one group of tests with `ctest --preset debug -L unit` (or `-L integration`, `-L stress`).

**Try the TCP layer:**

```bash
./build/debug/examples/echo_server 9000 &      # port, I/O threads (default: all cores)
printf 'hello\n' | nc -q1 127.0.0.1 9000       # → hello
kill -INT %1                                   # graceful shutdown
```

**Try the HTTP server:**

```bash
./build/debug/examples/http_hello 8080 0 ./public &   # port, worker threads, optional static directory
curl -i 'http://127.0.0.1:8080/hello?name=you'
curl -i http://127.0.0.1:8080/api/users/42      # route parameter, JSON
curl -i -X DELETE http://127.0.0.1:8080/hello   # 405 with Allow
curl -i http://127.0.0.1:8080/static/           # files from ./public (ETag, Range, 304)
curl -i --data-binary 'some bytes' http://127.0.0.1:8080/echo
kill -INT %1
```

**HTTPS** (needs OpenSSL 3; on by default when found):

```bash
scripts/gen-dev-cert.sh                                   # self-signed cert.pem / key.pem for localhost
./build/debug/examples/http_hello 8443 0 - cert.pem key.pem &
curl --cacert cert.pem https://localhost:8443/hello       # verified TLS 1.3
kill -INT %1
```

**The file-sharing app** (the legacy login / file browser / holiday app, ported; HTTPS only):

```bash
mkdir -p data/user_data/alice && echo "alice:choose-a-password" > data/users.txt   # hashed on first start
echo hello > data/user_data/alice/notes.txt
./build/debug/examples/fileshare_app --data data --cert cert.pem --key key.pem --port 8443
# open https://localhost:8443
```

With a self-signed certificate the browser shows "Not secure" and asks you to proceed once. Everything works anyway. To get the normal padlock on Windows, trust your own development certificate (current user only; remove it later with `certmgr.msc`):

```powershell
certutil -user -addstore Root "\\wsl.localhost\Ubuntu\home\<you>\path\to\cert.pem"
```

**Fuzz the HTTP parser** (Clang):

```bash
CXX=clang++ cmake -S . -B build/fuzz -G Ninja -DHS_BUILD_FUZZERS=ON -DHS_BUILD_TESTS=OFF -DHS_BUILD_EXAMPLES=OFF
cmake --build build/fuzz
mkdir -p /tmp/corpus && cp fuzz/corpus/http_parser/* /tmp/corpus/
./build/fuzz/fuzz/http_parser_fuzzer -max_total_time=300 /tmp/corpus
```

**Formatting and static analysis:**

```bash
find include src tests -name '*.[ch]pp' | xargs clang-format -i
CXX=clang++ cmake -S . -B build/clang-debug -G Ninja
run-clang-tidy -p build/clang-debug "$PWD/(src|tests|examples)/"
```

**Development TLS certificate** (self-signed, git-ignored, local use only):

```bash
scripts/gen-dev-cert.sh      # writes ./cert.pem and ./key.pem
```

---

## Examples

Eight small programs, one concept each: a minimal server, HTTPS, static files, a JSON API, streaming downloads, a worker pool, middleware, and metrics. See [examples/README.md](examples/README.md). `scripts/smoke_examples.sh` runs them all and checks their responses.

## Running hs_server

`hs_server` is the packaged binary: a static-file server over HTTP or HTTPS built on this engine.

```bash
cmake --preset release && cmake --build --preset release
./build/release/apps/hs_server --root ./public                      # http://localhost:8080
./build/release/apps/hs_server --config config/server.example.toml --root ./public --check-config
```

Settings come from a TOML file ([`config/server.example.toml`](config/server.example.toml)) and/or flags. See [docs/CLI.md](docs/CLI.md) for every option.

### Docker

```bash
docker build -t hs-server .
docker run --rm -p 8080:8080 -v "$PWD/public:/srv/www:ro" hs-server
```

The image runs as an unprivileged user, has a health check on `/healthz`, and shuts down gracefully on `docker stop`.

### Packages

`cd build/release && cpack` produces `hs-server-<version>-linux-x86_64.tar.gz` and `hs-server_<version>_amd64.deb` (install with `sudo apt install ./hs-server_*.deb`).

## Performance

Measured on a Ryzen 7 5800H under WSL2, server on 4 cores (8 threads), `wrk` over loopback: **535k requests/s** for small responses (nginx 1.28 on the same setup: 518k). At 1024 connections it serves 494k req/s with a p99 of 5.1 ms, where a thread-per-connection design manages 269k req/s with a p99 of 349 ms. Small static files are 2× behind nginx, for measured reasons. See [docs/BENCHMARKS.md](docs/BENCHMARKS.md) for every number, the method and how to reproduce it.

## Testing

387 tests (unit, integration, TLS, app, stress) run under debug, release, ASan+UBSan, TSan, Valgrind and natively on Windows; line coverage is 93.2%. See [docs/TESTING.md](docs/TESTING.md) for how to run each check, the coverage report, fuzzing, and what is deliberately not covered.

## Project layout

```
include/hs/     public headers, one folder per module (utils, networking, concurrency, http, routing,
                middleware, security, filesystem)
src/            implementation, mirroring include/hs/; platform code in src/<module>/platform/
tests/          unit/ (no network), integration/ (loopback TCP), stress/ (run these under TSan), support/
examples/       runnable programs (echo_server, http_hello, fileshare_app)
fuzz/           libFuzzer targets and seed corpora (Clang)
legacy/         the original Windows server (kept building until the new engine reaches parity)
scripts/        developer scripts
cmake/          CMake helpers
docs/           architecture, security, roadmap
```

Headers live under `include/hs/` rather than straight under `include/`, so `#include "hs/http/parser.hpp"` can't collide with another library's `http/parser.hpp`.

---

## Legacy server (Windows)

This is the original app: a login page, per-user file browser and download, and a holiday lookup using the Festivo API.

**Build:**

```powershell
cmake --preset msvc -DOPENSSL_ROOT_DIR="C:/Program Files/OpenSSL-Win64"
cmake --build --preset msvc
```

**Run:** start it from the repository root, which is where it looks for `users.txt`, `cert.pem` and `key.pem`. It asks for a port, then serves `https://localhost:<port>`.

**Users:** add `username:password` lines to `users.txt` and restart. On startup, plaintext passwords are replaced with PBKDF2-SHA256 hashes. Each user's files go in `user_data/<username>/`.

**Holiday feature:** create a free API key at Festivo and save it on the Holidays page. `legacy/test_holiday_api.py --api-key KEY` checks the key and the local endpoint.

The legacy server binds to `127.0.0.1` only and has known open issues, listed in [docs/SECURITY.md](docs/SECURITY.md). Don't expose it to a network.
