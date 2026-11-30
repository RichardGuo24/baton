#!/usr/bin/env python3
"""Load generator for baton-server: many connections, each running claim-then-complete in a loop.

  python3 scripts/loadgen.py --port 7000 --connections 64 --duration 10
  python3 scripts/loadgen.py --port 7000 --connections 1 --duration 5 --json

What one connection does, over and over:
    create a task  ->  claim it (timed)  ->  complete it
Every task is its own, so claims never contend: this measures the server's request path (parse,
prepare, apply, WAL append, group commit, reply), not lock or task contention. "Claims per
second" is successful claims divided by the measured duration. Latency is client-side: from
just before the claim request is written to the socket until its reply line has been read, so
it includes the client's own overhead and the loopback round trip.

Processes, not threads: one Python process can't drive many connections fast enough to load a
C++ server (the GIL), so `--processes` workers each run `connections / processes` connections
with asyncio. A short warm-up is excluded from the numbers.

Prints a summary, or one JSON object with --json (used by scripts/bench.py).
Standard library only.
"""

from __future__ import annotations

import argparse
import asyncio
import json
import multiprocessing as mp
import os
import sys
import time


async def run_connection(host: str, port: int, agent: str, start_at: float, measure_from: float,
                         stop_at: float, out: dict) -> None:
    reader, writer = await asyncio.open_connection(host, port)
    req_id = 0

    async def call(op: str, **fields) -> dict:
        nonlocal req_id
        req_id += 1
        writer.write((json.dumps({"req_id": req_id, "op": op, **fields}) + "\n").encode())
        await writer.drain()
        line = await reader.readline()
        if not line:
            raise ConnectionError("server closed the connection")
        return json.loads(line)

    while time.monotonic() < start_at:
        await asyncio.sleep(0.001)
    try:
        while True:
            now = time.monotonic()
            if now >= stop_at:
                break
            r = await call("create", title=agent)
            tid = r["task"]["id"]
            t0 = time.perf_counter()
            r = await call("claim", agent=agent, task=tid)
            dt = time.perf_counter() - t0
            if not r["ok"]:
                out["errors"] += 1
                continue
            r2 = await call("complete", agent=agent, task=tid, text="done")
            if not r2["ok"]:
                out["errors"] += 1
            if now >= measure_from:  # skip warm-up
                out["claims"] += 1
                out["latencies_us"].append(dt * 1e6)
    finally:
        writer.close()


def worker(host: str, port: int, conns: int, wid: int, start_at: float, warmup: float,
           duration: float, q: mp.Queue) -> None:
    out = {"claims": 0, "errors": 0, "latencies_us": []}
    measure_from = start_at + warmup
    stop_at = measure_from + duration

    async def main() -> None:
        await asyncio.gather(*(run_connection(host, port, f"lg{wid}-{i}", start_at, measure_from,
                                              stop_at, out) for i in range(conns)))

    try:
        asyncio.run(main())
    except Exception as e:  # report instead of hanging the parent
        out["fatal"] = repr(e)
    q.put(out)


def percentile(sorted_vals: list[float], p: float) -> float:
    if not sorted_vals:
        return float("nan")
    k = min(len(sorted_vals) - 1, max(0, round(p / 100 * (len(sorted_vals) - 1))))
    return sorted_vals[k]


def run(host: str, port: int, connections: int, processes: int, duration: float,
        warmup: float) -> dict:
    processes = max(1, min(processes, connections))
    per = [connections // processes + (1 if i < connections % processes else 0)
           for i in range(processes)]
    q: mp.Queue = mp.Queue()
    start_at = time.monotonic() + 0.5  # let every process connect before the clock starts
    procs = [mp.Process(target=worker, args=(host, port, n, i, start_at, warmup, duration, q))
             for i, n in enumerate(per)]
    for p in procs:
        p.start()
    results = [q.get(timeout=duration + warmup + 60) for _ in procs]
    for p in procs:
        p.join()
    fatal = [r["fatal"] for r in results if "fatal" in r]
    if fatal:
        raise RuntimeError(f"load worker failed: {fatal[0]}")
    lat = sorted(x for r in results for x in r["latencies_us"])
    claims = sum(r["claims"] for r in results)
    return {
        "connections": connections,
        "processes": processes,
        "duration_s": duration,
        "claims": claims,
        "errors": sum(r["errors"] for r in results),
        "claims_per_s": claims / duration,
        "p50_us": percentile(lat, 50),
        "p99_us": percentile(lat, 99),
        "p999_us": percentile(lat, 99.9),
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=7000)
    ap.add_argument("--connections", type=int, default=32)
    ap.add_argument("--processes", type=int, default=min(8, os.cpu_count() or 1))
    ap.add_argument("--duration", type=float, default=10.0, help="measured seconds")
    ap.add_argument("--warmup", type=float, default=1.0, help="unmeasured seconds first")
    ap.add_argument("--json", action="store_true")
    args = ap.parse_args()
    r = run(args.host, args.port, args.connections, args.processes, args.duration, args.warmup)
    if args.json:
        print(json.dumps(r))
    else:
        print(f"{r['connections']} connections, {r['processes']} processes, {r['duration_s']} s: "
              f"{r['claims_per_s']:.0f} claims/s, claim latency p50 {r['p50_us']:.0f} us, "
              f"p99 {r['p99_us']:.0f} us, p99.9 {r['p999_us']:.0f} us, {r['errors']} errors")
    return 1 if r["errors"] else 0


if __name__ == "__main__":
    sys.exit(main())
