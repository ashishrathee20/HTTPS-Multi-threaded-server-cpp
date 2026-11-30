# Contributing

Thanks for helping. This project values **correct over clever** and **measured over claimed**: a change is done when it is tested, checked under the sanitizers, and documented honestly.

## Setup

Ubuntu or WSL:

```bash
sudo apt install build-essential cmake ninja-build libssl-dev clang clang-tidy clang-format valgrind
cmake --preset debug && cmake --build --preset debug && ctest --preset debug
```

A C++20 compiler is required. The test suite runs on GCC 15 and Clang 21; the container build also compiles `hs_server` with GCC 14. You also need CMake ≥ 3.25 and OpenSSL 3. GoogleTest, Google Benchmark and toml++ are downloaded at configure time, at pinned versions.

On Windows, use the `msvc` preset. Alternatively, cross-build from WSL with `mingw-cross` and run the `.exe` test binaries natively.

## Before you open a pull request

Every one of these must pass. CI runs them too, but run them locally first:

```bash
# format and lint
find include src tests examples apps benchmarks fuzz -name '*.[ch]pp' | xargs clang-format -i
CXX=clang++ cmake -S . -B build/clang-debug -G Ninja && cmake --build build/clang-debug
run-clang-tidy -quiet -p build/clang-debug "$PWD/(src|tests|examples|apps)/"

# build and test, warnings as errors
for p in debug release asan-ubsan tsan; do
  cmake --preset $p -DHS_WARNINGS_AS_ERRORS=ON && cmake --build --preset $p && ctest --preset $p
done

# examples still do what they claim
scripts/smoke_examples.sh build/debug
```

**If you touched concurrency** (event loop, connections, the pool, caches, metrics), also repeat the TSan run: `ctest --preset tsan --repeat until-fail:5`.

**If you touched memory handling**, run the suites under Valgrind ([TESTING.md](docs/TESTING.md#valgrind)).

## Rules for code

- **No new warnings, no suppressions without a reason.** If a clang-tidy check must be silenced, use `NOLINT(check-name)` on that line, followed by a comment that explains why. Don't disable checks globally.
- **Every resource is bounded.** New buffers, queues, maps or timeouts need a limit and a test for what happens at the limit. See the table in [ARCHITECTURE.md](docs/ARCHITECTURE.md#bounds-every-resource-has-a-limit).
- **Threading:**
  - A connection's state is touched only on its loop thread. To reach it from elsewhere, use `EventLoop::post()`.
  - Handlers on the I/O threads must not block.
- **Security-sensitive code** (parsing, paths, TLS, auth, logging) needs a test that tries the attack, not just the happy path. Don't log query strings, headers, bodies or secrets.
- **Platform code** goes in `src/networking/platform/` and nowhere else.
- **Dependencies:** new third-party dependencies need a strong reason. They are pinned with `FetchContent` by URL and version.

## Rules for tests

| Kind | Folder | Executable |
|---|---|---|
| Logic, with no sockets | `tests/unit/<module>/` | `hs_unit_tests` |
| Over real loopback sockets | `tests/integration/<area>/` | `hs_integration_tests`, `hs_tls_tests`, … |
| Attacks | `tests/security/` | |
| Load and races | `tests/stress/` | Run these under TSan |

- **Never sleep a fixed time** to wait for something. Use `test::eventually(...)` with a deadline.
- **Use port 0** and read `localEndpoint()`, so tests never collide.
- **Check that the test can fail.** For important checks, break the code on purpose (the "mutation check"), confirm a test fails, then revert. Each phase in [ROADMAP.md](docs/ROADMAP.md) lists the mutations it checked.
- **Keep coverage:** `scripts/coverage_report.py --min 90` must still pass, and new code should be covered. When a path is deliberately untested, explain why in [TESTING.md](docs/TESTING.md).

## Rules for documentation

- **Numbers must be measured.** Every performance number needs the command that produced it and the raw output under `benchmarks/results/`. See [BENCHMARKS.md](docs/BENCHMARKS.md).
- **Claims must be true now.** Don't describe a feature until it's implemented and tested. If something is unverified, say so: for example, "the workflow has not run yet".
- **The examples' header comments and [CLI.md](docs/CLI.md) are part of the interface.** Update them along with the behaviour they describe.

## Commits

- One logical change per commit, with a subject line in the imperative ("Add …", "Fix …").
- In the body, say what changed, why, and how it was verified.
- Never commit secrets: no `*.pem` or `*.key` files, credentials or tokens. `.gitignore` and `.dockerignore` exclude the usual names, but check `git status` anyway.

## Reporting a security problem

Please don't open a public issue for a vulnerability. Report it privately to the maintainer, for example through GitHub's private vulnerability reporting once the repository is public. Include a description and, if you can, a reproducing request or test. [SECURITY.md](docs/SECURITY.md) describes the threat model and what has already been audited.
