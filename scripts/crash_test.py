#!/usr/bin/env python3
"""Crash test: run load against baton-server, kill -9 it at a random moment, restart, check.

  python3 scripts/crash_test.py                  # 100 kills, build/server/baton-server
  python3 scripts/crash_test.py --kills 10 --seed 7
  BATON_SERVER=/path/to/baton-server python3 scripts/crash_test.py

Every round:
  1. Start the server on the same WAL file as the round before.
  2. Check the invariants (docs/design.md, "Testing and benchmarks") against what the server
     replayed, using a ledger of every reply that said "ok", across ALL earlier rounds.
  3. Start several workers. Each loops: create a task, claim a recently created one (often one
     that other workers are racing for too), complete it if the claim won.
  4. After a random delay, kill -9 the server. No shutdown code runs, so replies the server was
     about to send are lost, and whatever the last fsync covered is all that is on disk.
  5. Sometimes, also append half a record to the log. kill -9 alone almost never leaves a torn
     record (one write() on a regular file finishes before the process dies), so this is how we
     make sure the torn-tail path gets exercised. Those bytes were never acknowledged.

What "ok" must mean, whatever the moment of the kill:
  - Every acknowledged create still exists (and ids have no gaps).
  - Every acknowledged claim is still held by that agent, or done by that agent.
  - No task was ever acknowledged as claimed twice. (Until week 3 a claim never expires, so a
    second winning claim is always a double claim.)
  - Every acknowledged complete is still done, with that agent's summary.

Unacknowledged requests may or may not have survived; both are fine.

Standard library only. Linux only (the server uses epoll).
"""

from __future__ import annotations

import argparse
import os
import random
import shutil
import signal
import sys
import tempfile
import threading
import time
from dataclasses import dataclass, field
from pathlib import Path

# Reuse the harness from the end-to-end tests: Server starts baton-server on a free port and
# keeps its stderr; Client speaks the line protocol; encode_record is an independent (Python,
# zlib) implementation of the WAL record format.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_server import RECORD_CREATE, SERVER, Client, Server, encode_record  # noqa: E402


@dataclass
class Ledger:
    """Everything the server acknowledged, across every round. Shared by worker threads."""

    lock: threading.Lock = field(default_factory=threading.Lock)
    created: dict[int, str] = field(default_factory=dict)  # task id -> title
    claimed: dict[int, str] = field(default_factory=dict)  # task id -> agent
    completed: dict[int, str] = field(default_factory=dict)  # task id -> summary
    recent: list[int] = field(default_factory=list)  # ids workers pick claims from
    violations: list[str] = field(default_factory=list)


def worker(port: int, n: int, ledger: Ledger, rng: random.Random) -> None:
    agent = f"agent-{n}"
    try:
        c = Client(port)
    except OSError:
        return  # the server was killed before we connected
    seq = 0
    try:
        while True:
            seq += 1
            title = f"{agent}-{seq}"
            r = c.call("create", title=title)
            if r["ok"]:
                tid = r["task"]["id"]
                with ledger.lock:
                    ledger.created[tid] = title
                    ledger.recent = (ledger.recent + [tid])[-8:]

            # Claim one of the last few tasks anyone created, so workers race for the same ids.
            with ledger.lock:
                if not ledger.recent:
                    continue
                target = rng.choice(ledger.recent)
            r = c.call("claim", agent=agent, task=target)
            if not r["ok"]:
                continue  # TASK_TAKEN etc.: someone else won, which is fine
            with ledger.lock:
                if target in ledger.claimed:
                    ledger.violations.append(
                        f"task {target} acknowledged as claimed by {ledger.claimed[target]} "
                        f"and then by {agent}"
                    )
                ledger.claimed[target] = agent

            summary = f"{agent} finished {target}"
            r = c.call("complete", agent=agent, task=target, text=summary)
            if r["ok"]:
                with ledger.lock:
                    ledger.completed[target] = summary
    except (OSError, ConnectionError, ValueError):
        # The server died mid-conversation: a reset, an EOF, or a half-received line (ValueError
        # from json). Whatever we were waiting for is unacknowledged. Stop this worker.
        pass
    finally:
        c.close()


def check(server: Server, ledger: Ledger) -> list[str]:
    """Compare the replayed state against everything that was acknowledged."""
    tasks = {t["id"]: t for t in server.connect().call("list")["tasks"]}
    bad: list[str] = list(ledger.violations)

    # Records are replayed in order and the log is cut at the first bad record, so the durable
    # state is always a prefix of what happened: ids must be exactly 1..N.
    if sorted(tasks) != list(range(1, len(tasks) + 1)):
        bad.append(f"task ids have gaps: {sorted(set(range(1, max(tasks, default=0) + 1)) - set(tasks))[:10]}")

    for tid, title in ledger.created.items():
        t = tasks.get(tid)
        if t is None:
            bad.append(f"acknowledged create of task {tid} ({title!r}) was lost")
        elif t["title"] != title:
            bad.append(f"task {tid} has title {t['title']!r}, acknowledged {title!r}")

    for tid, agent in ledger.claimed.items():
        t = tasks.get(tid)
        if t is None:
            continue  # already reported above
        if t["state"] == "open":
            bad.append(f"acknowledged claim of task {tid} by {agent} was lost (task is open)")
        elif t["state"] == "claimed" and t.get("holder") != agent:
            bad.append(f"task {tid} is held by {t.get('holder')}, acknowledged claim was {agent}")
        elif t["state"] == "done" and not t.get("summary", "").startswith(agent + " "):
            bad.append(f"task {tid} was completed by someone other than its claimer {agent}")

    for tid, summary in ledger.completed.items():
        t = tasks.get(tid)
        if t is None:
            continue
        if t["state"] != "done":
            bad.append(f"acknowledged complete of task {tid} was lost (state {t['state']})")
        elif t.get("summary") != summary:
            bad.append(f"task {tid} summary {t.get('summary')!r}, acknowledged {summary!r}")

    log = "".join(server.log)
    for marker in ("ERROR: AddressSanitizer", "runtime error:"):
        if marker in log:
            bad.append(f"sanitizer report in server log:\n{log}")
    return bad


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument("--kills", type=int, default=100, help="rounds of load + kill -9 (default 100)")
    ap.add_argument("--workers", type=int, default=6, help="concurrent clients per round")
    ap.add_argument("--max-load-ms", type=int, default=300, help="longest load before the kill")
    ap.add_argument("--torn-tail-rate", type=float, default=0.3,
                    help="chance per round of appending half a record after the kill")
    ap.add_argument("--seed", type=int, default=None, help="for reproducing a failing run")
    args = ap.parse_args()

    if not Path(SERVER).exists():
        sys.exit(f"server binary not found at {SERVER}; build it or set BATON_SERVER")
    seed = args.seed if args.seed is not None else random.randrange(1 << 30)
    rng = random.Random(seed)
    print(f"crash test: {args.kills} kills, {args.workers} workers, seed {seed}")

    workdir = tempfile.mkdtemp(prefix="baton-crash-")
    wal = os.path.join(workdir, "baton.wal")
    ledger = Ledger()
    torn_injected = torn_seen = 0
    start = time.monotonic()

    for rnd in range(1, args.kills + 2):  # the final round only checks, then stops cleanly
        server = Server(wal=wal)
        if "truncated a torn tail" in "".join(server.log):
            torn_seen += 1

        bad = check(server, ledger)
        if bad:
            server.stop(signal.SIGKILL)
            kept = shutil.copy(wal, os.path.join(workdir, "failing.wal"))
            print(f"\nFAIL in round {rnd} (seed {seed}). Log kept at {kept}")
            for b in bad[:20]:
                print("  -", b)
            return 1

        if rnd == args.kills + 1:
            server.stop()
            break

        threads = [
            threading.Thread(target=worker,
                             args=(server.port, n, ledger, random.Random(rng.random())))
            for n in range(args.workers)
        ]
        for t in threads:
            t.start()
        time.sleep(rng.uniform(0.01, args.max_load_ms / 1000))
        server.stop(signal.SIGKILL)
        for t in threads:
            t.join(timeout=15)
            if t.is_alive():
                print(f"\nFAIL: a worker hung after the kill in round {rnd} (seed {seed})")
                return 1

        if rng.random() < args.torn_tail_rate:
            # Half of a plausible next record: what a crash in the middle of write() leaves.
            rec = encode_record(RECORD_CREATE, b'{"id":999999,"title":"torn","description":"","ts":0}')
            with open(wal, "ab") as f:
                f.write(rec[: rng.randrange(1, len(rec))])
            torn_injected += 1

        if rnd % 10 == 0:
            print(f"  {rnd} kills: {len(ledger.created)} creates, {len(ledger.claimed)} claims, "
                  f"{len(ledger.completed)} completes acknowledged")

    # Every injected torn tail must have been found and cut off by the following restart.
    if torn_seen != torn_injected:
        print(f"\nFAIL: injected {torn_injected} torn tails but the server reported {torn_seen}")
        return 1

    print(f"OK: {args.kills} kills in {time.monotonic() - start:.0f} s, all invariants held. "
          f"{len(ledger.created)} creates, {len(ledger.claimed)} claims, "
          f"{len(ledger.completed)} completes acknowledged; {torn_injected} torn tails cut off.")
    shutil.rmtree(workdir)
    return 0


if __name__ == "__main__":
    sys.exit(main())
