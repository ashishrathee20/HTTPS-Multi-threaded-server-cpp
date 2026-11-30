# Security

## Status

- **The new engine and `hs_server`** implement every control in [Security controls](#security-controls). Each control is covered by tests and mutation-checked; see [TESTING.md](TESTING.md).
- **The audit's findings S1–S14** are fixed in the new engine or in the ported `examples/fileshare_app`.
- **This is still a learning project.** It has had no external security review, so put it behind a reverse proxy you trust before exposing it to the internet.
- **The original server in `legacy/`** is unchanged. It binds to `127.0.0.1` only and must not be exposed.

To report a problem, see [CONTRIBUTING.md](../CONTRIBUTING.md#reporting-a-security-problem). Please report privately, not in a public issue.

---

## Audit, 2026-11-29

Severity reflects the current deployment. The server binds to `127.0.0.1`, which limits who can reach it, but the ratings assume any client that can connect.

### Fixed in the pre-audit hardening pass (code not yet compiled; see the roadmap)

| # | Issue | Fix |
|---|---|---|
| F1 | **Command injection.** `api_key` and `country` from the query string were concatenated into a `curl` command run through `_popen`, so any logged-in user could run commands on the host. | Replaced with a WinHTTP client. Both values are allowlist-validated. |
| F2 | **Data race** on the global session map, touched by every connection thread with no lock. | Added `std::mutex`. Sessions now expire. |
| F3 | **Use-after-free.** `closesocket(SSL_get_fd(ssl))` ran after `SSL_free(ssl)`, in about 20 places. | Single cleanup path that reads the fd before freeing. |
| F4 | **Plaintext passwords** in `users.txt`. | PBKDF2-SHA256, 16-byte salt, 210k iterations, constant-time compare. Automatic migration on startup. |
| F5 | **Weak session tokens** (mt19937 seeded from a single `random_device` call). | 32 bytes from `RAND_bytes`. |
| F6 | **Logout didn't clear the cookie.** The `Set-Cookie` header was built but never sent. | Fixed. Cookies also gained `Secure`. |
| F7 | **Session leak** on every successful login (the connection was never freed). | Fixed by F3's single cleanup path. |
| F8 | **Unhandled `std::stoi` exception** on a bad `year=` value, which killed the thread. | Parsed inside try/catch. |
| F9 | **Unescaped JSON:** the API key and directory entry names. | Escaped. |
| F10 | **Usernames like `..`** passed validation, and usernames are used as folder names. | Leading `.` is now rejected. |

### Open issues

| # | Severity | Issue | Where | Planned fix |
|---|---|---|---|---|
| S1 | **Critical** | **The TLS handshake blocks the accept thread.** One client that opens a TCP connection and sends nothing stops the server from accepting anyone else. | `runServer`, `SSL_accept` | **New engine: fixed (Phases 3 and 8).** Accept is non-blocking on the event loop; the TLS handshake runs incrementally on memory BIOs and has an absolute timeout (tested with silent and trickling clients). Legacy server unchanged. |
| S2 | **Critical** | **Unbounded thread creation and no socket timeouts.** Slowloris-style clients each hold a thread forever, and enough of them exhaust memory and handles. | `std::thread(...).detach()`, blocking `SSL_read` | **New engine:** fixed I/O thread count, global connection cap, idle timeout, input/output buffer caps (Phase 3, done and tested). Header and body deadlines (absolute, so drip-feeding doesn't reset them) → 408: Phase 5, done and tested. Legacy server unchanged. |
| S3 | High | **Login is a CPU denial-of-service amplifier.** Each `POST /login` for a valid username costs 210k PBKDF2 iterations, with no rate limit and unbounded threads. | `/login` | **Fixed in `examples/fileshare_app` (Phase 9).** Sign-in attempts are throttled per address and per account with token buckets, before any PBKDF2 work (a refused attempt costs ~4 ms instead of ~90 ms); unknown users cost the same as known ones (Phase 8b). Legacy server unchanged. |
| S4 | High | **Request framing.** Header names are matched case-sensitively, so `content-length:` is ignored and the body silently dropped. Duplicate `Content-Length` takes the first value. `Transfer-Encoding` is ignored. Bodies over 64 KiB are silently truncated and still processed. These are request-smuggling preconditions once the server sits behind a proxy. | `parseHeader`, read loop | **New engine: fixed (Phase 5).** Strict incremental parser: case-insensitive names, CL+TE / duplicate CL / non-numeric CL / non-final-chunked TE rejected, chunked decoded, oversize bodies → 413 instead of truncation. Covered by a smuggling test corpus and a differential fuzzer. Legacy server unchanged. |
| S5 | Medium | **Stored XSS in the file browser.** File names are inserted with `innerHTML`. Windows forbids `<` and `>` in file names, but Linux allows them, so this becomes exploitable after the port. | `pages_dashboard.cpp:295` | **Fixed in `examples/fileshare_app` (Phase 8b).** File names rendered with `textContent`; strict CSP with no inline script; a user's own HTML served sandboxed. Legacy server unchanged. |
| S6 | Medium | **XSS from upstream data.** The holiday name from Festivo goes into `innerHTML`. | `pages_holiday.cpp:101` | **Fixed in `examples/fileshare_app` (Phase 8b).** Holiday name rendered with `textContent`; upstream JSON parsed strictly. Legacy server unchanged. |
| S7 | Medium | **Username enumeration by timing.** PBKDF2 only runs when the username exists. | `/login` | **Fixed in `examples/fileshare_app` (Phase 8b).** Unknown usernames run a dummy PBKDF2 verification of equal cost. Legacy server unchanged. |
| S8 | Medium | **Missing security headers:** HSTS, CSP, X-Frame-Options/frame-ancestors, Referrer-Policy. Only `nosniff` is sent. | `sendResponse` | **New engine (Phase 6):** `middleware::securityHeaders()` sends nosniff, CSP with `frame-ancestors 'none'`, X-Frame-Options, Referrer-Policy and COOP; HSTS is opt-in, and `hs_server` refuses to enable it without TLS. Legacy server unchanged. |
| S9 | Medium | **No CSRF token** on state-changing POSTs. `SameSite=Lax` covers modern browsers only. | `/holiday/key`, `/login` | **Fixed in `examples/fileshare_app` (Phase 8b).** Double-submit token on the login form, per-session token on all other POSTs, Origin check, logout by POST. Legacy server unchanged. |
| S10 | Medium | **API key exposure.** The Festivo key is accepted in the query string (where it lands in browser history and proxy logs), stored as plaintext on disk, and readable via `/files/.festivo_key`. | `/holiday/*` | **Fixed in `examples/fileshare_app` (Phase 8b).** Key only in a POST body, stored outside served folders with 0600, never returned (hint only), never read from a URL. Legacy server unchanged. |
| S11 | Low | **TLS configuration is left to OpenSSL defaults.** There's no explicit minimum version, a deprecated `SSL_CTX_set_ecdh_auto` call, no `SSL_CTX_check_private_key`, and hard-coded cert paths. | `runServer` | **New engine: fixed (Phase 8).** Explicit TLS 1.2 minimum, ECDHE+AEAD suites, server preference, no compression or renegotiation, key/certificate check at startup; TLS 1.0/1.1 refusal is tested. Legacy server unchanged. |
| S12 | Low | **URL decoding.** Invalid `%XY` becomes NUL, `%00` is accepted into paths, and `+` is decoded as a space in paths. The containment check still stops traversal, but this is sloppy. | `decodeUrl` | **New engine: fixed (Phase 5).** Malformed escapes and `%00` → 400; `+` is only decoded in query strings. Legacy server unchanged. |
| S13 | Low | **Shutdown races.** The console handler closes the listening socket from another thread (a double close, plus a non-atomic global). Detached threads keep running after `SSL_CTX_free` and `WSACleanup`. | `consoleHandler`, `runServer` | **New engine: fixed (Phase 3).** Signals are handled with `sigwait` (or the Windows console handler) in `main`. `stop()` stops accepting, drains, closes and joins every thread before the TLS context goes away; no thread is detached. Legacy server unchanged. |
| S14 | Low | **Upstream response size.** The whole upstream response is echoed back to the client in `festivo_raw`. | `/holiday/next` | **Fixed in `examples/fileshare_app` (Phase 8b).** Only name, date and year are returned; no raw upstream body. Legacy server unchanged. |
| S15 | Info | **Personal data in source.** The login page shows a personal email address, and the test script defaults to real-looking credentials. | `pages_login.cpp:117`, `test_holiday_api.py:95` | Owner decision |

---

## Security controls

These are implemented and tested in the new engine. The defaults are those of `HttpServerOptions` and `hs_server`.

| Control | Default | Where |
|---|---|---|
| Request line / header block / header count | 8 KiB → 414 / 16 KiB → 431 / 100 → 431 | `http::Parser` |
| Request body | 1 MiB → 413, checked before reading it (`limits.maxBodySize`, `max_body_bytes`) | `http::Parser` |
| Request smuggling | CL+TE, duplicate or invalid CL, non-final `chunked`, obs-fold, bare CR/LF, and a missing or repeated `Host` are all rejected; trailers are discarded | `http::Parser` (fuzzed) |
| Timeouts | TLS handshake 10 s (absolute), headers 10 s, body 30 s → 408, idle 60 s | Event-loop timers |
| Connections | 10 000 total. A per-address cap is available but off by default, because behind a proxy every client shares one address | `TcpServer` |
| Descriptor exhaustion | One connection is shed using a reserve descriptor; accepting continues | `TcpServer` |
| Memory per connection | 1 MiB unconsumed input; 4 MiB pending output (reading pauses); streamed bodies at most 256 KiB ahead | `Connection`, `HttpServer` |
| Worker queue | Bounded; when full, 503 + `Retry-After` | `HttpServer`, `ThreadPool` |
| Rate limiting | Token bucket per client address, optional; 429 + `Retry-After`. The fileshare app throttles sign-in per address and per account, before any PBKDF2 work | `middleware::rateLimit`, `RateLimiter` |
| Path safety | Three independent layers: syntax rules, a component walk that refuses symlinks, and canonical containment. Dotfiles hidden; only regular files served; refused and missing paths give the same 404 | `PathGuard`, `staticFiles` |
| TLS | ≥ 1.2 (or 1.3 only), AEAD suites, server preference, no compression or renegotiation, key checked against the certificate at startup, `close_notify` on shutdown | `TlsContext` |
| Browser headers | `nosniff`, CSP with `frame-ancestors 'none'`, `X-Frame-Options: DENY`, `Referrer-Policy: same-origin`; HSTS opt-in, and only with TLS | `middleware::securityHeaders` |
| Errors | A throwing handler becomes a 500 without the exception text. Parser errors return a short fixed reason | `HttpServer` |
| Passwords | PBKDF2-HMAC-SHA256 with 600 000 iterations and a random salt; constant-time comparison; equal cost for unknown users | `PasswordHasher` |
| Web app | CSRF tokens (double-submit, then per session), an Origin check, `__Host-` cookies (`Secure`, `HttpOnly`; `SameSite=Lax` for the session, `Strict` for the sign-in CSRF cookie), strict CSP, user files served sandboxed | `examples/fileshare_app` |
| Outbound HTTPS | The certificate and hostname are always verified (system trust store or a given CA); response size and time are bounded | `client::httpsGet` |
| Logs and metrics | See [Logging and metrics](#logging-and-metrics-new-engine-phase-11) | `monitoring::*` |
| Container | Runs as uid 10001; files mounted read-only; `.dockerignore` keeps keys and `.git` out of the image | `Dockerfile` |

**Known limitations:**

- **Checking a path and then opening it is not atomic.** See [Static files](#static-files-new-engine-phase-7).
- **`/metrics` has no authentication.** It's off by default in `hs_server`; expose it only on a trusted network.
- **Windows uses WSAPoll, which costs O(n) per wait.** A very large number of connections on Windows degrades throughput. That's a performance limit, not a correctness one.
- **There is no HTTP/2 or HTTP/3,** so their protocol-level attack classes don't apply. Neither does their mitigation work.

### Secrets handling

- `*.pem`, `*.key`, `users.txt` and `user_data/` are git-ignored. `scripts/gen-dev-cert.sh` creates a self-signed development certificate locally.
- Tests generate throwaway certificates at runtime and never commit them.
- Certificate validation is never disabled in client-side tests. They trust the generated test CA explicitly.

## Static files (new engine, Phase 7)

Untrusted paths reach the filesystem only through `security::PathGuard`, which has three independent layers: syntax rules, a component-by-component walk that refuses symlinks unless they're enabled, and a canonical containment check that re-applies the syntax rules to the real names. Any two layers stop every case in the traversal corpus (`tests/unit/security/path_guard_test.cpp`) and the raw request targets (`tests/integration/http/static_files_test.cpp`). This was verified by removing each layer in turn, so one layer can fail without opening a hole. Refused and missing paths both return the same 404, so probing reveals nothing. Dotfiles are hidden by default.

Known limitation: checking a path and then opening it is not atomic. Someone who can write inside the served tree could swap a directory for a symlink between the two. Only serve trees that untrusted users can't modify.

## Logging and metrics (new engine, Phase 11)

Redaction rules, enforced in code and tested:

- Access logs record the **raw path only**. Query strings, request headers and bodies are never logged: they carry tokens, passwords and personal data.
- `monitoring::Logger` replaces the value of any field whose name looks like a secret (`password`, `passwd`, `secret`, `token`, `authorization`, `cookie`, `api_key`, `apikey`, `session`, `csrf`) with `[REDACTED]`, whatever the caller passes.
- Values are quoted and escaped, so a newline or quote in data can't forge an extra log line or field.
- An incoming `X-Request-Id` is kept only if it is 1-64 characters of `A-Z a-z 0-9 . _ -`; anything else is replaced.
- Metrics carry no request data: label values are fixed sets (method, status code), so neither secrets nor unbounded cardinality reach `/metrics`.
- `/metrics` reveals operational information (traffic, errors, load). Expose it only on a trusted network or behind authentication.

