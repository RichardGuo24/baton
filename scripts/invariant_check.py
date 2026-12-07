#!/usr/bin/env python3
"""Check Baton's invariants after a Kubernetes chaos run (docs/design.md, "Deployment").

  BATON_HOST=baton-0.baton LEDGER_DIR=/ledger LEASE_MS=3000 python3 scripts/invariant_check.py

Run it once the chaos job has finished and every simulated agent has been stopped. It:
  1. reads every agent's ledger (LEDGER_DIR/*.jsonl, written by scripts/agent_sim.py),
  2. replays those events into the same Ledger the local crash test uses (scripts/crash_test.py),
     which checks invariants 1 and 3 (no task, and no path, held twice at once) as it goes,
  3. compares the server's final state with everything acknowledged (invariants 2 and 5),
  4. waits for every claimed task to return to Open within one lease + 1 s, since every agent is
     gone (invariant 4), and checks no lock leaked by locking "/".

Ordering matters for step 2. Claims and heartbeats are replayed by their SERVER time (expiry minus
the lease), which is exact. Everything else by the time the agent wrote it down: "sent" events are
logged before the request goes out, so they sort no later than the server saw them, and ties
within a millisecond are broken the same way (see load_events). Sorting claims
by the agent's write time instead would be wrong: a slow agent can log its claim after a later
claim by someone else, and the replay would then see a double hold that never happened.

Exits 0 if every invariant held. Standard library only.
"""

from __future__ import annotations

import glob
import json
import os
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from crash_test import Ledger, check_no_leaked_locks, check_reclaim, check_state  # noqa: E402
from test_server import Client  # noqa: E402

HOST = os.environ.get("BATON_HOST", "127.0.0.1")
PORT = int(os.environ.get("BATON_PORT", "7000"))
LEDGER_DIR = os.environ.get("LEDGER_DIR", "/ledger")
LEASE_MS = int(os.environ.get("LEASE_MS", "3000"))


class RemoteServer:
    """What the crash test's checks need from a server: connect() and its stderr log. Here the
    server runs elsewhere, so there is no log to scan for sanitizer reports."""

    log: list[str] = []

    def connect(self) -> Client:
        return Client(PORT, host=HOST)


def load_events() -> list[dict]:
    events = []
    for path in sorted(glob.glob(os.path.join(LEDGER_DIR, "*.jsonl"))):
        # Which claim each lock belongs to comes from the order of lines in the agent's own file,
        # which is exact: its main thread writes both. Timestamps can't say, because an agent can
        # lock, release and re-claim one task within a single millisecond.
        claimed_at: dict[int, int] = {}  # task id -> server time of this agent's latest claim
        with open(path) as f:
            for n, line in enumerate(f):
                try:
                    ev = json.loads(line)
                except json.JSONDecodeError:
                    continue  # a line cut short when the pod was deleted: it never counted
                ev["_order"] = (path, n)
                if ev["ev"] == "claim":
                    claimed_at[ev["task"]] = ev["expiry"] - LEASE_MS
                elif ev["ev"] == "lock":
                    ev["claimed_at"] = claimed_at.get(ev["task"])
                events.append(ev)

    # Ties within one millisecond happen (an agent can release a task and claim it again in the
    # same ms). Break them by what each time means: a "sent" time is no later than the server
    # handled the request, a claim's time IS the server's, and an "acked" time is no earlier. So
    # at equal times: sent events, then claims and heartbeats, then everything else. (Putting
    # claims first replayed a re-claim before the release that freed the task: a false alarm.)
    #
    # A lock op is checked at its ACK time, with the acked events: the server applied it somewhere
    # in [sent, acked], and only once every event up to `acked` has been replayed does the ledger
    # know whether the other holder had already sent its release or complete. Checking it at its
    # sent time was a second false alarm: another agent's complete_sent in the same millisecond had
    # not been replayed yet.
    def key(ev: dict) -> tuple:
        if ev["ev"].endswith("_sent"):
            return (ev["t"], 0)
        if ev["ev"] in ("claim", "heartbeat"):
            return (ev["expiry"] - LEASE_MS, 1)
        if ev["ev"] == "lock":
            return (ev["acked"], 2)
        return (ev["t"], 2)

    events.sort(key=lambda e: (key(e), e["_order"]))
    return events


def replay(events: list[dict], ledger: Ledger) -> dict[str, int]:
    counts: dict[str, int] = {}
    for ev in events:
        kind, task, agent = ev["ev"], ev.get("task"), ev["agent"]
        counts[kind] = counts.get(kind, 0) + 1
        hold = ledger.holds.get(task)
        mine = hold is not None and hold.agent == agent
        if kind == "create":
            ledger.created[task] = ev["title"]
        elif kind == "claim":
            ledger.on_claim(task, agent, ev["expiry"], ev["paths"])
        elif kind == "heartbeat" and mine:
            hold.expiry = max(hold.expiry, ev["expiry"])
        elif kind == "lock":
            ledger.on_lock(task, agent, ev["paths"], ev["sent"], ev["acked"],
                           ev["claimed_at"])
        elif kind == "note_sent":
            ledger.notes_sent.setdefault(task, set()).add(ev["text"])
        elif kind == "note_acked":
            ledger.notes_acked.setdefault(task, set()).add(ev["text"])
        elif kind == "release_sent":
            ledger.notes_sent.setdefault(task, set()).add("Released: " + ev["text"])
            if mine:
                hold.release_sent = True
        elif kind == "release_acked":
            ledger.notes_acked.setdefault(task, set()).add("Released: " + ev["text"])
        elif kind == "complete_sent" and mine:
            hold.release_sent = True  # completing ends the hold and its locks
        elif kind == "complete_acked":
            ledger.completed[task] = ev["summary"]
    return counts


def main() -> int:
    events = load_events()
    ledger = Ledger(lease_ms=LEASE_MS)
    counts = replay(events, ledger)
    agents = len({e["agent"] for e in events})
    print(f"replayed {len(events)} ledger events from {agents} agent processes: "
          + ", ".join(f"{v} {k}" for k, v in sorted(counts.items())), flush=True)

    server = RemoteServer()
    started = time.monotonic()  # every agent is already gone when this job starts
    bad = (check_state(server, ledger) or check_reclaim(server, started, LEASE_MS)
           or check_no_leaked_locks(server, ledger, 0))
    if bad:
        print("FAIL:")
        for b in bad[:30]:
            print("  -", b)
        return 1
    print(f"OK: all invariants held. {len(ledger.created)} creates, {ledger.claims} claims "
          f"({ledger.expiries_seen} after an expiry, {ledger.takeovers_after_release} after a "
          f"release), {len(ledger.completed)} completes, "
          f"{sum(map(len, ledger.notes_acked.values()))} notes acknowledged.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
