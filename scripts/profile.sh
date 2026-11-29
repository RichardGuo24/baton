#!/usr/bin/env bash
# CPU profile of baton-server under load. Runs INSIDE the dev container; use `scripts/dev.sh perf`,
# which builds Release and starts the container with --privileged (perf needs it).
#
#   scripts/profile.sh [--wal]     no WAL by default (CPU-bound); --wal profiles durable mode
#
# perf comes from Ubuntu's linux-tools package, installed here on each run rather than baked into
# the dev image: it's a one-off tool, not a project dependency. Docker Desktop's kernel exposes
# software events only, so we sample `cpu-clock`.
set -euo pipefail
SERVER=/build-release/server/baton-server
OUT=${OUT:-/tmp/baton-perf}
mkdir -p "$OUT"
MODE=(--no-wal)
[[ "${1:-}" == "--wal" ]] && MODE=(--wal "$OUT/profile.wal")

if ! ls /usr/lib/linux-tools/*/perf >/dev/null 2>&1; then
    echo "installing perf (linux-tools-generic)..."
    apt-get update -qq >/dev/null && apt-get install -y -qq linux-tools-generic >/dev/null
fi
PERF=$(ls /usr/lib/linux-tools/*/perf | head -1)

"$SERVER" --host 127.0.0.1 --port 7300 "${MODE[@]}" 2>/dev/null &
PID=$!
sleep 0.5
"$PERF" record -F 1999 -e cpu-clock -p "$PID" -o "$OUT/perf.data" -- sleep 9 >/dev/null 2>&1 &
python3 /baton/scripts/loadgen.py --port 7300 --connections 64 --duration 8 --warmup 0.5
wait %2 || true
kill "$PID"
"$PERF" report -i "$OUT/perf.data" --no-children --sort dso,symbol --stdio 2>/dev/null \
    >"$OUT/report.txt"

# Group symbols into a few buckets; the full report is in $OUT/report.txt.
python3 - "$OUT/report.txt" <<'PY'
import re, sys
cats = {}
for line in open(sys.argv[1]):
    m = re.match(r"\s*([\d.]+)%\s+(\S+)\s+\[(.)\]\s+(.*)", line)
    if not m:
        continue
    pct, dso, kind, sym = float(m.group(1)), m.group(2), m.group(3), m.group(4)
    if kind == "k": key = "kernel (TCP, epoll, syscalls)"
    elif "nlohmann" in sym and "baton::" not in sym: key = "JSON parse + serialize"
    elif re.search(r"malloc|free|operator new|operator delete|_int_|arena", sym): key = "memory allocation"
    elif "baton::" in sym: key = "Baton code"
    elif dso.startswith("libc"): key = "other libc"
    elif dso.startswith("libstdc++"): key = "libstdc++"
    else: key = f"other / unresolved ({dso})"
    cats[key] = cats.get(key, 0) + pct
for k, v in sorted(cats.items(), key=lambda kv: -kv[1]):
    print(f"{v:5.1f}%  {k}")
PY
echo "full report: $OUT/report.txt"
