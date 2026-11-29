#!/usr/bin/env python3
"""Crash test: run load against baton-server, kill -9 it at a random moment, restart, check.

  python3 scripts/crash_test.py                  # 100 kills, build/server/baton-server
  python3 scripts/crash_test.py --kills 10 --seed 7
  BATON_SERVER=/path/to/baton-server python3 scripts/crash_test.py

Every round:
  1. Start the server on the same WAL file as the round before, with a short lease (--lease-ms).
  2. Check the invariants (docs/design.md, "Testing and benchmarks") against what the server
     replayed, using a ledger of every reply that said "ok", across ALL earlier rounds.
  3. Wait for every task still claimed to come back to Open. All agents from earlier rounds are
     dead, so this is invariant 4: reclaim within one lease (+ 1 s slack) of the restart.
  4. Start several workers, named for this round. Each loops: create a task; claim a recently
     created one (often one other workers are racing for); add a few notes; maybe heartbeat; then
     complete it, release it, or abandon it (stop touching it, like an agent that crashed).
  5. After a random delay, kill -9 the server. No shutdown code runs, so replies the server was
     about to send are lost, and whatever the last fsync covered is all that is on disk.
  6. Sometimes, also append half a record to the log. kill -9 alone almost never leaves a torn
     record (one write() on a regular file finishes before the process dies), so this is how we
     make sure the torn-tail path gets exercised. Those bytes were never acknowledged.

Invariants checked:
  1. No task is ever held by two agents at once. A claim reply carries its lease expiry, and
     the claim's server time is that expiry minus the lease length. A second winning claim is a
     violation if it came before the previous holder's last known expiry and that holder never
     sent a release. (Sound but not complete: a lost release reply, or a restart extending a
     lease, can only make us miss a violation, never report a false one.) Claiming a task whose
     completion was acknowledged is always a violation.
  2. Every acknowledged create still exists, ids have no gaps, and every acknowledged complete is
     still done with that agent's summary, by an agent whose claim was acknowledged.
  4. After a restart, every claimed task is back to Open within one lease + 1 s.
  5. Notes are never lost: every acknowledged note (and release reason) is still on its task,
     and every note on a task was actually sent. (The design doc says "count equals
     acknowledged"; with replies lost in a crash, a note can be durable without its "ok", so
     equality becomes "acknowledged <= present <= sent".)
  (3, path locks, arrives in week 4.)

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

RECLAIM_SLACK_S = 1.0  # invariant 4: "within one lease period (+ 1 s slack)"


@dataclass
class Hold:
    """What the ledger knows about the latest acknowledged claim of one task."""

    agent: str
    expiry: int  # server ms; raised by acknowledged heartbeats
    release_sent: bool = False


@dataclass
class Ledger:
    """Everything the server acknowledged (and some things merely sent), across every round.
    Shared by worker threads; every access holds `lock`."""

    lease_ms: int
    lock: threading.Lock = field(default_factory=threading.Lock)
    created: dict[int, str] = field(default_factory=dict)  # task id -> title
    claimers: dict[int, set[str]] = field(default_factory=dict)  # task id -> agents ever acked
    holds: dict[int, Hold] = field(default_factory=dict)  # task id -> latest acked claim
    completed: dict[int, str] = field(default_factory=dict)  # task id -> summary
    notes_sent: dict[int, set[str]] = field(default_factory=dict)  # includes "Released: ..."
    notes_acked: dict[int, set[str]] = field(default_factory=dict)
    recent: list[int] = field(default_factory=list)  # ids workers pick claims from
    violations: list[str] = field(default_factory=list)
    claims: int = 0
    expiries_seen: int = 0  # claims that took over a lease which had run out
    takeovers_after_release: int = 0

    def on_claim(self, task: int, agent: str, expiry: int) -> None:
        claimed_at = expiry - self.lease_ms  # server time the claim was prepared
        if task in self.completed:
            self.violations.append(f"task {task} claimed by {agent} after its completion was acked")
        prev = self.holds.get(task)
        if prev and prev.release_sent:
            self.takeovers_after_release += 1
        if prev and not prev.release_sent:
            if claimed_at < prev.expiry:
                self.violations.append(
                    f"task {task} claimed by {agent} at {claimed_at}, but {prev.agent} held it "
                    f"until at least {prev.expiry} and never released it"
                )
            else:
                self.expiries_seen += 1
        self.holds[task] = Hold(agent, expiry)
        self.claimers.setdefault(task, set()).add(agent)
        self.claims += 1


def note(c: Client, ledger: Ledger, op: str, agent: str, task: int, text: str) -> bool:
    """Send a note (or a release, whose reason becomes a note) and record it as sent, then acked."""
    stored = text if op == "note" else f"Released: {text}"
    with ledger.lock:
        ledger.notes_sent.setdefault(task, set()).add(stored)
        if op == "release" and ledger.holds.get(task) and ledger.holds[task].agent == agent:
            ledger.holds[task].release_sent = True  # before sending: the reply may be lost
    r = c.call(op, agent=agent, task=task, text=text)
    if r["ok"]:
        with ledger.lock:
            ledger.notes_acked.setdefault(task, set()).add(stored)
    return r["ok"]


def worker(port: int, agent: str, ledger: Ledger, rng: random.Random) -> None:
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

            # Usually claim one of the last few tasks anyone created, so workers race for the
            # same ids. Sometimes claim without an id, which takes the oldest open task: those
            # are the ones released or expired earlier, so leases really do change hands.
            if rng.random() < 0.3:
                r = c.call("claim", agent=agent)
            else:
                with ledger.lock:
                    if not ledger.recent:
                        continue
                    pick = rng.choice(ledger.recent)
                r = c.call("claim", agent=agent, task=pick)
            if not r["ok"]:
                continue  # TASK_TAKEN, NO_OPEN_TASKS: someone else has it, which is fine
            target = r["task"]["id"]
            with ledger.lock:
                ledger.on_claim(target, agent, r["lease_expiry"])

            for k in range(rng.randint(0, 2)):
                if not note(c, ledger, "note", agent, target, f"{agent} note {k} on {target}"):
                    break  # lost the lease meanwhile (NOT_HOLDER): fine, move on

            if rng.random() < 0.3:
                r = c.call("heartbeat", agent=agent, task=target)
                if r["ok"]:
                    with ledger.lock:
                        h = ledger.holds.get(target)
                        # Only if we are still the latest known holder: another thread may
                        # already have recorded a newer claim.
                        if h and h.agent == agent:
                            h.expiry = max(h.expiry, r["lease_expiry"])

            action = rng.random()
            if action < 0.6:
                summary = f"{agent} finished {target}"
                r = c.call("complete", agent=agent, task=target, text=summary)
                if r["ok"]:
                    with ledger.lock:
                        ledger.completed[target] = summary
            elif action < 0.8:
                note(c, ledger, "release", agent, target, f"{agent} gave up {target}")
            # else: abandon it, like an agent that crashed. Its lease runs out on its own.
    except (OSError, ConnectionError, ValueError):
        # The server died mid-conversation: a reset, an EOF, or a half-received line (ValueError
        # from json). Whatever we were waiting for is unacknowledged. Stop this worker.
        pass
    finally:
        c.close()


def check_state(server: Server, ledger: Ledger) -> list[str]:
    """Compare the replayed state against everything that was acknowledged (invariants 1, 2, 5)."""
    tasks = {t["id"]: t for t in server.connect().call("list")["tasks"]}
    bad: list[str] = list(ledger.violations)

    # Records are replayed in order and the log is cut at the first bad record, so the durable
    # state is always a prefix of what happened: ids must be exactly 1..N.
    if sorted(tasks) != list(range(1, len(tasks) + 1)):
        missing = sorted(set(range(1, max(tasks, default=0) + 1)) - set(tasks))
        bad.append(f"task ids have gaps: {missing[:10]}")

    for tid, title in ledger.created.items():
        t = tasks.get(tid)
        if t is None:
            bad.append(f"acknowledged create of task {tid} ({title!r}) was lost")
        elif t["title"] != title:
            bad.append(f"task {tid} has title {t['title']!r}, acknowledged {title!r}")

    for tid, summary in ledger.completed.items():
        t = tasks.get(tid)
        if t is None:
            continue  # already reported above
        if t["state"] != "done":
            bad.append(f"acknowledged complete of task {tid} was lost (state {t['state']})")
        elif t.get("summary") != summary:
            bad.append(f"task {tid} summary {t.get('summary')!r}, acknowledged {summary!r}")

    for tid, t in tasks.items():
        if t["state"] == "done":
            who = t.get("summary", "").split(" ")[0]
            if who not in ledger.claimers.get(tid, set()):
                bad.append(f"task {tid} was completed by {who}, who never had a claim acked")
        present = {n["text"] for n in t["notes"]}
        lost = ledger.notes_acked.get(tid, set()) - present
        if lost:
            bad.append(f"task {tid} lost acknowledged notes: {sorted(lost)[:3]}")
        invented = present - ledger.notes_sent.get(tid, set())
        if invented:
            bad.append(f"task {tid} has notes nobody sent: {sorted(invented)[:3]}")

    log = "".join(server.log)
    for marker in ("ERROR: AddressSanitizer", "runtime error:"):
        if marker in log:
            bad.append(f"sanitizer report in server log:\n{log}")
    return bad


def check_reclaim(server: Server, started: float, lease_ms: int) -> list[str]:
    """Invariant 4: every agent from earlier rounds is dead, so every claimed task must come back
    to Open within one lease (+ slack) of the restart. Returns violations; also how long it took."""
    c = server.connect()
    deadline = started + lease_ms / 1000 + RECLAIM_SLACK_S
    while True:
        held = c.call("list", state="claimed")["tasks"]
        if not held:
            return []
        if time.monotonic() > deadline:
            return [f"{len(held)} task(s) still claimed {lease_ms} ms + {RECLAIM_SLACK_S} s after "
                    f"restart, e.g. task {held[0]['id']} held by {held[0].get('holder')}"]
        time.sleep(0.02)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument("--kills", type=int, default=100, help="rounds of load + kill -9 (default 100)")
    ap.add_argument("--workers", type=int, default=6, help="concurrent clients per round")
    ap.add_argument("--max-load-ms", type=int, default=300, help="longest load before the kill")
    ap.add_argument("--lease-ms", type=int, default=150,
                    help="server lease length; short so leases expire during the load")
    ap.add_argument("--torn-tail-rate", type=float, default=0.3,
                    help="chance per round of appending half a record after the kill")
    ap.add_argument("--seed", type=int, default=None, help="for reproducing a failing run")
    args = ap.parse_args()

    if not Path(SERVER).exists():
        sys.exit(f"server binary not found at {SERVER}; build it or set BATON_SERVER")
    seed = args.seed if args.seed is not None else random.randrange(1 << 30)
    rng = random.Random(seed)
    print(f"crash test: {args.kills} kills, {args.workers} workers, lease {args.lease_ms} ms, "
          f"seed {seed}")

    workdir = tempfile.mkdtemp(prefix="baton-crash-")
    wal = os.path.join(workdir, "baton.wal")
    ledger = Ledger(lease_ms=args.lease_ms)
    torn_injected = torn_seen = 0
    start = time.monotonic()

    def fail(rnd: int, server: Server, bad: list[str]) -> int:
        server.stop(signal.SIGKILL)
        kept = shutil.copy(wal, os.path.join(workdir, "failing.wal"))
        print(f"\nFAIL in round {rnd} (seed {seed}). Log kept at {kept}")
        for b in bad[:20]:
            print("  -", b)
        return 1

    for rnd in range(1, args.kills + 2):  # the final round only checks, then stops cleanly
        server = Server(wal=wal, lease_ms=args.lease_ms)
        started = time.monotonic()  # just after "listening", i.e. just after rearm_leases
        if "truncated a torn tail" in "".join(server.log):
            torn_seen += 1

        bad = check_state(server, ledger) or check_reclaim(server, started, args.lease_ms)
        if bad:
            return fail(rnd, server, bad)

        if rnd == args.kills + 1:
            server.stop()
            break

        threads = [
            threading.Thread(target=worker,
                             args=(server.port, f"r{rnd}-agent-{n}", ledger,
                                   random.Random(rng.random())))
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
            print(f"  {rnd} kills: {len(ledger.created)} creates, {ledger.claims} claims "
                  f"({ledger.expiries_seen} after an expiry, {ledger.takeovers_after_release} after a "
                  f"release), {len(ledger.completed)} completes, "
                  f"{sum(map(len, ledger.notes_acked.values()))} notes acknowledged")

    # Every injected torn tail must have been found and cut off by the following restart.
    if torn_seen != torn_injected:
        print(f"\nFAIL: injected {torn_injected} torn tails but the server reported {torn_seen}")
        return 1

    print(f"OK: {args.kills} kills in {time.monotonic() - start:.0f} s, all invariants held. "
          f"{len(ledger.created)} creates, {ledger.claims} claims ({ledger.expiries_seen} after an "
          f"expiry, {ledger.takeovers_after_release} after a release), "
          f"{len(ledger.completed)} completes, "
          f"{sum(map(len, ledger.notes_acked.values()))} notes acknowledged; "
          f"{torn_injected} torn tails cut off.")
    shutil.rmtree(workdir)
    return 0


if __name__ == "__main__":
    sys.exit(main())
