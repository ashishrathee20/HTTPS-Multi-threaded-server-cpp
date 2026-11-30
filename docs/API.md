# API guide

A tour of the public headers under `include/hs/`, from the top layer down. For runnable code, see [examples/](../examples/README.md); every snippet here uses the same API. The headers themselves document each function's contract. This page covers how the pieces fit, and the rules that matter: who owns what, and which thread may call what.

Link against the `hs::core` CMake target:

```cmake
target_link_libraries(my_app PRIVATE hs::core)
```

## Contents

- [An HTTP server in 20 lines](#an-http-server-in-20-lines)
- [Requests and responses](#requests-and-responses) (`hs/http/`)
- [Routing and middleware](#routing-and-middleware) (`hs/routing/`, `hs/middleware/`)
- [Server options and lifecycle](#server-options-and-lifecycle) (`hs/http/server.hpp`)
- [Static files](#static-files) (`hs/filesystem/`)
- [TLS](#tls) (`hs/security/tls.hpp`)
- [JSON](#json) (`hs/utils/json*.hpp`)
- [Security helpers](#security-helpers) (`hs/security/`)
- [Monitoring](#monitoring) (`hs/monitoring/`)
- [Caching, concurrency, and the HTTPS client](#caching-concurrency-and-the-https-client)
- [The TCP layer](#the-tcp-layer) (`hs/networking/`)
- [Rules worth knowing](#rules-worth-knowing)

## An HTTP server in 20 lines

```cpp
#include "hs/http/server.hpp"
#include "hs/routing/router.hpp"

int main() {
    hs::routing::Router router;
    router.get("/hello/:name", [](hs::http::Request& req, hs::http::Response& res) {
        res.setHeader("Content-Type", "text/plain; charset=utf-8");
        res.setBody("Hello, " + std::string(req.param("name").value_or("you")) + "\n");
    });

    hs::http::HttpServerOptions options;
    options.tcp.bind = {"127.0.0.1", 8080};
    hs::http::HttpServer server(options, router.handler());  // router must outlive server
    server.start();          // throws std::system_error if the port is taken
    std::getchar();          // ... until Enter; real programs wait for SIGINT/SIGTERM
    server.stop();           // finish in-flight responses, then close
}
```

## Requests and responses

**`http::Request`** (`request.hpp`) is a plain struct, filled by the parser:

| Field | Meaning |
|---|---|
| `method`, `methodId` | `"GET"` as sent; `http::Method::Get` |
| `target` | The request-target exactly as sent |
| `rawPath`, `path` | The path still percent-encoded, and decoded (never contains NUL) |
| `query` | After `?`, still encoded. `http::parseQuery(req.query)` decodes it into pairs, or returns `nullopt` if malformed |
| `version`, `headers`, `body` | `body` is de-chunked if it arrived chunked |
| `remoteAddress` | The peer's IP as seen on the socket. Proxy headers like `X-Forwarded-For` are deliberately ignored, because anyone can forge them |
| `params` | Route parameters, via `req.param("id")` → `optional<string_view>` |
| `attributes` | Values set by middleware for later code: `setAttribute` / `attribute` |

`req.keepAlive()` applies the HTTP/1.1 and 1.0 rules.

**`http::Headers`** (`headers.hpp`):
- **lookup:** `get`, `getAll`, `contains`, `count`, `hasToken("connection", "close")`, all case-insensitive
- **changes:** `add`, `set`, `remove`

Header names must be tokens, and values can't contain control characters, so response splitting is impossible.

**`http::Response`** (`response.hpp`):

```cpp
res.setStatus(hs::http::StatusCode::Created);
res.setHeader("Location", "/api/notes/1");
res.setJson(writer.str());                      // also sets Content-Type: application/json
res.setBody("text");                            // a string body
res.setBodySource(std::make_shared<MySource>()); // or a streamed body
res.close();                                    // close the connection after this response
res = hs::http::Response(hs::http::StatusCode::NotFound, "not found\n", "text/plain");
```

The server computes the framing itself: `Content-Length`, `Transfer-Encoding` and `Connection`. Handlers can't set those headers, so framing can't be made inconsistent.

**Streaming bodies.** To stream a body, implement `http::BodySource`:
- `size()` returns the length, or `nullopt` for chunked encoding.
- `read(span<char>)` returns how many bytes it filled; 0 means the end.

The server calls `read` on the connection's loop thread, only while the client keeps up. A slow client therefore slows the source instead of growing a buffer. If `read` throws, the connection is cut: the status line was already sent, so a truncated response is the honest signal. See [file_download](../examples/file_download/main.cpp).

## Routing and middleware

**`routing::Router`** (`router.hpp`):

```cpp
router.get("/api/users/:id", handler);       // also post, put, patch, del, add(Method, ...)
router.get("/static/*path", handler);        // wildcard: the rest of the path ("" for /static)
router.use(middleware);                      // runs in registration order, outermost first
router.setNotFound(handler);                 // replace the default 404
router.setMethodNotAllowed(fn);              // fn(req, res, allowHeaderValue)
router.setErrorHandler(fn);                  // fn(req, res, std::exception_ptr) for throwing handlers
auto h = router.handler();                   // the http::Handler to give HttpServer
```

- **Matching:**
  - Static segments beat parameters, which beat wildcards, with backtracking.
  - Each segment is percent-decoded on its own; malformed encoding is a 400.
- **Automatic responses:**
  - A path with the wrong method gets 405 with `Allow`.
  - `HEAD` falls back to `GET`.
  - `OPTIONS` is answered automatically.
- **Conflicting routes** throw `std::invalid_argument` when added, such as `/users/:id` alongside `/users/:userId`.

**Middleware** is `void(Request&, Response&, const Next&)`. Call `next()` at most once; a second call throws:

```cpp
router.use([](hs::http::Request& req, hs::http::Response& res, const hs::routing::Next& next) {
    if (!req.headers.contains("x-api-key")) {
        res = hs::http::Response(hs::http::StatusCode::Unauthorized, "no key\n", "text/plain");
        return;                                  // short-circuit: the handler never runs
    }
    next();                                      // run the rest of the chain
    res.setHeader("X-Checked", "yes");           // and adjust the response afterwards
});
```

**Built-in middleware** (`middleware/middleware.hpp`):

| Factory | Does |
|---|---|
| `securityHeaders({...})` | CSP, `X-Content-Type-Options: nosniff`, `X-Frame-Options`, Referrer-Policy, optional HSTS (`hstsMaxAge`). Never overrides a header the handler set |
| `cors({.allowOrigins = {...}})` | CORS for listed origins (or `"*"`), preflight handling, `Vary: Origin` |
| `rateLimit(limiter, key)` | 429 + `Retry-After` when the key's token bucket is empty. The default key is the client address |
| `requestId()` | Keeps a well-formed incoming `X-Request-Id`, otherwise generates one. Sets the `request_id` attribute and the response header |
| `accessLog(logger)` | One logfmt line per request. Logs the raw path, never the query |
| `httpMetrics(registry)` | Request counter by method and status, latency histogram, in-flight gauge |
| `metricsHandler(registry)` | A handler that serves `registry.render()` for `/metrics` |

## Server options and lifecycle

**`http::HttpServerOptions`** (`server.hpp`):

| Option | Default | |
|---|---|---|
| `tcp.bind` | `127.0.0.1:8080` | `{"0.0.0.0", port}` for every interface, `{"::", port}` for IPv6 |
| `tcp.ioThreads` | 1 | Event loops; 0 = one per core |
| `tcp.maxConnections`, `tcp.maxConnectionsPerIp` | 10 000, 0 (off) | |
| `tcp.connection.*` | | `idleTimeout` 60 s, `handshakeTimeout` 10 s, `maxBufferedInput` 1 MiB, `maxBufferedOutput` 4 MiB |
| `tcp.transform` | none | TLS: `tlsContext->factory()` |
| `limits.*` | | Parser limits: request line 8 KiB, headers 16 KiB / 100, body 1 MiB |
| `workerThreads` | 0 | 0 = handlers on the I/O threads (must not block); > 0 = a pool |
| `workerQueueCapacity` | 1024 | Full → 503 + `Retry-After` |
| `headerTimeout`, `bodyTimeout` | 10 s, 30 s | 408 |

`start()` binds and spawns the threads. `stop(drainTimeout)` stops accepting, lets responses in flight finish for up to `drainTimeout`, then closes and joins. `localEndpoint()` gives the bound address, useful with port 0. `stats()` returns counters: requests, parse errors, timeouts, busy rejections, handler errors, queue depth.

## Static files

```cpp
router.get("/static/*path", hs::filesystem::staticFiles({
    .root = "public",                 // must exist: otherwise std::invalid_argument
    .directoryListing = false,
    .cacheControl = "no-cache",
    .cache = hs::filesystem::makeFileCache(),   // optional; off by default
}));
```

What it handles:
- **Path traversal:** refused by three independent checks (`security::PathGuard`).
- **Hidden and special files:** dotfiles, symlinks and non-regular files are refused unless enabled.
- **Validators:** `ETag` and `Last-Modified`, and 304 for `If-None-Match` and `If-Modified-Since`.
- **Ranges:** a single byte range with `If-Range` gets 206; an unsatisfiable range gets 416.
- **Directories:** an index file, or an optional HTML-escaped listing.
- **Large files** are streamed and never loaded whole.

The options also take `paramName`, `indexFile`, `allowDotfiles`, `followSymlinks` and `maxCachedFileBytes`.

## TLS

```cpp
auto tls = hs::security::TlsContext::create({.certificateChain = "fullchain.pem",
                                             .privateKey = "privkey.pem"});  // throws TlsError
options.tcp.transform = tls->factory();
```

The `TlsOptions` defaults: TLS 1.2 and 1.3 (`requireTls13` for 1.3 only), AEAD ciphers, ALPN `http/1.1`. Loading checks that the key matches the certificate. Each connection gets its own session through `factory()`, which keeps the context alive. `scripts/gen-dev-cert.sh` makes a self-signed certificate for local use.

## JSON

```cpp
hs::utils::JsonWriter w;                       // json.hpp
w.beginObject().key("id").value(42).key("tags").beginArray().value("a").endArray().endObject();
res.setJson(w.str());                          // {"id":42,"tags":["a"]}

std::string why;
auto doc = hs::utils::parseJson(req.body, {}, &why);   // json_value.hpp; nullopt on error
if (doc && doc->object()) {
    if (const auto* title = doc->find("title"); title && title->string()) { /* *title->string() */ }
}
```

**The writer** escapes `<`, `>`, `&`, U+2028 and U+2029, so its output is also safe inside an HTML `<script>` block. Misuse, such as a value without a key, throws `std::logic_error`.

**The reader is strict:**
- no comments, trailing commas, leading zeros, NaN or Infinity
- no invalid UTF-8 or unpaired surrogates
- no duplicate keys
- nothing after the value

It's bounded by `JsonLimits`: depth 64, 4 MiB.

## Security helpers

| | |
|---|---|
| `PathGuard(root).resolve(relative)` | Maps a request path to a file under `root`, or `Rejected` / `NotFound`, with a reason for logs |
| `PasswordHasher` | PBKDF2-HMAC-SHA256, 600 000 iterations, random salt. `hash`, `verify`, `needsRehash`, and `verifyUnknownUser`, which spends the same time for unknown users so timing doesn't reveal valid names |
| `randomToken(bytes)`, `constantTimeEquals(a, b)` | CSPRNG tokens (session IDs, CSRF) and comparison without timing leaks |
| `RateLimiter({.capacity, .refillPerSecond, .maxKeys})` | Thread-safe token buckets. `take(key)` → `{allowed, retryAfter, remaining}`; `reset(key)` |

The password helpers and the HTTPS client need OpenSSL (`HS_HAS_TLS`).

## Monitoring

```cpp
hs::monitoring::Registry registry;                     // metrics.hpp; outlives what uses it
auto& orders = registry.counterFamily("shop_orders_total", "Orders", {"result"});
orders.with({"ok"}).inc();
auto& latency = registry.histogram("shop_seconds", "Latency", hs::monitoring::Histogram::latencyBuckets());
latency.observe(0.042);
registry.callback("shop_open_carts", "Open carts", hs::monitoring::MetricType::Gauge, [] { return 3.0; });
std::string text = registry.render();                  // Prometheus text format 0.0.4

auto logger = std::make_shared<hs::monitoring::Logger>(hs::monitoring::Logger::Options{});
logger->info("order", {{"result", "ok"}, {"password", "x"}});   // password=[REDACTED]
```

Updates are lock-free. Names are validated, and a duplicate name throws. **Label values must come from small fixed sets**: user input as a label creates unbounded series and leaks data.

`registerServerMetrics(registry, server)` and `registerCacheMetrics(registry, prefix, statsFn)` publish the built-in counters (`server_metrics.hpp`).

**The logger:**
- writes logfmt on a background thread
- quotes and escapes values, so data can't forge lines
- redacts fields named like secrets (`password`, `token`, `cookie`, `authorization`, ...)
- drops and counts lines when its queue is full, instead of blocking the caller

## Caching, concurrency, and the HTTPS client

**`cache::LruCache<K, V>`** (`lru_cache.hpp`):
- `get`, `put`, `erase`, `stats()`
- 16 shards, each with its own lock
- bounded by **bytes** (a size function you provide), not entry count
- optional TTL

**`concurrency::ThreadPool`** (`thread_pool.hpp`):
- **`trySubmit`** returns `QueueFull` (or `ShuttingDown`) instead of waiting.
- **`submit`** blocks until there's room.
- **`shutdown(Finish | Discard)`** stops the pool, finishing or discarding queued tasks.

**`concurrency::BoundedQueue<T>`:**
- `tryPush`, `push`, `pop`, `tryPop`
- after `close()`, consumers drain the remaining items, then `pop()` returns `nullopt`

**`client::httpsGet({.host, .port, .pathAndQuery, .headers, .timeout, .maxResponseBytes, .caFile})`** (`https_client.hpp`):
- **Verification:** the certificate and hostname are always verified, against the system trust store (including the Windows store) or `caFile`.
- **Addresses:** every resolved address is tried.
- **Errors:** it throws `ClientError`.

## The TCP layer

Below HTTP, `net::TcpServer` (`tcp_server.hpp`) runs any byte protocol:

```cpp
hs::net::ConnectionHandler h;
h.onData = [](const hs::net::ConnectionPtr& conn, std::string& input) {
    conn->send(input);   // echo
    input.clear();       // consume what you used; leave a partial message for next time
};
hs::net::TcpServer server({.bind = {"127.0.0.1", 9000}, .ioThreads = 0}, h);
server.start();
```

**Callbacks:** `onOpen`, `onData`, `onClose` (exactly once), and `onOutputDrained` for streaming.

**`Connection` methods:**
- **Thread-safe:** `send`, `close`, `closeAfterFlush`.
- **Loop thread only:** `pauseReading`, `resumeReading`. Resuming redelivers buffered input without waiting for new bytes.

`EventLoop` (`event_loop.hpp`) offers `post`, `dispatch`, `runAfter` / `cancelTimer` and socket watches, if you need to schedule work on a connection's thread.

## Rules worth knowing

1. **Lifetimes:** declare the `Registry`, logger and `Router` before the `HttpServer` that uses them. Members and locals are destroyed in reverse order, so this keeps them alive while the server runs.
2. **Blocking:** with `workerThreads = 0`, handlers run on the I/O threads and must not block (no sleeping, slow disk or network calls). Set `workerThreads` for handlers that do.
3. **Shared state:** handlers run concurrently on several threads. Anything they share needs a lock or an atomic, as in [json_api](../examples/json_api/main.cpp).
4. **Signals:** call `prepareShutdownSignal()` from `examples/common/example_support.hpp` before starting any server, then `waitForShutdownSignal()`. Signals then arrive in `main`, not in a random thread.
5. **Errors:**
   - Configuration mistakes throw at construction or `start()`: `std::invalid_argument`, `TlsError` or `std::system_error`.
   - A handler that throws becomes a 500. The exception text is never sent to the client.
