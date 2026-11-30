#!/usr/bin/env python3
"""A simulated coding agent for the Kubernetes chaos test (docs/design.md, "Deployment").

  BATON_HOST=baton-0.baton BATON_PORT=7000 LEDGER_DIR=/ledger python3 scripts/agent_sim.py

Runs forever, like an agent working through a backlog:
  - claim the oldest open task with a couple of paths (or create work if there is none),
  - heartbeat from a background thread, as the real MCP shim does,
  - "work" for a while, leaving notes and sometimes locking one more path,
  - then complete it, release it, or crash on purpose (exit without a word, like a killed agent).

Every request it sends and every "ok" it gets back is appended to its own ledger file,
LEDGER_DIR/<agent>.jsonl, one JSON object per line, for scripts/invariant_check.py. Pods get
deleted by the chaos job, and their logs go with them, so the ledger lives on a volume that outlives
the pod. Sent events are written BEFORE sending, since the reply may never come.

If the server goes away (the chaos job deletes its pod too), the agent forgets every task it held,
because it can't know which of its last requests took effect, then reconnects and carries on. The
tasks it forgot expire on the server after one lease.

Standard library only.
"""

from __future__ import annotations

import json
import os
import random
import socket
import sys
import threading
import time
import uuid

HOST = os.environ.get("BATON_HOST", "127.0.0.1")
PORT = int(os.environ.get("BATON_PORT", "7000"))
LEDGER_DIR = os.environ.get("LEDGER_DIR", "/ledger")
HEARTBEAT_S = float(os.environ.get("HEARTBEAT_S", "1"))
CRASH_RATE = float(os.environ.get("CRASH_RATE", "0.05"))  # per task
WORK_S = float(os.environ.get("WORK_S", "1.5"))  # mean time spent on a task
STEP_S = float(os.environ.get("STEP_S", "1"))  # scales the pause between notes (the demo slows it)
# A new id per process: a restarted container is a different agent as far as Baton is concerned.
AGENT = os.environ.get("AGENT_ID", f"{socket.gethostname()}-{uuid.uuid4().hex[:6]}")
# What a note says. The bracketed suffix keeps every note's text unique, which the invariant
# check relies on to match "sent" with "acked".
NOTE_PHRASES = [
    "Read the existing code and tests", "Sketched the approach", "First draft compiles",
    "Tests failing on empty payload", "Fixed the edge case, rerunning tests", "Refactored the helper",
    "Waiting on a lock for the loader", "Docs updated", "Benchmarked: no regression",
    "Half done; route handler left", "Found a second call site", "All tests green locally",
]
PATH_POOL = ["src/", "src/api/", "src/api/routes.py", "src/parser/", "docs/", "README.md",
             "tests/", "tests/unit/", "models/", "models/loader.py"]


def now_ms() -> int:
    return int(time.time() * 1000)


class Ledger:
    def __init__(self) -> None:
        os.makedirs(LEDGER_DIR, exist_ok=True)
        self.f = open(os.path.join(LEDGER_DIR, f"{AGENT}.jsonl"), "a", buffering=1)  # line-buffered
        self.lock = threading.Lock()

    def write(self, ev: str, **fields) -> None:
        # Written, not fsync'd: a deleted pod's lines are still in the node's page cache. Losing a
        # line can only hide an acknowledgement from the checker, never invent one.
        with self.lock:
            self.f.write(json.dumps({"t": now_ms(), "agent": AGENT, "ev": ev, **fields}) + "\n")


class Conn:
    """One line-protocol connection. Thread-safe: the heartbeat thread shares it."""

    def __init__(self) -> None:
        self.sock = socket.create_connection((HOST, PORT), timeout=10)
        self.rf = self.sock.makefile("rb")
        self.lock = threading.Lock()
        self.next_id = 0

    def call(self, op: str, **fields) -> dict:
        with self.lock:
            self.next_id += 1
            self.sock.sendall((json.dumps({"req_id": self.next_id, "op": op, "agent": AGENT,
                                           **fields}) + "\n").encode())
            line = self.rf.readline()
        if not line:
            raise ConnectionError("server closed the connection")
        return json.loads(line)

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass


def connect_forever(log: Ledger) -> Conn:
    delay = 0.1
    while True:
        try:
            return Conn()
        except OSError:
            time.sleep(delay)
            delay = min(delay * 2, 2.0)


def heartbeat_loop(state: dict, stop: threading.Event, log: Ledger) -> None:
    while not stop.wait(HEARTBEAT_S):
        task, conn = state.get("task"), state.get("conn")
        if task is None or conn is None:
            continue
        try:
            r = conn.call("heartbeat", task=task)
        except (OSError, ConnectionError, ValueError):
            continue  # the main loop will notice and reconnect
        if r.get("ok"):
            log.write("heartbeat", task=task, expiry=r["lease_expiry"])


def work_on_task(conn: Conn, log: Ledger, rng: random.Random, state: dict) -> None:
    paths = rng.sample(PATH_POOL, rng.randint(0, 2))
    r = conn.call("claim", paths=paths)
    if not r["ok"]:
        if r["code"] == "NO_OPEN_TASKS":
            r = conn.call("create", title=f"work from {AGENT}")
            if r["ok"]:
                log.write("create", task=r["task"]["id"], title=r["task"]["title"])
        else:
            time.sleep(0.05)  # PATH_LOCKED or a race: back off a little and try again
        return
    task = r["task"]["id"]
    log.write("claim", task=task, expiry=r["lease_expiry"], paths=paths)
    state["task"] = task

    deadline = time.monotonic() + rng.expovariate(1 / WORK_S)
    k = 0
    while time.monotonic() < deadline:
        time.sleep(rng.uniform(0.05, 0.3) * STEP_S)
        if rng.random() < 0.3:
            text = f"{rng.choice(NOTE_PHRASES)} [{AGENT} {k}]"
            k += 1
            log.write("note_sent", task=task, text=text)
            r = conn.call("note", task=task, text=text)
            if r["ok"]:
                log.write("note_acked", task=task, text=text)
            elif r["code"] == "NOT_HOLDER":
                state["task"] = None
                return  # lease lost (e.g. a long stall); move on
        if rng.random() < 0.1:
            extra = [rng.choice(PATH_POOL)]
            sent = now_ms()
            r = conn.call("lock", task=task, paths=extra)
            if r["ok"]:
                log.write("lock", task=task, paths=extra, sent=sent, acked=now_ms())

    if rng.random() < CRASH_RATE:
        log.write("crash", task=task)
        os._exit(1)  # no release, no goodbye: the lease has to expire

    state["task"] = None  # stop heartbeating before giving it up
    if rng.random() < 0.8:
        summary = f"{AGENT} finished {task}"
        log.write("complete_sent", task=task)
        r = conn.call("complete", task=task, text=summary)
        if r["ok"]:
            log.write("complete_acked", task=task, summary=summary)
    else:
        reason = f"{AGENT} gave up {task}"
        log.write("release_sent", task=task, text=reason)
        r = conn.call("release", task=task, text=reason)
        if r["ok"]:
            log.write("release_acked", task=task, text=reason)


def main() -> int:
    log = Ledger()
    rng = random.Random()
    state: dict = {"task": None, "conn": None}
    stop = threading.Event()
    threading.Thread(target=heartbeat_loop, args=(state, stop, log), daemon=True).start()
    log.write("start")
    while True:
        conn = connect_forever(log)
        state["conn"] = conn
        try:
            while True:
                work_on_task(conn, log, rng, state)
        except (OSError, ConnectionError, ValueError):
            # Server gone mid-request. Whatever we held, we can't trust: forget it. The server
            # will expire it (after a restart, one full lease after replay).
            if state["task"] is not None:
                log.write("abandon", task=state["task"])
            state["task"] = None
            state["conn"] = None
            conn.close()
            time.sleep(0.2)


if __name__ == "__main__":
    sys.exit(main())
