# hs_server reference

`hs_server` serves the files under a directory over HTTP or HTTPS. It is built on this project's engine:
- event-loop I/O
- strict HTTP/1.1 parsing
- three-layer path checks
- security headers
- optional TLS, rate limiting and Prometheus metrics

```bash
hs_server --root ./public                              # http://0.0.0.0:8080
hs_server --config /etc/hs-server/server.toml          # everything from a file
hs_server -c server.toml --check-config                # validate, print, exit
hs_server --root ./public --tls-cert fullchain.pem --tls-key privkey.pem --listen [::]:8443
```

## Command line

| Flag | Meaning |
|---|---|
| `-c`, `--config FILE` | Read settings from a TOML file |
| `--check-config` | Validate everything, then print the effective settings and exit. This includes loading the TLS certificate and key. |
| `--listen HOST:PORT` | Address to listen on. IPv6 goes in brackets: `[::]:8080` |
| `--root DIR` | Directory to serve (required, here or in the file) |
| `--io-threads N` | Event-loop threads; `0` = one per CPU core |
| `--workers N` | Handler threads; `0` = handlers run on the I/O threads |
| `--tls-cert FILE`, `--tls-key FILE` | Serve HTTPS with this PEM certificate chain and key (both required) |
| `--metrics` | Expose Prometheus metrics at `/metrics` |
| `--cache` | Keep small files in memory |
| `--directory-listing` | List directories that have no `index.html` |
| `--no-access-log` | Don't log one line per request |
| `--log-level LEVEL` | `debug`, `info`, `warn` or `error` |
| `--version`, `-h`/`--help` | Print and exit |

Flags accept `--flag value` or `--flag=value`. They override the config file, and a later flag overrides an earlier one.

**Exit status:**

| Code | Meaning |
|---|---|
| `0` | Clean shutdown, or `--help`, `--version` or `--check-config` succeeded |
| `1` | Runtime error, such as the address already being in use |
| `2` | Bad configuration or command line |

## Configuration file

TOML. [`config/server.example.toml`](../config/server.example.toml) lists every key with its default. A test checks that the file's values match the defaults in the code.

Mistakes are errors, not warnings:
- an unknown section or key
- a wrong type
- an out-of-range value

The message gives the file, line and column:

```
hs_server: server.toml:3:18: unknown key server.max_conections
```

| Key | Default | Meaning |
|---|---|---|
| **[server]** | | |
| `listen` | `"0.0.0.0:8080"` | Address and port |
| `io_threads` | `0` | Event-loop threads; 0 = one per core |
| `worker_threads` | `0` | Handler pool; 0 = run on the I/O threads (best for static files) |
| `max_connections` | `10000` | Beyond this, connections are closed at accept |
| `max_connections_per_ip` | `0` | Per client address; 0 = unlimited (behind a proxy, all clients share one address) |
| `idle_timeout_seconds` | `60` | Close idle keep-alive connections; 0 = never |
| `header_timeout_seconds` | `10` | Deadline for a request's headers (slowloris) |
| `body_timeout_seconds` | `30` | Deadline for a request's body |
| `max_body_bytes` | `1048576` | Larger request bodies get 413 |
| `shutdown_grace_seconds` | `10` | On SIGTERM/SIGINT, time for in-flight responses to finish |
| **[tls]** | | |
| `enabled` | `false` | Serve HTTPS |
| `certificate` | — | PEM certificate chain, leaf first |
| `private_key` | — | PEM private key, unencrypted |
| `require_tls13` | `false` | Refuse TLS 1.2 |
| **[static]** | | |
| `root` | — (required) | Directory to serve |
| `mount` | `"/"` | URL prefix, e.g. `"/files"` |
| `index` | `"index.html"` | File served for directory URLs; `""` for none |
| `directory_listing` | `false` | HTML listing for directories without an index |
| `cache_control` | `"no-cache"` | `Cache-Control` for files: revalidate each time, which is cheap with `ETag` |
| `cache` | `false` | In-memory cache for small files. Measured: +18–20% for small files ([BENCHMARKS.md](BENCHMARKS.md)) |
| `cache_max_bytes` | `67108864` | Cache memory budget |
| `cache_max_file_bytes` | `65536` | Larger files always come from disk |
| **[rate_limit]** | | |
| `enabled` | `false` | Token bucket per client address; over the limit: 429 + `Retry-After` |
| `requests_per_second` | `50` | Sustained rate |
| `burst` | `100` | Requests allowed at once |
| **[metrics]** | | |
| `enabled` | `false` | Prometheus text format. It reveals traffic and load: expose it only on a trusted network |
| `path` | `"/metrics"` | |
| **[health]** | | |
| `path` | `"/healthz"` | Answers `200 ok` with `Cache-Control: no-store`; `""` disables it |
| **[log]** | | |
| `access_log` | `true` | One logfmt line per request on stderr: method, path (never the query), status, bytes, duration, client, request ID |
| `level` | `"info"` | |
| **[headers]** | | |
| `hsts_max_age_seconds` | `0` | `Strict-Transport-Security`. Requires TLS: refused without it |
| `content_security_policy` | `default-src 'self'; …` | Sent unless empty |

**Cross-checks run at startup and by `--check-config`:**
- the root must be an existing directory
- the TLS files must be readable, and the key must match the certificate
- HSTS requires TLS
- the metrics and health paths must differ
- `cache_max_file_bytes` can't exceed `cache_max_bytes`

**What is always on and not configurable:**
- dotfiles (`.env`, `.git/`) are never served
- symlinks are not followed
- traversal (`..`, encoded or not) is refused
- every response gets security headers and an `X-Request-Id`

## Docker

```bash
docker build -t hs-server .
docker run --rm -p 8080:8080 -v "$PWD/public:/srv/www:ro" hs-server
docker run --rm -p 8080:8080 -v "$PWD/public:/srv/www:ro" hs-server --root /srv/www --metrics
docker run --rm -p 8443:8443 -v "$PWD/public:/srv/www:ro" -v "$PWD/tls:/tls:ro" hs-server \
    --root /srv/www --listen 0.0.0.0:8443 --tls-cert /tls/fullchain.pem --tls-key /tls/privkey.pem
```

- Arguments after the image name replace the default `--root /srv/www --listen 0.0.0.0:8080`, so pass `--root` again.
- For a config file: `-v "$PWD/server.toml:/etc/hs-server/server.toml:ro"` and `--config /etc/hs-server/server.toml`.
- The process runs as uid 10001, so mounted files must be readable by it.
- **`HEALTHCHECK`** probes `http://127.0.0.1:8080/healthz`. With TLS or a different port, override it (`--health-cmd`) or let your orchestrator probe `/healthz` instead.

## Operations

- **Logs** go to stderr in logfmt, one line per event. Secret-looking fields are redacted, and query strings are never logged.
- **Signals:** `SIGTERM` or `SIGINT` (Ctrl+C) stops accepting connections, lets responses in flight finish for up to `shutdown_grace_seconds`, logs a summary, and exits with 0. On Windows, Ctrl+C and console close do the same.
- **Health:** `GET /healthz`, for load balancers, Docker `HEALTHCHECK` and Kubernetes probes.
- **Rate limiting applies to every path**, including `/healthz`. Size the burst so probes aren't refused, or rate-limit at the proxy instead.
