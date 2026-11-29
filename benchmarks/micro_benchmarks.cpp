// Micro-benchmarks for the hot paths: parsing, routing, serializing, caching, metrics.
//
//   cmake --preset bench && cmake --build --preset bench
//   ./build/bench/benchmarks/hs_micro_benchmarks
//
// These measure single operations in a tight loop. They show relative costs and catch
// regressions; they say nothing about end-to-end throughput (see scripts/bench.sh).

#include "hs/cache/lru_cache.hpp"
#include "hs/http/parser.hpp"
#include "hs/http/response.hpp"
#include "hs/monitoring/metrics.hpp"
#include "hs/routing/router.hpp"

#include <benchmark/benchmark.h>

#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace {

using hs::http::Method;
using hs::http::Parser;
using hs::http::Request;
using hs::http::Response;
using hs::http::StatusCode;

// What a current desktop browser sends for a same-origin API call (~550 bytes).
constexpr std::string_view kBrowserGet =
    "GET /api/users/42?fields=name,email HTTP/1.1\r\n"
    "Host: files.example.com\r\n"
    "User-Agent: Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) "
    "Chrome/131.0.0.0 Safari/537.36\r\n"
    "Accept: text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8\r\n"
    "Accept-Language: en-US,en;q=0.9\r\n"
    "Accept-Encoding: gzip, deflate, br, zstd\r\n"
    "Referer: https://files.example.com/dashboard\r\n"
    "Cookie: __Host-session=0123456789abcdef0123456789abcdef; theme=dark\r\n"
    "Sec-Fetch-Dest: empty\r\n"
    "Sec-Fetch-Mode: cors\r\n"
    "Sec-Fetch-Site: same-origin\r\n"
    "Connection: keep-alive\r\n"
    "\r\n";

// The smallest request a load generator sends.
constexpr std::string_view kMinimalGet = "GET /plaintext HTTP/1.1\r\nHost: localhost\r\n\r\n";

std::string chunkedUpload(std::size_t chunks, std::size_t chunkBytes) {
    std::string out =
        "POST /upload HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n";
    std::array<char, 32> size{};
    const auto [end, ec] = std::to_chars(size.data(), size.data() + size.size(), chunkBytes, 16);
    const std::string sizeLine = std::string(size.data(), end) + "\r\n";
    for (std::size_t i = 0; i < chunks; ++i) {
        out += sizeLine;
        out.append(chunkBytes, 'x');
        out += "\r\n";
    }
    out += "0\r\n\r\n";
    return out;
}

void parseWhole(benchmark::State& state, std::string_view wire) {
    Parser parser;
    for (auto _ : state) {
        parser.reset();
        benchmark::DoNotOptimize(parser.feed(wire));
        if (!parser.complete()) {
            state.SkipWithError("request did not parse");
            break;
        }
    }
    state.SetBytesProcessed(state.iterations() * static_cast<std::int64_t>(wire.size()));
}

void BM_ParseMinimalGet(benchmark::State& state) {
    parseWhole(state, kMinimalGet);
}
BENCHMARK(BM_ParseMinimalGet);

void BM_ParseBrowserGet(benchmark::State& state) {
    parseWhole(state, kBrowserGet);
}
BENCHMARK(BM_ParseBrowserGet);

void BM_ParseChunkedUpload64KiB(benchmark::State& state) {
    static const std::string wire = chunkedUpload(16, 4096);
    parseWhole(state, wire);
}
BENCHMARK(BM_ParseChunkedUpload64KiB);

// The browser request arriving in pieces of `range(0)` bytes, buffered the way the
// server buffers: unconsumed bytes stay and are offered again with the next piece.
void BM_ParseBrowserGetFragmented(benchmark::State& state) {
    const auto piece = static_cast<std::size_t>(state.range(0));
    Parser parser;
    std::string buffer;
    for (auto _ : state) {
        parser.reset();
        buffer.clear();
        for (std::size_t at = 0; at < kBrowserGet.size(); at += piece) {
            buffer.append(kBrowserGet.substr(at, piece));
            buffer.erase(0, parser.feed(buffer));
        }
        if (!parser.complete()) {
            state.SkipWithError("request did not parse");
            break;
        }
    }
    state.SetBytesProcessed(state.iterations() * static_cast<std::int64_t>(kBrowserGet.size()));
}
BENCHMARK(BM_ParseBrowserGetFragmented)->Arg(1)->Arg(16)->Arg(128);

// ---- routing ---------------------------------------------------------------------

// A realistic API surface: a few fixed routes, nested parameters, a wildcard, and
// 30 more resources so lookups aren't trivially short.
const hs::routing::Router& apiRouter() {
    static const hs::routing::Router router = [] {
        hs::routing::Router r;
        const auto ok = [](Request&, Response& res) { res.setBody("ok"); };
        r.get("/", ok);
        r.get("/health", ok);
        r.get("/api/users", ok);
        r.post("/api/users", ok);
        r.get("/api/users/:id", ok);
        r.put("/api/users/:id", ok);
        r.get("/api/users/:id/posts", ok);
        r.get("/api/users/:id/posts/:postId", ok);
        r.get("/static/*path", ok);
        for (int i = 0; i < 30; ++i) {
            r.get("/api/v1/resource" + std::to_string(i) + "/:id", ok);
        }
        return r;
    }();
    return router;
}

void route(benchmark::State& state, Method method, const std::string& path) {
    const auto& router = apiRouter();
    Request req;
    req.method = method == Method::Get ? "GET" : "POST";
    req.methodId = method;
    req.rawPath = path;
    req.path = path;
    for (auto _ : state) {
        req.params.clear();
        Response res;
        router.handle(req, res);
        benchmark::DoNotOptimize(res);
    }
}

void BM_RouteStatic(benchmark::State& s) {
    route(s, Method::Get, "/health");
}
void BM_RouteTwoParams(benchmark::State& s) {
    route(s, Method::Get, "/api/users/42/posts/7");
}
void BM_RouteWildcard(benchmark::State& s) {
    route(s, Method::Get, "/static/css/site/main.css");
}
void BM_RouteNotFound(benchmark::State& s) {
    route(s, Method::Get, "/api/nothing/here");
}
void BM_RouteWrongMethod(benchmark::State& s) {
    route(s, Method::Post, "/health");
}
BENCHMARK(BM_RouteStatic);
BENCHMARK(BM_RouteTwoParams);
BENCHMARK(BM_RouteWildcard);
BENCHMARK(BM_RouteNotFound);
BENCHMARK(BM_RouteWrongMethod);

// ---- serializing -------------------------------------------------------------------

void BM_SerializeSmallResponse(benchmark::State& state) {
    const Response res(StatusCode::Ok, "Hello, World!", "text/plain; charset=utf-8");
    for (auto _ : state) {
        const std::string date = hs::http::httpDate(std::chrono::system_clock::now());
        benchmark::DoNotOptimize(hs::http::serialize(res, {.date = date}));
    }
}
BENCHMARK(BM_SerializeSmallResponse);

void BM_HttpDate(benchmark::State& state) {
    for (auto _ : state) {
        benchmark::DoNotOptimize(hs::http::httpDate(std::chrono::system_clock::now()));
    }
}
BENCHMARK(BM_HttpDate);

// ---- cache -------------------------------------------------------------------------

using FileCache = hs::cache::LruCache<std::string, std::shared_ptr<const std::string>>;

constexpr int kCachedKeys = 1000;

FileCache& sharedCache() {
    // Constructed in place (the cache holds atomics, so it can't be moved), then filled.
    static FileCache cache({.maxBytes = std::size_t{64} * 1024 * 1024, .shards = 16},
                           [](const std::string& k, const std::shared_ptr<const std::string>& v) {
                               return k.size() + v->size();
                           });
    static const bool filled = [] {
        for (int i = 0; i < kCachedKeys; ++i) {
            cache.put("/static/file" + std::to_string(i) + ".css",
                      std::make_shared<const std::string>(4096, 'x'));
        }
        return true;
    }();
    (void)filled;
    return cache;
}

std::vector<std::string> cacheKeys(const std::string& prefix) {
    std::vector<std::string> keys;
    keys.reserve(kCachedKeys);
    for (int i = 0; i < kCachedKeys; ++i) {
        keys.push_back(prefix + std::to_string(i) + ".css");
    }
    return keys;
}

// Hits spread over 1000 keys, from 1-8 threads sharing one cache.
void BM_CacheHit(benchmark::State& state) {
    FileCache& cache = sharedCache();
    const auto keys = cacheKeys("/static/file");
    std::size_t i = static_cast<std::size_t>(state.thread_index()) * 97;
    for (auto _ : state) {
        benchmark::DoNotOptimize(cache.get(keys[i++ % keys.size()]));
    }
}
BENCHMARK(BM_CacheHit)->ThreadRange(1, 8)->UseRealTime();

void BM_CacheMiss(benchmark::State& state) {
    FileCache& cache = sharedCache();
    const auto keys = cacheKeys("/static/absent");
    std::size_t i = 0;
    for (auto _ : state) {
        benchmark::DoNotOptimize(cache.get(keys[i++ % keys.size()]));
    }
}
BENCHMARK(BM_CacheMiss);

// ---- calibration -------------------------------------------------------------------

// Every thread increments its own local counter: no sharing at all. Shows how to read
// the multi-threaded rows: the reported time stays flat as threads are added (measured:
// 0.25 ns at 1 thread, 0.39 ns at 8), so it is the time ONE operation takes as seen by
// each thread, not the inverse of total throughput. A row that grows with the thread
// count is contention.
void BM_UncontendedCalibration(benchmark::State& state) {
    std::uint64_t local = 0;
    for (auto _ : state) {
        local += 1;
        benchmark::DoNotOptimize(local);
    }
}
BENCHMARK(BM_UncontendedCalibration)->ThreadRange(1, 8)->UseRealTime();

// ---- metrics -----------------------------------------------------------------------

hs::monitoring::Registry& registry() {
    static hs::monitoring::Registry r;
    return r;
}

void BM_CounterInc(benchmark::State& state) {
    static auto& counter = registry().counter("bench_counter_total", "x");
    for (auto _ : state) counter.inc();
}
BENCHMARK(BM_CounterInc)->ThreadRange(1, 8)->UseRealTime();

void BM_HistogramObserve(benchmark::State& state) {
    static auto& histogram = registry().histogram("bench_latency_seconds", "x",
                                                  hs::monitoring::Histogram::latencyBuckets());
    double v = 0.0001 * (state.thread_index() + 1);
    for (auto _ : state) {
        histogram.observe(v);
        v = v < 5 ? v * 1.7 : 0.0001;
    }
}
BENCHMARK(BM_HistogramObserve)->ThreadRange(1, 8)->UseRealTime();

void BM_LabeledCounterLookup(benchmark::State& state) {
    static auto& family = registry().counterFamily("bench_requests_total", "x", {"method", "code"});
    for (auto _ : state) family.with({"GET", "200"}).inc();
}
BENCHMARK(BM_LabeledCounterLookup)->ThreadRange(1, 8)->UseRealTime();

}  // namespace

BENCHMARK_MAIN();
