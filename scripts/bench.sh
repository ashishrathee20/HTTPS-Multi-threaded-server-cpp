#!/usr/bin/env bash
# End-to-end HTTP load tests with wrk. Records the environment and every raw wrk output
# next to a summary, so each published number can be traced and reproduced.
#
#   scripts/bench.sh [seconds-per-run] [repetitions]      (defaults: 10 and 3)
#
# Needs: wrk (sudo apt install wrk). Optional: nginx, as a reference point.
# Output: benchmarks/results/<UTC timestamp>/{env.txt, summary.csv, raw/, www/}
#
# Method:
#   - Release build (`bench` preset).
#   - Server and load generator are pinned to disjoint physical cores (taskset), so
#     they don't compete for the same CPUs. Each gets half the cores.
#   - Each run: 2 s warm-up (discarded), then the measured run. Every case is repeated
#     and the summary reports the median run (by requests/s) with its latency.
#   - Everything runs over loopback on one machine: this measures the server's CPU
#     cost per request, not network behavior.

set -euo pipefail

DURATION=${1:-10}
REPS=${2:-3}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

command -v wrk > /dev/null || { echo "wrk not found: sudo apt install wrk" >&2; exit 1; }
HAVE_NGINX=0
command -v nginx > /dev/null && HAVE_NGINX=1

OUT="$ROOT/benchmarks/results/$(date -u +%Y%m%dT%H%M%SZ)"
mkdir -p "$OUT/raw" "$OUT/www"
BIN="$ROOT/build/bench/benchmarks"

echo "== building (bench preset)"
cmake --preset bench > "$OUT/build.log" 2>&1
cmake --build --preset bench >> "$OUT/build.log" 2>&1

# ---- CPU split: first half of the physical cores for the server, rest for wrk ----------
CORES=$(lscpu -p=CORE | grep -v '^#' | sort -un | wc -l)
HALF=$((CORES / 2))
SERVER_CPUS=$(lscpu -p=CPU,CORE | grep -v '^#' | awk -F, -v h="$HALF" '$2 < h {print $1}' | paste -sd,)
CLIENT_CPUS=$(lscpu -p=CPU,CORE | grep -v '^#' | awk -F, -v h="$HALF" '$2 >= h {print $1}' | paste -sd,)
CLIENT_THREADS=$(echo "$CLIENT_CPUS" | tr ',' '\n' | wc -l)

# ---- environment ----------------------------------------------------------------------
{
    echo "date:        $(date -u +%Y-%m-%dT%H:%M:%SZ)"
    echo "git:         $(git rev-parse --short HEAD)$(git diff --quiet || echo ' (uncommitted changes)')"
    echo "kernel:      $(uname -sr)"
    grep -qi microsoft /proc/version && echo "platform:    WSL2 (Hyper-V VM on Windows)"
    echo "cpu:         $(lscpu | sed -n 's/^Model name: *//p')"
    echo "cores:       $CORES physical, $(nproc) logical"
    echo "server cpus: $SERVER_CPUS"
    echo "client cpus: $CLIENT_CPUS (wrk -t$CLIENT_THREADS)"
    echo "memory:      $(free -h | awk '/Mem:/ {print $2}')"
    echo "compiler:    $(c++ --version | head -1)"
    echo "build type:  $(grep -m1 CMAKE_BUILD_TYPE build/bench/CMakeCache.txt)"
    echo "flags:       $(grep -m1 '^CMAKE_CXX_FLAGS_RELEASE' build/bench/CMakeCache.txt)"
    echo "wrk:         $(wrk --version 2>&1 | head -1)"
    [ "$HAVE_NGINX" = 1 ] && echo "nginx:       $(nginx -v 2>&1)"
    echo "duration:    ${DURATION}s per run, $REPS repetitions, 2 s warm-up"
    echo
    lscpu
} > "$OUT/env.txt"

# ---- files ------------------------------------------------------------------------------
head -c 1024 /dev/urandom > "$OUT/www/1k.bin"
head -c 65536 /dev/urandom > "$OUT/www/64k.bin"
head -c 1048576 /dev/urandom > "$OUT/www/1m.bin"

# ---- nginx config (run as this user, on its own port, nothing in /etc touched) ----------
nginx_conf() {  # <workers> <port>
    mkdir -p "$OUT/nginx/tmp"
    cat > "$OUT/nginx/nginx.conf" << EOF
worker_processes $1;
daemon off;
pid $OUT/nginx/nginx.pid;
error_log $OUT/nginx/error.log warn;
events { worker_connections 8192; }
http {
    access_log off;
    sendfile on;
    tcp_nopush on;
    tcp_nodelay on;
    keepalive_requests 10000000;
    keepalive_timeout 65;
    client_body_temp_path $OUT/nginx/tmp;
    proxy_temp_path $OUT/nginx/tmp;
    fastcgi_temp_path $OUT/nginx/tmp;
    uwsgi_temp_path $OUT/nginx/tmp;
    scgi_temp_path $OUT/nginx/tmp;
    types { application/octet-stream bin; }
    server {
        listen 127.0.0.1:$2;
        location = /plaintext { default_type text/plain; return 200 "Hello, World!"; }
        location /static/ { alias $OUT/www/; }
    }
}
EOF
}

# ---- one measured case --------------------------------------------------------------------
PORT=18300
echo "case,server,workers,connections,path,rep,requests_per_sec,p50_us,p99_us,non_2xx,socket_errors" \
    > "$OUT/runs.csv"

to_us() {  # wrk prints 812.00us / 1.23ms / 2.01s
    awk -v v="$1" 'BEGIN {
        n = v + 0
        if (v ~ /us$/) print n; else if (v ~ /ms$/) print n * 1000; else if (v ~ /s$/) print n * 1000000; else print n
    }'
}

wait_for_port() {
    for _ in $(seq 100); do
        curl -s -o /dev/null "http://127.0.0.1:$1/plaintext" && return 0
        sleep 0.05
    done
    echo "server on port $1 did not start" >&2
    return 1
}

# run_case <case> <server-label> <workers> <connections> <path> <command...>
run_case() {
    local name=$1 label=$2 workers=$3 conns=$4 path=$5
    shift 5
    for rep in $(seq "$REPS"); do
        PORT=$((PORT + 1))
        local cmd=("${@//@PORT@/$PORT}")
        if [ "$label" = nginx ]; then nginx_conf "$workers" "$PORT"; fi
        taskset -c "$SERVER_CPUS" "${cmd[@]}" > "$OUT/raw/$name.rep$rep.server.txt" 2>&1 &
        local pid=$!
        wait_for_port "$PORT"
        local url="http://127.0.0.1:$PORT$path"
        taskset -c "$CLIENT_CPUS" wrk -t"$CLIENT_THREADS" -c"$conns" -d2s "$url" > /dev/null 2>&1
        taskset -c "$CLIENT_CPUS" wrk -t"$CLIENT_THREADS" -c"$conns" -d"${DURATION}s" --latency \
            "$url" > "$OUT/raw/$name.rep$rep.wrk.txt" 2>&1
        kill -INT "$pid" 2> /dev/null || true
        [ "$label" = nginx ] && kill -QUIT "$pid" 2> /dev/null || true
        wait "$pid" 2> /dev/null || true

        local f="$OUT/raw/$name.rep$rep.wrk.txt"
        local rps p50 p99 non2xx sockerr
        rps=$(awk '/^Requests\/sec:/ {print $2}' "$f")
        p50=$(to_us "$(awk '$1 == "50%" {print $2}' "$f")")
        p99=$(to_us "$(awk '$1 == "99%" {print $2}' "$f")")
        non2xx=$(awk '/Non-2xx or 3xx responses:/ {print $NF}' "$f")
        sockerr=$(awk '/Socket errors:/ {gsub(",", ""); print $4 + $6 + $8 + $10}' "$f")
        echo "$name,$label,$workers,$conns,$path,$rep,${rps:-0},${p50:-0},${p99:-0},${non2xx:-0},${sockerr:-0}" \
            >> "$OUT/runs.csv"
        printf "  %-28s rep %s  %12s req/s  p50 %8s us  p99 %8s us\n" "$name" "$rep" "${rps:-?}" "${p50:-?}" "${p99:-?}"
    done
}

HS=("$BIN/hs_bench_server" @PORT@)
WWW="$OUT/www"

echo "== 1. scaling: /plaintext, 256 connections, 1-$((HALF * 2)) threads"
for w in 1 2 4 8; do
    [ "$w" -gt "$((HALF * 2))" ] && continue
    run_case "loop-w$w" hs-event-loop "$w" 256 /plaintext "${HS[@]}" "$w" 0 "$WWW"
    run_case "pool-w$w" hs-thread-pool "$w" 256 /plaintext "${HS[@]}" "$w" "$w" "$WWW"
    if [ "$HAVE_NGINX" = 1 ]; then
        run_case "nginx-w$w" nginx "$w" 256 /plaintext nginx -p "$OUT/nginx" -c "$OUT/nginx/nginx.conf" -e "$OUT/nginx/error.log"
    fi
done

W=$((HALF * 2 < 8 ? HALF * 2 : 8))
echo "== 2. thread-per-connection baseline vs event loop ($W I/O threads), by connection count"
for c in 64 1024; do
    run_case "threaded-c$c" thread-per-conn "$c" "$c" /plaintext "$BIN/hs_threaded_server" @PORT@ 100000 "$WWW"
    run_case "loop-c$c" hs-event-loop "$W" "$c" /plaintext "${HS[@]}" "$W" 0 "$WWW"
done

echo "== 3. metrics middleware cost ($W I/O threads)"
run_case "loop-metrics" hs-event-loop+metrics "$W" 256 /plaintext "${HS[@]}" "$W" 0 "$WWW" metrics

echo "== 4. static files ($W I/O threads), with and without the file cache"
for f in 1k 64k 1m; do
    run_case "static-$f" hs-event-loop "$W" 64 "/static/$f.bin" "${HS[@]}" "$W" 0 "$WWW"
    run_case "static-$f-cache" hs-event-loop+cache "$W" 64 "/static/$f.bin" "${HS[@]}" "$W" 0 "$WWW" cache
    if [ "$HAVE_NGINX" = 1 ]; then
        run_case "static-$f-nginx" nginx "$W" 64 "/static/$f.bin" nginx -p "$OUT/nginx" -c "$OUT/nginx/nginx.conf" -e "$OUT/nginx/error.log"
    fi
done

# ---- summary: the median run of each case ---------------------------------------------
python3 - "$OUT/runs.csv" "$OUT/summary.csv" << 'EOF'
import csv, sys, statistics
rows = list(csv.DictReader(open(sys.argv[1])))
cases = {}
for r in rows:
    cases.setdefault(r["case"], []).append(r)
with open(sys.argv[2], "w", newline="") as f:
    w = csv.writer(f)
    w.writerow(["case", "server", "workers", "connections", "path", "median_rps", "min_rps", "max_rps",
                "p50_us", "p99_us", "non_2xx", "socket_errors"])
    for name, rs in cases.items():
        rs.sort(key=lambda r: float(r["requests_per_sec"]))
        mid = rs[len(rs) // 2]
        w.writerow([name, mid["server"], mid["workers"], mid["connections"], mid["path"],
                    round(float(mid["requests_per_sec"])), round(float(rs[0]["requests_per_sec"])),
                    round(float(rs[-1]["requests_per_sec"])), mid["p50_us"], mid["p99_us"],
                    sum(int(float(r["non_2xx"])) for r in rs), sum(int(float(r["socket_errors"])) for r in rs)])
EOF

echo
column -s, -t < "$OUT/summary.csv"
echo
echo "results: $OUT"
