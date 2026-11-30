#!/usr/bin/env bash
# Runs every example program and checks what it actually serves, then stops each
# with SIGINT and requires a clean exit (status 0).
#
#   scripts/smoke_examples.sh [build-dir]        (default: build/debug)
#
# Each example listens on port 0 (the OS picks a free port) and prints
# "listening on <address>", which this script reads. Needs curl.

set -uo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BIN="$ROOT/${1:-build/debug}/examples"
TMP=$(mktemp -d)
PASS=0
FAIL=0
PID=""
URL=""

cleanup() {
    [ -n "$PID" ] && kill -9 "$PID" 2> /dev/null
    rm -rf "$TMP"
}
trap cleanup EXIT

ok() { PASS=$((PASS + 1)); printf '  ok    %s\n' "$1"; }
bad() { FAIL=$((FAIL + 1)); printf '  FAIL  %s\n        %s\n' "$1" "$2"; }

# expect <description> <actual> <expected>
expect() {
    if [ "$2" = "$3" ]; then ok "$1"; else bad "$1" "expected [$3], got [$2]"; fi
}
# expect_has <description> <text> <substring>
expect_has() {
    if [[ "$2" == *"$3"* ]]; then ok "$1"; else bad "$1" "[$3] not found in: $(head -c 300 <<< "$2")"; fi
}

# start <name> <args...>: runs the example, waits for "listening on", sets URL and PID.
start() {
    local name=$1
    shift
    echo "== $name"
    "$BIN/$name" "$@" > "$TMP/$name.out" 2> "$TMP/$name.err" &
    PID=$!
    for _ in $(seq 100); do
        URL=$(sed -n 's/.*listening on \([^ ]*\).*/\1/p' "$TMP/$name.out" | head -1)
        [ -n "$URL" ] && return 0
        kill -0 "$PID" 2> /dev/null || break
        sleep 0.05
    done
    bad "$name starts" "no 'listening on' line; stderr: $(cat "$TMP/$name.err")"
    PID=""
    return 1
}

# stop <name>: SIGINT, then the exit status must be 0.
stop() {
    kill -INT "$PID"
    wait "$PID"
    expect "$1 exits cleanly on SIGINT" "$?" 0
    PID=""
}

status() { curl -s -o /dev/null -w '%{http_code}' "$@"; }

# ---- basic_http ----------------------------------------------------------------------
if start basic_http 0; then
    expect "GET / says hello" "$(curl -s "$URL/")" "Hello, world!"
    expect "a route parameter" "$(curl -s "$URL/greet/Ada")" "Hello, Ada!"
    expect "percent-decoded parameter" "$(curl -s "$URL/greet/Ada%20L")" "Hello, Ada L!"
    expect "POST / is 405" "$(status -X POST "$URL/")" 405
    expect_has "405 lists the allowed methods" "$(curl -si -X POST "$URL/")" "Allow: GET, HEAD, OPTIONS"
    stop basic_http
fi

# ---- https -----------------------------------------------------------------------------
if [ -x "$BIN/https" ]; then
    "$ROOT/scripts/gen-dev-cert.sh" "$TMP" > /dev/null 2>&1
    if start https "$TMP/cert.pem" "$TMP/key.pem" 0; then
        expect "HTTPS with the dev CA" "$(curl -s --cacert "$TMP/cert.pem" "$URL/")" "Hello over TLS!"
        expect_has "HSTS is sent" "$(curl -si --cacert "$TMP/cert.pem" "$URL/")" "Strict-Transport-Security: max-age=31536000"
        expect "an untrusted certificate is refused" "$(status "$URL/" ; echo " $?" | tr -d ' ')" "00060"
        expect "plain HTTP to the TLS port fails" "$(status "${URL/https/http}/" ; echo)" "000"
        stop https
    fi
    if "$BIN/https" "$TMP/missing.pem" "$TMP/key.pem" 0 > /dev/null 2>&1; then
        bad "a missing certificate is refused" "exit 0"
    else
        ok "a missing certificate is refused at startup"
    fi
fi

# ---- static_site ---------------------------------------------------------------------
WWW="$TMP/www"
mkdir -p "$WWW/docs"
printf '<h1>home</h1>' > "$WWW/index.html"
printf 'guide' > "$WWW/docs/guide.txt"
printf 'SECRET=1' > "$WWW/.env"
head -c 1000 /dev/urandom > "$WWW/big.bin"
if start static_site "$WWW" 0; then
    expect "index.html for /" "$(curl -s "$URL/")" "<h1>home</h1>"
    expect_has "a listing for a directory without index" "$(curl -s "$URL/docs/")" "guide.txt"
    expect "a byte range is 206" "$(status -H 'Range: bytes=0-99' "$URL/big.bin")" 206
    expect "the range has 100 bytes" "$(curl -s -H 'Range: bytes=0-99' "$URL/big.bin" | wc -c | tr -d ' ')" 100
    etag=$(curl -si "$URL/docs/guide.txt" | sed -n 's/^ETag: \(.*\)\r$/\1/p')
    expect "If-None-Match with the ETag is 304" "$(status -H "If-None-Match: $etag" "$URL/docs/guide.txt")" 304
    expect "dotfiles are 404" "$(status "$URL/.env")" 404
    expect "traversal is 404" "$(status --path-as-is "$URL/../../etc/passwd")" 404
    expect "encoded traversal is 404" "$(status --path-as-is "$URL/%2e%2e/%2e%2e/etc/passwd")" 404
    stop static_site
fi

# ---- json_api ------------------------------------------------------------------------
if start json_api 0; then
    J=(-H 'Content-Type: application/json')
    expect "an empty list" "$(curl -s "$URL/api/notes")" "[]"
    created=$(curl -si "${J[@]}" -d '{"title":"buy milk"}' "$URL/api/notes")
    expect_has "POST is 201" "$created" "HTTP/1.1 201"
    expect_has "with a Location" "$created" "Location: /api/notes/1"
    expect "GET it back" "$(curl -s "$URL/api/notes/1")" '{"id":1,"title":"buy milk","done":false}'
    expect "PUT updates" "$(curl -s -X PUT "${J[@]}" -d '{"done":true}' "$URL/api/notes/1")" '{"id":1,"title":"buy milk","done":true}'
    expect "wrong Content-Type is 415" "$(status -d '{"title":"x"}' "$URL/api/notes")" 415
    expect "invalid JSON is 400" "$(status "${J[@]}" -d '{"title":' "$URL/api/notes")" 400
    expect "duplicate keys are 400" "$(status "${J[@]}" -d '{"title":"a","title":"b"}' "$URL/api/notes")" 400
    expect "a wrong type is 400" "$(status "${J[@]}" -d '{"title":5}' "$URL/api/notes")" 400
    # JsonWriter escapes "<" as a \u escape, so a title can't close a <script> block.
    escaped=$(curl -s "${J[@]}" -d '{"title":"</script>\"x"}' "$URL/api/notes")
    expect_has "output is escaped" "$escaped" '003c/script'
    if [[ "$escaped" == *"</script>"* ]]; then bad "no raw </script> in output" "$escaped"; else ok "no raw </script> in output"; fi
    expect "a bad id is 404" "$(status "$URL/api/notes/01")" 404
    expect "DELETE is 204" "$(status -X DELETE "$URL/api/notes/1")" 204
    expect "then it's gone" "$(status "$URL/api/notes/1")" 404
    stop json_api
fi

# ---- file_download --------------------------------------------------------------------
if start file_download 0; then
    curl -s -D "$TMP/dl.headers" -o "$TMP/dl.bin" "$URL/download/2"
    expect "2 MiB downloaded" "$(wc -c < "$TMP/dl.bin" | tr -d ' ')" 2097152
    expect "the pattern starts right" "$(head -c 10 "$TMP/dl.bin")" "0123456789"
    expect_has "Content-Length is known" "$(cat "$TMP/dl.headers")" "Content-Length: 2097152"
    expect_has "as an attachment" "$(cat "$TMP/dl.headers")" 'filename="data-2MiB.bin"'
    expect "unknown length streams" "$(curl -s "$URL/countdown/3")" $'3\n2\n1\nliftoff'
    expect_has "with chunked encoding" "$(curl -si "$URL/countdown/3")" "Transfer-Encoding: chunked"
    expect "size 0 is 400" "$(status "$URL/download/0")" 400
    stop file_download
fi

# ---- worker_pool -----------------------------------------------------------------------
if start worker_pool 0 4 64; then
    t0=$(date +%s%N)
    pids=()
    for _ in $(seq 8); do curl -s -o /dev/null "$URL/slow?ms=400" & pids+=($!); done
    wait "${pids[@]}"
    ms=$((($(date +%s%N) - t0) / 1000000))
    # 8 x 400 ms on 4 workers: two waves (~800 ms); one at a time would be 3200 ms.
    if [ "$ms" -ge 750 ] && [ "$ms" -lt 2500 ]; then ok "8 slow requests on 4 workers took ${ms} ms (two waves)"
    else bad "8 slow requests on 4 workers" "took ${ms} ms, expected two waves (~800 ms)"; fi
    stop worker_pool
fi
if start worker_pool 0 1 1; then
    # 1 worker + a queue of 1: of 6 simultaneous slow requests, at most 2 fit.
    pids=()
    for i in $(seq 6); do
        curl -s -D "$TMP/wp.h.$i" -o /dev/null -w '%{http_code}\n' "$URL/slow?ms=500" > "$TMP/wp.code.$i" &
        pids+=($!)
    done
    wait "${pids[@]}"
    busy=$(cat "$TMP"/wp.code.* | grep -c 503)
    served=$(cat "$TMP"/wp.code.* | grep -c 200)
    if [ "$busy" -ge 1 ] && [ "$served" -ge 1 ]; then ok "a full queue answers 503 ($served served, $busy refused)"
    else bad "a full queue answers 503" "$served served, $busy refused"; fi
    expect_has "503 carries Retry-After" "$(cat "$TMP"/wp.h.*)" "Retry-After: 1"
    stop worker_pool
fi

# ---- middleware ------------------------------------------------------------------------
if start middleware 0 s3cret; then
    pub=$(curl -si "$URL/public")
    expect_has "the handler runs" "$pub" "anyone can read this"
    expect_has "custom middleware adds Server-Timing" "$pub" "Server-Timing: app;dur="
    expect_has "built-in adds X-Request-Id" "$pub" "X-Request-Id: "
    expect "admin without a key is 401" "$(status "$URL/admin/stats")" 401
    expect "admin with a wrong key is 401" "$(status -H 'X-Api-Key: s3cre' "$URL/admin/stats")" 401
    expect "admin with the key" "$(curl -s -H 'X-Api-Key: s3cret' "$URL/admin/stats")" "caller: admin"
    expect_has "CORS for an allowed origin" "$(curl -si -H 'Origin: https://app.example' "$URL/public")" "Access-Control-Allow-Origin: https://app.example"
    codes=$(for _ in $(seq 30); do status "$URL/public"; echo; done)
    expect_has "the rate limit answers 429" "$codes" 429
    stop middleware
fi

# ---- metrics ---------------------------------------------------------------------------
if start metrics 0; then
    expect "an order is 201" "$(status -X POST "$URL/orders?result=ok")" 201
    expect "a declined order is 200" "$(status -X POST "$URL/orders?result=declined")" 200
    m=$(curl -s "$URL/metrics")
    expect_has "business counter (ok)" "$m" 'shop_orders_total{result="ok"} 1'
    expect_has "business counter (declined)" "$m" 'shop_orders_total{result="declined"} 1'
    expect_has "histogram count" "$m" "shop_checkout_seconds_count 2"
    expect_has "scrape-time gauge" "$m" "shop_open_carts 2"
    expect_has "built-in HTTP metrics" "$m" 'hs_http_requests_total{method="POST",code="201"} 1'
    expect_has "server metrics" "$m" "hs_connections_accepted_total"
    stop metrics
    expect_has "access log line" "$(cat "$TMP/metrics.err")" "msg=request method=POST path=/orders"
    expect_has "business log line" "$(cat "$TMP/metrics.err")" "msg=order result=declined"
fi

# ---- the two older examples ---------------------------------------------------------------
if start http_hello 0; then
    expect_has "http_hello greets" "$(curl -s "$URL/hello?name=smoke")" "smoke"
    stop http_hello
fi
if start echo_server 0; then
    port=${URL##*:}
    reply=$(exec 3<> "/dev/tcp/127.0.0.1/$port"; printf 'ping\n' >&3; head -c 5 <&3)
    expect "echo_server echoes" "$reply" "ping"
    stop echo_server
fi

echo
echo "$PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
