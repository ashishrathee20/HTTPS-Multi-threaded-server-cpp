# Examples

Each example is one short `main.cpp` that teaches one thing, using only the public `hs::` API. Every one:
- listens on `127.0.0.1` and prints `listening on <address>`
- accepts port `0` (the OS picks a free port)
- stops gracefully on Ctrl+C

```bash
cmake --preset debug && cmake --build --preset debug
./build/debug/examples/basic_http            # then: curl -i http://127.0.0.1:8080/
scripts/smoke_examples.sh build/debug        # runs all of them and checks their responses
```

| Example | What it shows | Try |
|---|---|---|
| [basic_http](basic_http/main.cpp) | Router, a route parameter, start / wait / stop; automatic 405 + `Allow` | `curl -i localhost:8080/greet/Ada` |
| [https](https/main.cpp) | TLS from a certificate and key, HSTS; bad certificates fail at startup | `scripts/gen-dev-cert.sh && ./https cert.pem key.pem`, then `curl --cacert cert.pem https://localhost:8443/` |
| [static_site](static_site/main.cpp) | Serving a directory: index files, listings, `ETag`/304, byte ranges, the file cache; traversal and dotfiles refused | `./static_site ./public` |
| [json_api](json_api/main.cpp) | A REST API: strict JSON in, escaped JSON out, 201 + `Location`, 204, 400, 404, 415, and shared state behind a mutex | `curl -H 'Content-Type: application/json' -d '{"title":"x"}' localhost:8080/api/notes` |
| [file_download](file_download/main.cpp) | A custom `BodySource`: generate a large download as the client reads it (`Content-Length`), or stream unknown-length output (chunked) | `curl -o d.bin localhost:8080/download/64` |
| [worker_pool](worker_pool/main.cpp) | Blocking handlers on a worker pool, so I/O threads stay free; a bounded queue that answers 503 + `Retry-After` when full | `./worker_pool 8080 4 64` |
| [middleware](middleware/main.cpp) | Writing middleware (a timing header, API-key auth that short-circuits) and combining it with request IDs, CORS, security headers and rate limiting | `curl -H 'X-Api-Key: dev-key' localhost:8080/admin/stats` |
| [metrics](metrics/main.cpp) | Business metrics (counter family, histogram, scrape-time gauge) alongside the built-in HTTP metrics, plus structured logs | `curl localhost:8080/metrics` |
| [http_hello](http_hello/main.cpp) | Everything at once: routing, middleware, static files, metrics, optional TLS | `./http_hello 8080` |
| [echo_server](echo_server/main.cpp) | Raw TCP with `TcpServer`, below HTTP | `printf 'hi\n' \| nc 127.0.0.1 9000` |
| [fileshare_app](fileshare_app/) | A complete application: login with CSRF protection, per-user files, an outbound HTTPS call | see its `main.cpp` |

For a ready-to-run static file server with a config file, see [`hs_server`](../docs/CLI.md).

`scripts/smoke_examples.sh` checks what each example claims, not just that it starts. It runs in CI on every push. Its checks include:
- the escaped JSON
- the 503 under load
- the two "waves" of the worker pool
- the 304 on a matching `ETag`
- refused traversal
