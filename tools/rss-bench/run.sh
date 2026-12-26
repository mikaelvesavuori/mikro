#!/usr/bin/env bash
# rss-bench — measure mikro's memory growth under sustained load.
#
#   ./tools/rss-bench/run.sh [bare|work] [vus] [duration] [MIKRO env vars...]
#
# Examples:
#   ./tools/rss-bench/run.sh bare 100 3m
#   ./tools/rss-bench/run.sh work 200 5m MIKRO_GC_EAGER=1
#   ./tools/rss-bench/run.sh work 100 3m MIKRO_GC_TRACE=1
#
# What it does: starts the bench server (build/mikro must exist), polls
# the OS for rss/peak/fd every second, drives k6 at the server, then
# keeps sampling a 20s idle tail (this is what separates "rooted
# retention" from "allocator/slab high-water"). Prints a summary and
# the paths to the raw logs.
#
# Reading the outcome:
#   - heapUsed drops back after the load stops, rss stays high  -> allocator/slab retention (not a leak)
#   - heapUsed stays high after the load stops                  -> rooted managed retention (runtime bug or app state)
#   - heapUsed and rss both fall back                           -> no growth; the 10 GB claim needs another look
set -euo pipefail

MODE=${1:-bare}; VUS=${2:-100}; DURATION=${3:-3m}; shift 3 || true
PORT=${PORT:-18300}
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
BIN="$ROOT/build/mikro"
T=$(mktemp -d /private/var/folders/zh/0s4r1tl545g8c4svsjw1dn0r0000gn/T/opencode/rss-bench-XXXX)

[ -x "$BIN" ] || { echo "build/mikro missing — run make first" >&2; exit 1; }
command -v k6 >/dev/null || { echo "k6 not found" >&2; exit 1; }

echo "rss-bench: mode=$MODE vus=$VUS duration=$DURATION extra-env: $*"
echo "logs -> $T"

SRV=
if [ $# -gt 0 ]; then
  env "$@" "$BIN" "$ROOT/tools/rss-bench/bench-server.mjs" "$PORT" "$MODE" > "$T/server.log" 2>&1 &
  SRV=$!
else
  "$BIN" "$ROOT/tools/rss-bench/bench-server.mjs" "$PORT" "$MODE" > "$T/server.log" 2>&1 &
  SRV=$!
fi
trap 'kill $SRV 2>/dev/null || true' EXIT

python3 "$ROOT/tools/rss-bench/sampler.py" "$SRV" "$T/os.csv" 1 &
SMP=$!
sleep 1

MODE=$MODE VUS=$VUS DURATION=$DURATION TARGET_URL="http://127.0.0.1:$PORT/" \
  k6 run "$ROOT/tools/rss-bench/bench.js" > "$T/k6.log" 2>&1 || true

echo "load done; sampling 20s idle tail..."
sleep 20
kill $SMP 2>/dev/null || true
kill $SRV 2>/dev/null || true
wait $SRV 2>/dev/null || true

python3 - "$T" <<'EOF'
import csv, sys
t = sys.argv[1]
rows = list(csv.DictReader(open(f"{t}/os.csv")))
rss = [int(r["rss_kb"]) for r in rows]
fds = [int(r["fds"]) for r in rows]
peak_hwm = max(int(r["hwm_kb"]) for r in rows)
print()
print(f"OS rss:    first={rss[0] // 1024} MB  peak={max(rss) // 1024} MB  last={rss[-1] // 1024} MB  hwm={peak_hwm // 1024} MB")
print(f"fds:       first={fds[0]}  peak={max(fds)}  last={fds[-1]}")
mem = [l for l in open(f"{t}/server.log") if l.startswith("[mem]")]
for l in mem[::max(1, len(mem) // 6)][-6:]:
    print(l.rstrip())
print()
print(f"raw logs: {t}/server.log  {t}/os.csv  {t}/k6.log")
print("verdict: see the table in tools/rss-bench/run.sh — heapUsed falls vs rss doesn't = allocator retention;")
print("         heapUsed stays high = rooted retention; GC_TRACE log shows the live-node curve.")
EOF
