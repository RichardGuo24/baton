#!/usr/bin/env python3
"""Live demo: a real baton-server, simulated agents, and a dashboard in the browser.

  scripts/dev.sh demo                    # from the Mac: builds, runs in the container, port 8080
  python3 scripts/demo.py --agents 8     # inside the container or on Linux

Then open http://localhost:8080.

What runs:
  - baton-server on a fresh WAL with a 4 s lease (so expiries happen while you watch),
  - N simulated agents (scripts/agent_sim.py), slowed down to human speed,
  - a supervisor that restarts crashed agents under a new id and restarts the server after a kill,
  - a poller that asks the server for every task ~4 times a second and turns the differences
    between snapshots into an event feed (claimed, noted, locked, completed, released, expired),
  - a tiny HTTP server: GET / is the dashboard, GET /state is the JSON it polls, and POST
    /kill-agent, /kill-server, /add-agent, /add-tasks are the buttons.

The dashboard only shows what the server reports through its normal `list` op, plus what the demo
itself knows (which agent processes are alive). Nothing here is part of Baton; it's a window onto
it. Standard library only.
"""

from __future__ import annotations

import argparse
import collections
import json
import os
import random
import re
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
LEASE_MS = 4000

TITLES = [
    "Add inference route", "Refactor model loader", "Fix flaky parser test", "Write API docs",
    "Cache tokenizer output", "Add retry to uploader", "Bump dependencies", "Profile cold start",
    "Split routes module", "Add health check", "Tidy README", "Validate config schema",
    "Stream large responses", "Add request IDs to logs", "Fix off-by-one in pager",
    "Rename settings flags", "Speed up CI cache", "Add rate limiting", "Handle empty payloads",
    "Migrate to new logger",
]


class Demo:
    def __init__(self, server_bin: str, n_agents: int) -> None:
        self.server_bin = server_bin
        self.dir = tempfile.mkdtemp(prefix="baton-demo-")
        self.wal = os.path.join(self.dir, "demo.wal")
        self.lock = threading.RLock()
        self.server: subprocess.Popen | None = None
        self.port = 0
        self.server_up = False
        self.server_restarts = 0
        self.restarted_at = 0.0
        self.replayed = 0
        self.agents: list[dict] = []  # slot -> {"id", "proc", "restarts", "state"}
        self.events: collections.deque = collections.deque(maxlen=300)
        self.event_seq = 0
        self.tasks: dict[int, dict] = {}
        self.stop = threading.Event()
        self.start_server()
        for _ in range(n_agents):
            self.add_agent()

    # ---- events ----

    def event(self, kind: str, text: str, agent: str | None = None, task: int | None = None) -> None:
        with self.lock:
            self.event_seq += 1
            self.events.append({"seq": self.event_seq, "t": time.time(), "kind": kind,
                                "text": text, "agent": agent, "task": task})

    # ---- server ----

    def start_server(self) -> None:
        proc = subprocess.Popen(
            [self.server_bin, "--host", "127.0.0.1", "--port", str(self.port or 0),
             "--wal", self.wal, "--lease-ms", str(LEASE_MS)],
            stderr=subprocess.PIPE, text=True)
        assert proc.stderr is not None
        for line in proc.stderr:
            m = re.search(r"replayed (\d+) records", line)
            if m:
                self.replayed = int(m.group(1))
            m = re.search(r"listening on [\d.]+:(\d+)", line)
            if m:
                self.port = int(m.group(1))
                break
        threading.Thread(target=lambda: [None for _ in proc.stderr], daemon=True).start()
        with self.lock:
            self.server = proc
            self.server_up = True

    def kill_server(self) -> None:
        with self.lock:
            proc = self.server
        if proc and proc.poll() is None:
            proc.send_signal(signal.SIGKILL)
            proc.wait()
            self.server_up = False
            self.event("server", "baton-server killed with SIGKILL. Nothing was flushed; "
                                 "only what the last fsync covered is on disk.")
            time.sleep(0.8)  # long enough to see it down
            self.start_server()
            self.server_restarts += 1
            self.restarted_at = time.time()
            self.event("server", f"baton-server restarted: replayed {self.replayed} log records, "
                                 f"every held task got a fresh {LEASE_MS // 1000} s lease.")

    # ---- agents ----

    def spawn(self, slot: int) -> None:
        a = self.agents[slot]
        a["id"] = f"agent-{slot + 1}" + (f".{a['restarts']}" if a["restarts"] else "")
        env = {**os.environ, "BATON_HOST": "127.0.0.1", "BATON_PORT": str(self.port),
               "AGENT_ID": a["id"], "LEDGER_DIR": self.dir, "HEARTBEAT_S": "1",
               "WORK_S": "7", "STEP_S": "5", "CRASH_RATE": "0.04"}
        a["proc"] = subprocess.Popen([sys.executable, str(HERE / "agent_sim.py")], env=env,
                                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        a["state"] = "alive"

    def add_agent(self) -> None:
        with self.lock:
            self.agents.append({"id": "", "proc": None, "restarts": 0, "state": "starting"})
            slot = len(self.agents) - 1
            self.spawn(slot)
        self.event("agent", f"{self.agents[slot]['id']} joined.", agent=self.agents[slot]["id"])

    def kill_agent(self) -> None:
        with self.lock:
            alive = [a for a in self.agents if a["proc"] and a["proc"].poll() is None]
            if not alive:
                return
            a = random.choice(alive)
            a["proc"].send_signal(signal.SIGKILL)
            a["state"] = "dead"
        self.event("kill", f"{a['id']} killed with SIGKILL. Its heartbeats stop; whatever it held "
                           f"comes back after the lease runs out.", agent=a["id"])

    def supervise(self) -> None:
        """Restart agents that died (crashed on purpose, or killed), as a new agent id."""
        last_topup = 0.0
        while not self.stop.wait(0.5):
            # Keep a small backlog, so agents always have something to claim. (agent_sim would
            # create its own "work from agent-N" tasks otherwise, which is less fun to watch.)
            with self.lock:
                n_open = sum(1 for t in self.tasks.values() if t["state"] == "open")
            if self.server_up and n_open < 3 and time.time() - last_topup > 2:
                last_topup = time.time()
                self.add_tasks(4)
            with self.lock:
                for slot, a in enumerate(self.agents):
                    code = a["proc"].poll() if a["proc"] else None
                    if code is None:
                        continue
                    if a["state"] == "alive":
                        a["state"] = "dead"
                        self.event("crash", f"{a['id']} crashed mid-task (on purpose: agents do "
                                            f"that 4% of the time).", agent=a["id"])
                        a["dead_since"] = time.time()
                    elif a["state"] == "dead":
                        a.setdefault("dead_since", time.time())
                        if time.time() - a["dead_since"] > 3:
                            a["restarts"] += 1
                            a.pop("dead_since", None)
                            self.spawn(slot)
                            self.event("agent", f"{a['id']} started (a new agent in slot "
                                                f"{slot + 1}).", agent=a["id"])

    # ---- tasks ----

    def call(self, sock_file, sock, op: str, **fields) -> dict:
        sock.sendall((json.dumps({"op": op, **fields}) + "\n").encode())
        line = sock_file.readline()
        if not line:
            raise ConnectionError("closed")
        return json.loads(line)

    def add_tasks(self, n: int = 5) -> None:
        try:
            with socket.create_connection(("127.0.0.1", self.port), timeout=5) as s:
                f = s.makefile("rb")
                for _ in range(n):
                    title = random.choice(TITLES)
                    r = self.call(f, s, "create", title=title,
                                  description="Added from the dashboard.")
                    if r.get("ok"):
                        self.event("create", f"Task #{r['task']['id']} created: {title}.",
                                   task=r["task"]["id"])
        except OSError:
            pass

    def poll(self) -> None:
        """Snapshot every task ~4 times a second and turn differences into events."""
        sock = f = None
        while not self.stop.wait(0.25):
            try:
                if sock is None:
                    sock = socket.create_connection(("127.0.0.1", self.port), timeout=2)
                    f = sock.makefile("rb")
                tasks = {t["id"]: t for t in self.call(f, sock, "list")["tasks"]}
            except (OSError, ConnectionError, ValueError):
                if sock:
                    sock.close()
                sock = f = None
                continue
            self.diff(tasks)
            with self.lock:
                self.tasks = tasks

    def diff(self, new: dict[int, dict]) -> None:
        old = self.tasks
        for tid, t in new.items():
            o = old.get(tid)
            holder = t.get("holder")
            if o is None:
                if old:  # skip the very first snapshot
                    self.event("create", f"Task #{tid} created: {t['title']}.", task=tid)
                continue
            # New notes (including release reasons).
            for n in t["notes"][len(o["notes"]):]:
                if n["text"].startswith("Released: "):
                    continue  # reported with the release below
                self.event("note", f"{n['agent']} noted on #{tid}: “{n['text']}”",
                           agent=n["agent"], task=tid)
            if o["state"] != t["state"] or o.get("holder") != holder:
                if t["state"] == "claimed":
                    prior = len(t["notes"])
                    extra = f", and read {prior} note{'s' if prior != 1 else ''} from earlier " \
                            f"attempts" if prior else ""
                    paths = f" with locks on {', '.join(t['paths'])}" if t["paths"] else ""
                    self.event("claim", f"{holder} claimed #{tid} ({t['title']}){paths}{extra}.",
                               agent=holder, task=tid)
                elif t["state"] == "done":
                    self.event("done", f"{o.get('holder')} completed #{tid}: "
                                       f"{t.get('summary', '')}.", agent=o.get("holder"), task=tid)
                elif t["state"] == "open" and o["state"] == "claimed":
                    last = t["notes"][-1]["text"] if t["notes"] else ""
                    if len(t["notes"]) > len(o["notes"]) and last.startswith("Released: "):
                        self.event("release", f"{o.get('holder')} released #{tid}. "
                                              f"{last}.", agent=o.get("holder"), task=tid)
                    elif time.time() - self.restarted_at < LEASE_MS / 1000 + 2:
                        # Right after a server restart: the agent's connection dropped, and it
                        # deliberately forgot what it held (it can't know which requests landed).
                        self.event("expire", f"Lease on #{tid} expired: {o.get('holder')} lost its "
                                             f"connection in the restart and let #{tid} go, so it "
                                             f"timed out and is back in the pool.",
                                   agent=o.get("holder"), task=tid)
                    else:
                        self.event("expire", f"Lease on #{tid} expired: {o.get('holder')} "
                                             f"stopped heartbeating. #{tid} and its locks are "
                                             f"back in the pool.", agent=o.get("holder"), task=tid)
            elif t["state"] == "claimed" and len(t["paths"]) > len(o["paths"]):
                added = [p for p in t["paths"] if p not in o["paths"]]
                self.event("lock", f"{holder} locked {', '.join(added)} for #{tid}.",
                           agent=holder, task=tid)

    # ---- state for the page ----

    def state(self, since: int) -> dict:
        with self.lock:
            server_alive = bool(self.server and self.server.poll() is None and self.server_up)
            tasks = sorted(self.tasks.values(), key=lambda t: t["id"])
            done = [t for t in tasks if t["state"] == "done"]
            holding = {t.get("holder"): t["id"] for t in tasks if t["state"] == "claimed"}
            agents = []
            for slot, a in enumerate(self.agents):
                alive = a["proc"] is not None and a["proc"].poll() is None
                agents.append({"slot": slot + 1, "id": a["id"], "alive": alive,
                               "restarts": a["restarts"], "task": holding.get(a["id"])})
            # Tasks still held by agents that are dead: the orphans whose leases are draining.
            live_ids = {a["id"] for a in self.agents if a["proc"] and a["proc"].poll() is None}
            return {
                "server": {"up": server_alive, "restarts": self.server_restarts,
                           "replayed": self.replayed, "port": self.port},
                "lease_ms": LEASE_MS,
                "counts": {s: sum(1 for t in tasks if t["state"] == s)
                           for s in ("open", "claimed", "done")},
                "open": [t for t in tasks if t["state"] == "open"][:40],
                "claimed": [dict(t, orphaned=t.get("holder") not in live_ids)
                            for t in tasks if t["state"] == "claimed"],
                "done": done[-25:][::-1],
                "agents": agents,
                "events": [e for e in self.events if e["seq"] > since],
            }

    def shutdown(self) -> None:
        self.stop.set()
        for a in self.agents:
            if a["proc"] and a["proc"].poll() is None:
                a["proc"].kill()
        if self.server and self.server.poll() is None:
            self.server.kill()


def make_handler(demo: Demo):
    page = (HERE / "demo.html").read_bytes()

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *args) -> None:  # keep the terminal quiet
            pass

        def send(self, code: int, body: bytes, ctype: str) -> None:
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Cache-Control", "no-store")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self) -> None:
            if self.path in ("/", "/index.html"):
                self.send(200, page, "text/html; charset=utf-8")
            elif self.path.startswith("/state"):
                m = re.search(r"since=(\d+)", self.path)
                body = json.dumps(demo.state(int(m.group(1)) if m else 0)).encode()
                self.send(200, body, "application/json")
            else:
                self.send(404, b"not found", "text/plain")

        def do_POST(self) -> None:
            actions = {"/kill-agent": demo.kill_agent, "/kill-server": demo.kill_server,
                       "/add-agent": demo.add_agent, "/add-tasks": demo.add_tasks}
            action = actions.get(self.path)
            if not action:
                self.send(404, b"not found", "text/plain")
                return
            # Run in the background so the page isn't held up by a server restart.
            threading.Thread(target=action, daemon=True).start()
            self.send(204, b"", "text/plain")

    return Handler


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument("--agents", type=int, default=8)
    ap.add_argument("--host", default="127.0.0.1", help="dashboard address (0.0.0.0 in Docker)")
    ap.add_argument("--port", type=int, default=8080, help="dashboard port")
    ap.add_argument("--server", default=os.environ.get(
        "BATON_SERVER", str(REPO / "build" / "server" / "baton-server")))
    args = ap.parse_args()
    if not Path(args.server).exists():
        sys.exit(f"server binary not found at {args.server}; build it or set BATON_SERVER")

    demo = Demo(args.server, args.agents)
    demo.add_tasks(12)
    threading.Thread(target=demo.poll, daemon=True).start()
    threading.Thread(target=demo.supervise, daemon=True).start()
    httpd = ThreadingHTTPServer((args.host, args.port), make_handler(demo))
    print(f"Baton demo: {args.agents} agents on baton-server (port {demo.port}, log {demo.wal}).")
    print(f"Open http://localhost:{args.port} in your browser. Ctrl-C to stop.", flush=True)
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        demo.shutdown()
    return 0


if __name__ == "__main__":
    sys.exit(main())
