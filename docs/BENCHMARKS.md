# Benchmarks

Every number on this page was measured on the machine described below. The raw output of every run is in [`benchmarks/results/`](../benchmarks/results/), and the commands to reproduce it are at the end. Nothing here is estimated or taken from elsewhere.

## Summary

Measured with `wrk` over loopback, server pinned to 4 physical cores (8 threads), median of 3 runs:

| Workload | This server | nginx 1.28 | Notes |
|---|---:|---:|---|
| Small response, 256 connections, 8 threads | **535k req/s**, p99 1.2 ms | 518k req/s, p99 1.1 ms | event-loop mode |
| Same, 1024 connections | **494k req/s**, p99 5.1 ms | — | thread-per-connection baseline: 269k req/s, p99 349 ms, 577 socket errors |
| 1 KiB static file | 60k req/s | **128k req/s** | 2.1× behind: filesystem system calls per request, see below |
| 1 MiB static file | 10.2k req/s (10.7 GB/s) | **15.9k req/s** | nginx uses `sendfile`; this server copies |

The event loop is at nginx's level for small dynamic responses. It handles 1024 connections with 1.8× the throughput of the thread-per-connection design and a p99 latency 68× lower. **Static files are its weak spot**, for reasons measured and explained below.

## Environment

| | |
|---|---|
| CPU | AMD Ryzen 7 5800H: 8 cores, 16 threads |
| OS | Ubuntu under WSL2 (Hyper-V VM on Windows 11), kernel 6.18.58.1-microsoft-standard-WSL2, 6.7 GiB RAM |
| Compiler | GCC 15.2, `-O3 -DNDEBUG` (`bench` preset) |
| Load generator | wrk 4.1.0 (`-t8`, 2 s warm-up discarded, then 10 s measured), 3 repetitions per case |
| CPU split | server on CPUs 0–7 (physical cores 0–3), wrk on CPUs 8–15 (cores 4–7), via `taskset` |
| Reference | nginx 1.28.3, `access_log off`, `sendfile on`, same CPU limits, same files |

**Limitations.**

- Client and server share one machine and talk over loopback. This measures CPU cost per request, not network behavior.
- WSL2 is a VM, so absolute numbers will differ on bare metal; the comparisons between servers are what carry over.
- nginx's own code didn't change between the two runs below, yet its results moved by −2% to +6%. Treat differences of that size as noise.

## Results

### Scaling with threads (`GET /plaintext`, 13-byte body, 256 connections)

| Threads | Event loop | Event loop + worker pool | nginx (worker processes) |
|---:|---:|---:|---:|
| 1 | 39.9k | 45.5k | 30.2k |
| 2 | 90.3k | 62.7k | 68.9k |
| 4 | 170.5k | 85.8k | 137.1k |
| 8 | **535.3k** | 235.0k | 518.0k |

Requests per second, median of 3. With 8 threads the event loop's p99 is 1.19 ms, against 1.06 ms for nginx.

- **Event loop** (`workers = 0`): handlers run on the I/O threads. This is the right mode for handlers that never block.
- **Event loop + worker pool** (`workers = N`): every request is handed to a pool thread and the response handed back. For a trivial handler, that hand-off costs more than the handler itself, which explains the gap. The pool exists for handlers that block (disk, password hashing, upstream calls), so the I/O threads stay free. These numbers are the price of that safety, not a reason to use it everywhere.
- **At 1 thread, the pool row is ahead** because it uses two threads: one I/O thread plus one worker.
- **The jump from 4 to 8 threads is more than linear** for both servers (3.1× here, 3.8× for nginx). The 8 server CPUs are 4 physical cores with two hardware threads each, and the kernel's loopback processing also runs on them. This hasn't been investigated further, so the exact cause is not established.

### Event loop vs thread-per-connection (`/plaintext`, 8 server threads)

| Connections | Thread-per-connection | Event loop |
|---:|---:|---:|
| 64 | 355.8k req/s, p99 0.54 ms | 435.4k req/s, p99 0.55 ms |
| 1024 | 269.4k req/s, **p99 349 ms**, 577 socket errors | **494.5k req/s**, p99 5.1 ms, 0 errors |

The baseline ([`benchmarks/threaded_server.cpp`](../benchmarks/threaded_server.cpp)) uses the same parser, router, handlers and serializer, so the difference is the I/O model alone. With few connections, blocking threads do fine. With 1024 connections, 1024 threads compete for 8 CPUs: throughput drops, and the slowest requests wait for a thread to be scheduled, a third of a second at p99. wrk also recorded 577 socket errors across the 3 runs, all of them timeouts (wrk's default is 2 s). The event loop serves the same load with 8 threads.

### Metrics middleware cost (`/plaintext`, 8 threads)

| | req/s | p99 |
|---|---:|---:|
| No middleware | 535.3k | 1.19 ms |
| `httpMetrics()` (counter + latency histogram + in-flight gauge) | 474.3k | 1.36 ms |

Metrics cost 11% at this request rate. The micro-benchmarks show why: the counters are shared atomics, and under contention from 8 threads one increment takes ~630 ns instead of ~5 ns. Per-thread counter cells, summed at scrape time, would remove most of this; that is a known follow-up, not done yet. For a real handler doing real work, the share would be much smaller.

### Static files (8 threads, 64 connections)

| File | This server | + file cache | nginx |
|---|---:|---:|---:|
| 1 KiB | 59.7k req/s | 71.8k req/s | 128.2k req/s |
| 64 KiB | 44.6k req/s | 52.8k req/s | 115.8k req/s |
| 1 MiB | 10.2k req/s | 10.9k req/s | 15.9k req/s |

**Why small files are 2× behind nginx.** Before any data is sent, a static request makes about 15–18 filesystem system calls:

- `lstat` on every path segment
- `realpath` inside `canonical()`, which checks every component of the absolute path, including the directories above the web root
- four separate `stat` calls
- then `open`, `read` and `close`

nginx makes 4–6. Most of these calls are the [path guard](SECURITY.md)'s three independent traversal checks. Each was tested to stop the attack corpus on its own; that redundancy is deliberate and is not traded away for a benchmark.

**The file cache** removes only the `open`/`read`. The guard and the `stat` revalidation still run on every request; the `stat` is what guarantees an edited file is never served stale. That is why the cache gains only 18–20% for 1 KiB and 64 KiB files, and 6% at 1 MiB, which is within noise.

**Decision: the cache stays off by default.** It gains 18–20% for small files and almost nothing for large ones, and it costs memory. Turn it on for sites with many small, hot files.

**Follow-ups, not done yet:**

- **Large files:** use `sendfile` (Linux) / `TransmitFile` (Windows) instead of copying through user space.
- **Small files:** collapse the four `stat` calls into one, by opening the file first and taking type, size and modification time from that one handle. This also closes the small window between checking a file and opening it.

## Phase 13 optimizations: before and after

Callgrind (Valgrind's instruction-level profiler) showed where CPU time went per request. Three things dominated, none of them real work:

1. **A 64 KiB buffer, zero-filled, for every file response**, even for a 1 KiB file. This was ~70% of the instructions of a small static request. Now the buffer is sized to the body (at most 64 KiB) and not zero-filled.
2. **Every socket read zero-filled 16 KiB** of the input buffer before reading into it, then shrank it to the bytes received. Now each I/O thread reads into one reused buffer and appends only what arrived.
3. **The `Date` header was formatted with `snprintf` for every response**, ~20% of a small request. It changes once per second, so each thread now formats it once per second.

**Instructions per request** (callgrind, user space only, 1 I/O thread):

| Request | Before | After | |
|---|---:|---:|---:|
| `/plaintext` | 28,151 | 8,900 | 3.2× fewer |
| 1 KiB static file | 118,323 | 32,945 | 3.6× fewer |
| 1 KiB static file, cached | 116,426 | 31,079 | 3.7× fewer |

**Throughput** (same script and machine, the Phase 12 commit `bf6b256` vs this one, median of 3):

| Case | Before | After | Change |
|---|---:|---:|---:|
| Event loop, 8 threads, 256 conns | 435.4k | 535.3k | **+23%** |
| Event loop, 8 threads, 1024 conns | 325.8k | 494.5k | **+52%** |
| Event loop + metrics | 367.8k | 474.3k | **+29%** |
| Event loop, 1 thread | 32.2k | 39.9k | **+24%** |
| Static 1 KiB | 56.1k | 59.7k | +6% (noise level) |
| Static 1 MiB | 10.0k | 10.2k | +3% (noise level) |
| nginx, 8 workers (control) | 489.3k | 518.0k | +6% (no code change: noise) |

For dynamic responses, the cut in instructions turned into real throughput. For static files it didn't, because their cost is in the kernel (the system calls above), which callgrind doesn't count. That is the result the profile predicted.

## Micro-benchmarks

Google Benchmark, single operations in a tight loop. The numbers are the median of 5 repetitions; the coefficient of variation is under 4% for single-threaded rows. Raw JSON: [`benchmarks/results/micro/micro.json`](../benchmarks/results/micro/micro.json).

| Operation | Time |
|---|---:|
| Parse a minimal `GET` (44 bytes) | 237 ns |
| Parse a browser `GET` (~550 bytes, 12 headers) | 1.10 µs (475 MiB/s) |
| Same, arriving 1 byte at a time | 9.3 µs |
| Parse a 64 KiB chunked upload (16 chunks of 4 KiB) | 1.88 µs (32.6 GiB/s) |
| Route: static path / two parameters / wildcard / not found | 118 / 329 / 296 / 263 ns |
| Serialize a small response, with `Date` | 270 ns |
| `httpDate()` alone | 200 ns |
| Cache hit, 1 thread | 71 ns |
| Counter increment, 1 thread | 5.4 ns |

**Contention (time per operation as seen by each thread):**

| Threads | Counter inc | Histogram observe | Cache hit |
|---:|---:|---:|---:|
| 1 | 5.4 ns | 6.4 ns | 71 ns |
| 2 | 51 ns | 73 ns | 181 ns |
| 4 | 194 ns | 214 ns | 378 ns |
| 8 | 625 ns | 644 ns | 863 ns |

A calibration benchmark with no sharing stays flat (0.25 → 0.39 ns), so growth in these rows is contention, not measurement overhead.

**Why each degrades:**

- **Counters and histograms:** they are single shared atomics.
- **Cache hit:** it is sharded 16 ways, but every hit still increments one shared hit counter and moves the entry to the front of its LRU list under the shard lock.

These are the same follow-ups as the metrics result above.

## Reproducing

```bash
sudo apt install wrk nginx                 # nginx is optional (reference only)
scripts/bench.sh 10 3                      # seconds per run, repetitions (~17 min)
# results: benchmarks/results/<UTC timestamp>/{env.txt, summary.csv, runs.csv, raw/}

cmake --preset bench && cmake --build --preset bench
./build/bench/benchmarks/hs_micro_benchmarks --benchmark_repetitions=5 \
    --benchmark_report_aggregates_only=true
```

**Profiling a request path** (instructions per request):

```bash
cmake -S . -B build/prof -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_CXX_FLAGS="-g -fno-omit-frame-pointer" -DHS_BUILD_BENCHMARKS=ON -DHS_BUILD_TESTS=OFF
cmake --build build/prof --target hs_bench_server
valgrind --tool=callgrind ./build/prof/benchmarks/hs_bench_server 18095 1 0 <dir> &
wrk -t1 -c4 -d8s http://127.0.0.1:18095/static/1k.bin
kill -INT %1   # the server prints its request count; divide callgrind's total by it
```

**About the raw results.**

- `phase13-before` was measured in a git worktree of the Phase 12 commit (`bf6b256`), with only the benchmark tooling added. Both `env.txt` files therefore say "uncommitted changes".
- `phase13-after` is this commit's code.
