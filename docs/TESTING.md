# Testing

How the new engine is tested, how to run each kind of check, and what is deliberately not covered.

## Test suites

Every suite is a GoogleTest executable registered with CTest. `ctest --preset <name>` runs them all.

| Executable | CTest label | What it covers |
|---|---|---|
| `hs_unit_tests` | `unit` | Pure logic with no server: HTTP parser and serializer, router and middleware, JSON, static-file handler, path guard, rate limiter, LRU cache, metrics, logger, thread pool, bounded queue, event loop |
| `hs_integration_tests` | `integration` | Real loopback sockets: `TcpServer`, `HttpServer` (keep-alive, pipelining, timeouts, 503s, streaming), static files over the wire, observability, attack scenarios (`tests/security/`) |
| `hs_tls_tests` | `integration` | HTTPS server and client against real OpenSSL: handshakes, certificate validation, close_notify, timeouts |
| `hs_fileshare_tests` | `integration` | The ported file-sharing app end to end: login, CSRF, cookies, throttling, upload and download, the holiday API |
| `hs_server_tests` | `integration` | `hs_server`: configuration parsing and validation, command-line precedence, and the assembled server over real sockets (HTTP and HTTPS) |
| `hs_stress_tests` | `stress` | Many concurrent clients and thread-pool saturation |

Run one group with `ctest --preset debug -L unit`, or one test with `./build/debug/tests/hs_unit_tests --gtest_filter='Router.*'`.

Shared helpers live in `tests/support/`:

- `TestClient`: a blocking socket client written against the raw OS API, so it doesn't share code with the server it tests.
- `eventually()`: polls a condition with a deadline; tests never sleep for a fixed time.
- `TempDir` and the TLS test certificates.

## Build presets

| Preset | What it checks |
|---|---|
| `debug` | Everyday build |
| `release` | `-O3`: catches warnings and bugs that only show up when optimized |
| `asan-ubsan` | AddressSanitizer and UndefinedBehaviorSanitizer: memory errors, leaks, UB |
| `tsan` | ThreadSanitizer: data races. `tests/tsan.supp` suppresses reports inside libcrypto/libssl only; a race in our own TLS code is still reported (verified by planting one). |
| `coverage` | GCC `--coverage`, for the report below |
| `mingw-cross` | Windows `.exe` files built on Linux; run natively on Windows via WSL interop |
| `msvc` | Native Visual Studio build |

Configure with `-DHS_WARNINGS_AS_ERRORS=ON` to match CI.

## Coverage

```bash
cmake --preset coverage && cmake --build --preset coverage
find build/coverage -name '*.gcda' -delete   # start from zero
ctest --preset coverage
python3 scripts/coverage_report.py                       # per-file table and total
python3 scripts/coverage_report.py --uncovered router.cpp logger   # exact lines never run
python3 scripts/coverage_report.py --min 90             # exit 1 below 90% of lines (CI)
```

The script needs only GCC's `gcov` (no gcovr or lcov). It merges every translation unit, so a header line counts as covered if any test executed it. It reports `include/`, `src/` and `examples/` only.

**Current numbers (2026-11-30, 413 tests, including `apps/`):** 92.9% of lines (4684/5040) and 98.4% of functions (658/669). At the end of Phase 12, before `hs_server` existed, it was 93.2% of lines.

Phase 12 raised this from 91.6% by testing behavior that had no test. Each new test was then checked by planting the bug it targets; all 9 planted bugs were caught:

- a handler that throws must still be counted as a 500, written to the access log, and not left "in flight"
- a failing TLS transform must release its connection slot and per-address slot
- a FIFO in the web root must not be opened. Without this check a worker thread hangs forever; nothing else in the code catches it.
- an unreadable file is a 403
- malformed percent-encoding is a 400
- histogram families, NaN/±Inf, HELP escaping, cache metrics, logger escapes, level filtering, and a sink that throws

**Not covered, on purpose.** These would need fault injection that makes tests flaky or slows the suite:

- **File-descriptor exhaustion while accepting.** The code sheds one connection and keeps going. Lowering `RLIMIT_NOFILE` inside the shared test process would break every other test running at the same time.
- **A file that changes size during a cached read.** The code refuses to cache it.
- **OS call failures in `socket_posix.cpp`** (for example `setsockopt` failing), and `epoll_wait` failing.
- **Unreachable fallbacks**, such as `switch` defaults after every enum value has returned.
- **The examples' `main()` functions:** they are exercised by hand (see the README), not by the suite.

## Mutation checks

Coverage shows a line ran, not that a test would notice it being wrong. From the networking phase on, each security- or correctness-critical check was deliberately broken, the relevant tests were rerun, and the change was reverted. A check counts only if a test fails while it is broken. Examples:

- the parser accepting `Content-Length` together with `Transfer-Encoding`
- the path guard following a symlink out of the root
- CSRF tokens not compared
- the logger not redacting a password
- the in-flight gauge not decremented

Results are recorded per phase in [ROADMAP.md](ROADMAP.md).

## Fuzzing

`fuzz/` has libFuzzer targets for the HTTP parser and the JSON reader, built with ASan and UBSan (Clang only):

```bash
CXX=clang++ cmake -S . -B build/fuzz -G Ninja -DHS_BUILD_FUZZERS=ON -DHS_BUILD_TESTS=OFF \
    -DHS_BUILD_EXAMPLES=OFF -DHS_BUILD_LEGACY=OFF
cmake --build build/fuzz
./build/fuzz/fuzz/http_parser_fuzzer -max_total_time=600 fuzz/corpus/http_parser
./build/fuzz/fuzz/json_fuzzer -max_total_time=600 fuzz/corpus/json
```

## Continuous integration

`.github/workflows/ci.yml` defines these jobs:

- GCC and Clang × debug, release and ASan+UBSan, plus Clang TSan
- a MinGW cross-build
- MSVC build and test
- coverage, which fails below 90% of lines
- every suite under Valgrind Memcheck
- a 60-second smoke run of each fuzzer
- clang-format

**Status:** CI runs on every push and has passed since 2026-11-30 ([current runs](https://github.com/ashishrathee20/HTTPS-Multi-threaded-server-cpp/actions/workflows/ci.yml)). A full run takes about 9 minutes. Its first runs found five problems the local checks couldn't, all now fixed: MSVC portability (three issues), a GCC 13 false warning, and two Valgrind-only test issues. See [ROADMAP.md](ROADMAP.md#after-phase-16-publishing-and-the-first-ci-runs).

## Valgrind

Memcheck runs the ordinary debug build, with no special compiler flags and no suppression file. It is a second opinion next to ASan:

```bash
cmake --build --preset debug
valgrind --tool=memcheck --fair-sched=yes --error-exitcode=99 --leak-check=full \
    --errors-for-leak-kinds=definite,indirect ./build/debug/tests/hs_unit_tests
```

Exit code 99 means a memory error or a definite/indirect leak; 1 means an ordinary test failure.

Use `--fair-sched=yes`. Valgrind runs one thread at a time, and without fair scheduling, threads that spin starve the rest. The thread-pool stress tests spin on purpose: with the default scheduler, one took 548 s instead of 2 s, and in CI it once appeared to hang.

**Result (Valgrind 3.26):** every executable passes. That's five suites with 387 tests in Phase 12, plus `hs_server_tests` in Phase 14, with **0 errors and 0 bytes definitely or indirectly lost**. That includes the TLS and fileshare suites, which run real OpenSSL handshakes.

| Executable | Time under Memcheck |
|---|---:|
| `hs_unit_tests` | 17 s |
| `hs_integration_tests` | 154 s |
| `hs_tls_tests` | 48 s |
| `hs_fileshare_tests` | 219 s |
| `hs_stress_tests` | 908 s |
