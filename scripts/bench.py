#!/usr/bin/env python3
"""Run Baton's benchmarks and print a results table. Every number printed was measured here.

  python3 scripts/bench.py                       # all benchmarks, ~3 minutes
  python3 scripts/bench.py --quick               # shorter runs, for checking the script works
  BATON_SERVER=/path/to/release/baton-server python3 scripts/bench.py --json out.json

Run it against a Release build (scripts/dev.sh bench does both): sanitizers would dominate.

Benchmarks (docs/design.md, "Benchmarks to report"):
  1. Throughput and claim latency: scripts/loadgen.py at several connection counts, durable
     with group commit (the default), durable with --no-group-commit (one fsync per write), and
     --no-wal (no disk at all) as the ceiling. Each run also records the server's CPU use, read
     from /proc, to show whether the server or the Python client was the bottleneck.
  2. Recovery time: logs of 10k, 100k and 1M records (written directly, in the server's format),
     timed from process start to "listening".
  3. Lease reclaim lateness: how long after a lease's expiry time the server actually expired it,
     read from the log (Expire record ts minus the Claim record's expiry), so polling clients
     can't wake the loop early and flatter the result.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import signal
import statistics
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import loadgen  # noqa: E402
from test_server import SERVER, Client  # noqa: E402

CLK_TCK = os.sysconf("SC_CLK_TCK")


def start_server(args: list[str]) -> tuple[subprocess.Popen, int, float]:
    """Start baton-server; return (process, port, seconds from exec to "listening")."""
    t0 = time.perf_counter()
    proc = subprocess.Popen([SERVER, "--host", "127.0.0.1", "--port", "0", *args],
                            stderr=subprocess.PIPE, text=True)
    assert proc.stderr is not None
    while True:
        line = proc.stderr.readline()
        if not line:
            raise RuntimeError(f"server exited: {proc.wait()}")
        m = re.search(r"listening on [\d.]+:(\d+)", line)
        if m:
            return proc, int(m.group(1)), time.perf_counter() - t0


def stop_server(proc: subprocess.Popen) -> str:
    proc.send_signal(signal.SIGTERM)
    _, err = proc.communicate(timeout=30)
    return err


def cpu_seconds(pid: int) -> float:
    fields = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()
    return (int(fields[11]) + int(fields[12])) / CLK_TCK  # utime + stime


# ---- 1. throughput and latency ----

def bench_throughput(conns_list: list[int], duration: float, tmp: str) -> list[dict]:
    rows = []
    modes = [("group commit", ["--wal", None]),
             ("fsync per write", ["--wal", None, "--no-group-commit"]),
             ("no WAL", ["--no-wal"])]
    for mode, template in modes:
        for conns in conns_list:
            wal = os.path.join(tmp, f"tp-{mode.replace(' ', '-')}-{conns}.wal")
            argv = [wal if a is None else a for a in template]
            proc, port, _ = start_server(argv)
            cpu0, t0 = cpu_seconds(proc.pid), time.monotonic()
            r = loadgen.run("127.0.0.1", port, conns, min(conns, 8), duration, warmup=1.0)
            cpu = (cpu_seconds(proc.pid) - cpu0) / (time.monotonic() - t0)
            err = stop_server(proc)
            m = re.search(r"wal: (\d+) records in (\d+) fsyncs", err)
            r.update(mode=mode, server_cpu=cpu,
                     records_per_fsync=(int(m.group(1)) / max(1, int(m.group(2)))) if m else None)
            rows.append(r)
            print(f"  {mode:16} {conns:4} conns: {r['claims_per_s']:8.0f} claims/s  "
                  f"p50 {r['p50_us']:7.0f} us  p99 {r['p99_us']:7.0f} us  "
                  f"server CPU {cpu:4.0%}"
                  + (f"  {r['records_per_fsync']:.1f} records/fsync" if m else ""), flush=True)
    return rows


# ---- 2. recovery ----

def record(rtype: int, payload: dict) -> bytes:
    body = bytes([rtype]) + json.dumps(payload, separators=(",", ":")).encode()
    return struct.pack("<II", len(body), zlib.crc32(body)) + body


def write_log(path: str, n_records: int) -> None:
    """A realistic mix: each task is created, claimed with a path, noted, and completed."""
    ts = 1_800_000_000_000
    with open(path, "wb") as f:
        tid, written = 0, 0
        while written < n_records:
            tid += 1
            steps = [
                (1, {"id": tid, "title": f"task {tid}", "description": "", "ts": ts}),
                (2, {"task": tid, "agent": "a", "paths": [f"src/m{tid % 97}/"],
                     "expiry": ts + 60_000, "ts": ts}),
                (4, {"task": tid, "agent": "a", "text": "progress", "ts": ts}),
                (5, {"task": tid, "agent": "a", "summary": "done", "ts": ts}),
            ]
            for rtype, payload in steps[: n_records - written]:
                f.write(record(rtype, payload))
                written += 1
            ts += 1


def bench_recovery(sizes: list[int], tmp: str, repeats: int) -> list[dict]:
    rows = []
    for n in sizes:
        path = os.path.join(tmp, f"recovery-{n}.wal")
        write_log(path, n)
        times = []
        for _ in range(repeats):
            proc, _, took = start_server(["--wal", path])
            stop_server(proc)
            times.append(took)
        row = {"records": n, "bytes": os.path.getsize(path), "median_s": statistics.median(times),
               "min_s": min(times), "max_s": max(times)}
        rows.append(row)
        print(f"  {n:>9} records ({row['bytes'] / 1e6:6.1f} MB): median {row['median_s']:.3f} s "
              f"(min {row['min_s']:.3f}, max {row['max_s']:.3f}, {repeats} runs)", flush=True)
    return rows


# ---- 3. reclaim lateness ----

def read_log(path: str) -> list[tuple[int, dict]]:
    data, off, out = Path(path).read_bytes(), 0, []
    while off + 8 <= len(data):
        length, _ = struct.unpack_from("<II", data, off)
        body = data[off + 8: off + 8 + length]
        out.append((body[0], json.loads(body[1:])))
        off += 8 + length
    return out


def bench_reclaim(trials: int, lease_ms: int, tmp: str) -> dict:
    path = os.path.join(tmp, "reclaim.wal")
    proc, port, _ = start_server(["--wal", path, "--lease-ms", str(lease_ms)])
    c = Client(port)
    for i in range(trials):
        c.call("create", title=f"t{i}")
        c.call("claim", agent=f"a{i}", task=i + 1)
        # Then go quiet: nothing else talks to the server while this lease runs out.
        time.sleep(lease_ms / 1000 + 0.2)
    c.close()
    stop_server(proc)
    expiry = {}
    late = []
    for rtype, p in read_log(path):
        if rtype == 2:
            expiry[p["task"]] = p["expiry"]
        elif rtype == 7:
            late.append(p["ts"] - expiry[p["task"]])
    late.sort()
    row = {"lease_ms": lease_ms, "trials": len(late), "p50_ms": statistics.median(late),
           "max_ms": max(late), "min_ms": min(late)}
    print(f"  lease {lease_ms} ms, {len(late)} trials: expired {row['min_ms']}-{row['max_ms']} ms "
          f"after the expiry time (median {row['p50_ms']} ms)", flush=True)
    return row


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument("--quick", action="store_true")
    ap.add_argument("--json", help="also write results here")
    args = ap.parse_args()
    if not Path(SERVER).exists():
        sys.exit(f"server binary not found at {SERVER}; build it or set BATON_SERVER")

    q = args.quick
    results = {"server": SERVER}
    with tempfile.TemporaryDirectory(prefix="baton-bench-") as tmp:
        print("Throughput and claim latency (create + claim + complete per loop):")
        results["throughput"] = bench_throughput([1, 8, 64] if q else [1, 8, 32, 128],
                                                 2.0 if q else 10.0, tmp)
        print("Recovery (process start to listening):")
        results["recovery"] = bench_recovery([10_000, 100_000] if q else
                                             [10_000, 100_000, 1_000_000], tmp, 1 if q else 3)
        print("Lease reclaim lateness (from the log):")
        results["reclaim"] = bench_reclaim(5 if q else 20, 500, tmp)
    if args.json:
        Path(args.json).write_text(json.dumps(results, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
