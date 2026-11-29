#!/usr/bin/env python3
"""End-to-end tests for baton-server's event loop, over real TCP sockets.

Each test starts a fresh `baton-server --no-wal --port 0` (the kernel picks a free port) and talks
to it the way a client would, including the awkward ways: one byte at a time, many requests in one
write, never reading replies, hanging up mid-request.

  python3 scripts/test_server.py                         # uses build/server/baton-server
  BATON_SERVER=/path/to/baton-server python3 scripts/test_server.py -v

Linux only (the server uses epoll). Standard library only.
"""

from __future__ import annotations

import json
import os
import re
import select
import shutil
import signal
import socket
import struct
import subprocess
import sys
import threading
import tempfile
import time
import unittest
import zlib
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
SERVER = os.environ.get("BATON_SERVER", str(REPO / "build" / "server" / "baton-server"))

# In sanitizer builds, keep every AddressSanitizer check except "stack use after return". With GCC 13
# on arm64 that one check makes each 1 KB JSON parse take ~50 ms instead of ~0.1 ms (measured in
# nlohmann::json alone, no Baton code involved), which turns these tests into a multi-minute crawl.
# Set ASAN_OPTIONS yourself to override.
SERVER_ENV = {**os.environ}
SERVER_ENV.setdefault("ASAN_OPTIONS", "detect_stack_use_after_return=0")


class Server:
    """A baton-server child process on a free port."""

    def __init__(self, wal: str | None = None, env: dict[str, str] | None = None,
                 lease_ms: int | None = None, extra_args: list[str] | None = None) -> None:
        """In memory (--no-wal) by default; pass a path to run durably on that log.
        `env` adds to (or overrides) the server's environment. `lease_ms` shortens leases."""
        storage = ["--wal", wal] if wal else ["--no-wal"]
        lease = ["--lease-ms", str(lease_ms)] if lease_ms else []
        self.proc = subprocess.Popen(
            [SERVER, "--host", "127.0.0.1", "--port", "0", *storage, *lease, *(extra_args or [])],
            stderr=subprocess.PIPE,
            text=True,
            env={**SERVER_ENV, **(env or {})},
        )
        assert self.proc.stderr is not None
        # With a WAL, "replayed N records ..." comes first. Read until "listening on HOST:PORT".
        self.log: list[str] = []
        m = None
        while m is None:
            line = self.proc.stderr.readline()
            if not line:  # the server exited before listening
                self.proc.wait(timeout=10)
                self.proc.stderr.close()
                raise ServerDidNotStart(self.proc.returncode, "".join(self.log))
            self.log.append(line)
            m = re.search(r"listening on [\d.]+:(\d+)", line)
        self.port = int(m.group(1))
        # Keep draining stderr so the server can never block on a full pipe.
        self.clients: list[Client] = []
        threading.Thread(target=self._drain, daemon=True).start()

    def _drain(self) -> None:
        assert self.proc.stderr is not None
        for line in self.proc.stderr:
            self.log.append(line)
        self.proc.stderr.close()  # EOF: the server exited

    def connect(self) -> Client:
        c = Client(self.port)
        self.clients.append(c)
        return c

    def stop(self, sig: int = signal.SIGTERM) -> int:
        if self.proc.poll() is None:
            self.proc.send_signal(sig)
        code = self.proc.wait(timeout=10)
        for c in self.clients:
            c.close()
        return code


class ServerDidNotStart(Exception):
    def __init__(self, code: int, log: str) -> None:
        super().__init__(f"server exited with {code} before listening:\n{log}")
        self.code = code
        self.log = log


class Client:
    def __init__(self, port: int, host: str = "127.0.0.1") -> None:
        self.sock = socket.create_connection((host, port), timeout=10)
        self.buf = b""
        self.next_id = 1

    def send_raw(self, data: bytes) -> None:
        self.sock.sendall(data)

    def send(self, op: str, **fields) -> int:
        req_id = self.next_id
        self.next_id += 1
        self.send_raw((json.dumps({"req_id": req_id, "op": op, **fields}) + "\n").encode())
        return req_id

    def recv(self) -> dict:
        while b"\n" not in self.buf:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("server closed the connection")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line)

    def call(self, op: str, **fields) -> dict:
        req_id = self.send(op, **fields)
        resp = self.recv()
        assert resp["req_id"] == req_id, resp
        return resp

    def at_eof(self, timeout: float = 5.0) -> bool:
        """True if the server closes this connection (after any buffered replies)."""
        self.sock.settimeout(timeout)
        try:
            return self.sock.recv(1) == b""
        except ConnectionResetError:
            return True
        except socket.timeout:
            return False

    def close(self) -> None:
        self.sock.close()


class ServerTest(unittest.TestCase):
    def setUp(self) -> None:
        self.server = Server()

    def tearDown(self) -> None:
        code = self.server.stop()
        log = "".join(self.server.log)
        # AddressSanitizer reports go to stderr; a clean exit must not have any.
        self.assertNotIn("ERROR: AddressSanitizer", log, log)
        self.assertNotIn("runtime error:", log, log)  # UBSan
        self.assertEqual(code, 0, f"server exited with {code}\n{log}")

    def assert_alive(self) -> None:
        """The server still answers a fresh client."""
        c = self.server.connect()
        self.assertTrue(c.call("list")["ok"])
        c.close()

    # ---- the basics ----

    def test_create_claim_complete(self) -> None:
        c = self.server.connect()
        self.assertEqual(c.call("create", title="t")["task"]["id"], 1)
        claim = c.call("claim", agent="a")
        self.assertTrue(claim["ok"], claim)
        self.assertEqual(claim["task"]["holder"], "a")
        self.assertTrue(c.call("complete", agent="a", task=1, text="done")["ok"])
        tasks = c.call("list", state="done")["tasks"]
        self.assertEqual([t["id"] for t in tasks], [1])

    # ---- TCP is a byte stream: requests can be split or merged arbitrarily ----

    def test_request_split_into_single_bytes(self) -> None:
        c = self.server.connect()
        c.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)  # really send tiny segments
        for b in b'{"req_id": 7, "op": "create", "title": "slow"}\n':
            c.send_raw(bytes([b]))
            time.sleep(0.001)
        resp = c.recv()
        self.assertEqual(resp["req_id"], 7)
        self.assertTrue(resp["ok"])

    def test_pipelined_requests_answered_in_order(self) -> None:
        c = self.server.connect()
        batch = b"".join(
            (json.dumps({"req_id": i, "op": "create", "title": f"t{i}"}) + "\n").encode()
            for i in range(1, 201)
        )
        batch += b'{"req_id": 201, "op": "list"}\n'
        c.send_raw(batch)  # 201 requests in one write
        for i in range(1, 201):
            resp = c.recv()
            self.assertEqual(resp["req_id"], i)
            self.assertEqual(resp["task"]["id"], i)
        # The list was sent after the creates on the same connection, so it must see all of them.
        self.assertEqual(len(c.recv()["tasks"]), 200)

    def test_crlf_and_blank_lines_are_tolerated(self) -> None:
        c = self.server.connect()
        c.send_raw(b'\r\n\n{"req_id": 1, "op": "list"}\r\n')
        self.assertEqual(c.recv()["req_id"], 1)

    # ---- the group-commit ordering fix ----

    def test_two_claims_in_one_batch_cannot_both_win(self) -> None:
        # Both lines arrive in a single read(), so they are handled in the same loop iteration.
        # If the server validated the whole batch before applying any of it, both would succeed.
        c = self.server.connect()
        c.call("create", title="only one")
        c.send_raw(
            b'{"req_id": 10, "op": "claim", "agent": "a", "task": 1}\n'
            b'{"req_id": 11, "op": "claim", "agent": "b", "task": 1}\n'
        )
        first, second = c.recv(), c.recv()
        self.assertTrue(first["ok"], first)
        self.assertEqual(second["code"], "TASK_TAKEN", second)

    def test_many_clients_race_for_one_task(self) -> None:
        setup = self.server.connect()
        setup.call("create", title="contested")
        clients = [self.server.connect() for _ in range(50)]
        lines = [
            (json.dumps({"req_id": 1, "op": "claim", "agent": f"agent-{i}", "task": 1}) + "\n").encode()
            for i in range(50)
        ]
        for c, line in zip(clients, lines):  # fire all claims before reading any reply
            c.send_raw(line)
        results = [c.recv() for c in clients]
        winners = [r for r in results if r["ok"]]
        self.assertEqual(len(winners), 1, results)
        self.assertTrue(all(r["code"] == "TASK_TAKEN" for r in results if not r["ok"]))
        holder = setup.call("list")["tasks"][0]["holder"]
        self.assertEqual(holder, winners[0]["task"]["holder"])

    # ---- bad input never kills the server or the connection ----

    def test_malformed_json_gets_error_and_connection_stays_usable(self) -> None:
        c = self.server.connect()
        c.send_raw(b"this is not json\n")
        err = c.recv()
        self.assertFalse(err["ok"])
        self.assertEqual(err["code"], "BAD_REQUEST")
        self.assertTrue(c.call("list")["ok"])

    def test_protocol_errors_keep_req_id(self) -> None:
        c = self.server.connect()
        c.send_raw(b'{"req_id": 5, "op": "complete", "agent": "a"}\n')  # no task
        err = c.recv()
        self.assertEqual(err["req_id"], 5)
        self.assertEqual(err["code"], "BAD_REQUEST")

    def test_overlong_line_is_rejected_and_connection_closed(self) -> None:
        c = self.server.connect()
        try:
            c.send_raw(b"x" * (2 << 20))  # 2 MiB, no newline
        except (BrokenPipeError, ConnectionResetError):
            pass  # the server may hang up before we finish sending; that is fine too
        try:
            err = c.recv()
            self.assertEqual(err["code"], "BAD_REQUEST")
            self.assertIn("1 MiB", err["message"])
        except (ConnectionError, OSError):
            pass  # RST raced ahead of the error reply
        self.assert_alive()

    # ---- clients that go away ----

    def test_disconnect_mid_line(self) -> None:
        c = self.server.connect()
        c.send_raw(b'{"req_id": 1, "op": "create", "ti')
        c.close()
        time.sleep(0.1)
        self.assert_alive()
        # The half-sent create must not have happened.
        self.assertEqual(self.server.connect().call("list")["tasks"], [])

    def test_half_close_still_gets_replies(self) -> None:
        # Like `printf '...' | nc`: send requests, then shutdown(SHUT_WR). The server must still
        # answer what it received, then close its side.
        c = self.server.connect()
        c.send_raw(b'{"req_id": 1, "op": "create", "title": "a"}\n{"req_id": 2, "op": "list"}\n')
        c.sock.shutdown(socket.SHUT_WR)
        self.assertEqual(c.recv()["req_id"], 1)
        self.assertEqual(c.recv()["req_id"], 2)
        self.assertTrue(c.at_eof())

    def test_reset_with_pending_output(self) -> None:
        c = self.server.connect()
        for i in range(300):
            c.call("create", title="x" * 1000)
        c.send_raw(b'{"req_id": 9999, "op": "list"}\n')  # big reply we never read
        time.sleep(0.05)
        # SO_LINGER with timeout 0 makes close() send an RST instead of a FIN.
        c.sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        c.close()
        time.sleep(0.1)
        self.assert_alive()

    # ---- partial writes ----

    def test_slow_reader_gets_complete_large_reply(self) -> None:
        # A ~3 MB list reply is far bigger than a socket send buffer, so the server's send() must
        # return short writes and it has to finish the rest from EPOLLOUT events.
        setup = self.server.connect()
        for i in range(3000):
            setup.send("create", title=f"task-{i}-" + "y" * 1000)
        for _ in range(3000):
            setup.recv()

        slow = self.server.connect()
        slow.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        slow.send("list")
        time.sleep(0.3)  # let the server fill both socket buffers and hit EAGAIN

        # While the big reply is stuck, other clients must still be served promptly.
        start = time.monotonic()
        self.assertTrue(setup.call("create", title="meanwhile")["ok"])
        self.assertLess(time.monotonic() - start, 1.0)

        # Now read it slowly, in small pieces.
        data = b""
        while not data.endswith(b"\n"):
            chunk = slow.sock.recv(8192)
            self.assertTrue(chunk, "server closed mid-reply")
            data += chunk
        reply = json.loads(data)
        self.assertGreater(len(data), 3_000_000)
        self.assertEqual(len(reply["tasks"]), 3000)  # "meanwhile" was created after the list

    # ---- shutdown ----

    def test_sigterm_exits_cleanly_with_clients_connected(self) -> None:
        clients = [self.server.connect() for _ in range(5)]
        clients[0].call("list")
        # tearDown sends SIGTERM and checks the exit code is 0 with no sanitizer reports.
        del clients


# ---------------------------------------------------------------------------------------------
# Durable mode: the same server with --wal. Each test gets its own log in a temp directory and
# restarts the server on it, sometimes with kill -9, sometimes after damaging the file.
# ---------------------------------------------------------------------------------------------

RECORD_CREATE = 1


def encode_record(rtype: int, payload: bytes) -> bytes:
    """The WAL record layout from docs/design.md, built independently of the C++ code."""
    body = bytes([rtype]) + payload
    return struct.pack("<II", len(body), zlib.crc32(body)) + body


def decode_log(data: bytes) -> list[tuple[int, dict]]:
    """Parse a whole log; asserts every record is intact."""
    out, off = [], 0
    while off < len(data):
        length, crc = struct.unpack_from("<II", data, off)
        body = data[off + 8 : off + 8 + length]
        assert len(body) == length, "short record"
        assert zlib.crc32(body) == crc, "crc mismatch"
        out.append((body[0], json.loads(body[1:])))
        off += 8 + length
    return out


def task_summary(server: Server) -> list[tuple]:
    """State that must survive a restart (lease_expires_in_ms changes, so leave it out)."""
    tasks = server.connect().call("list")["tasks"]
    return [(t["id"], t["title"], t["state"], t.get("holder"), t.get("summary")) for t in tasks]


class DurableServerTest(unittest.TestCase):
    """Helpers for tests that run the server on a log in a temp directory and restart it."""

    def setUp(self) -> None:
        self.dir = tempfile.TemporaryDirectory()
        self.wal = os.path.join(self.dir.name, "baton.wal")
        self.servers: list[Server] = []

    def tearDown(self) -> None:
        for s in self.servers:
            if s.proc.poll() is None:
                s.stop()
            log = "".join(s.log)
            self.assertNotIn("ERROR: AddressSanitizer", log, log)
            self.assertNotIn("runtime error:", log, log)
        self.dir.cleanup()

    def start(self, env: dict[str, str] | None = None, lease_ms: int | None = None,
              extra_args: list[str] | None = None) -> Server:
        s = Server(wal=self.wal, env=env, lease_ms=lease_ms, extra_args=extra_args)
        self.servers.append(s)
        return s

    def stop(self, s: Server, sig: int = signal.SIGTERM) -> str:
        code = s.stop(sig)
        if sig == signal.SIGTERM:
            self.assertEqual(code, 0, "".join(s.log))
        time.sleep(0.05)  # let the drain thread pick up the last lines
        return "".join(s.log)

    def make_some_state(self, s: Server) -> None:
        a = s.connect()
        for title in ("one", "two", "three"):
            self.assertTrue(a.call("create", title=title)["ok"])
        self.assertTrue(a.call("claim", agent="agent-a", task=1)["ok"])
        self.assertTrue(a.call("complete", agent="agent-a", task=1, text="finished")["ok"])
        self.assertTrue(a.call("claim", agent="agent-b", task=2)["ok"])


class WalTest(DurableServerTest):
    def test_state_survives_clean_restart(self) -> None:
        s = self.start()
        self.make_some_state(s)
        before = task_summary(s)
        self.stop(s)
        s2 = self.start()
        self.assertIn("replayed 6 records", "".join(s2.log))  # 3 creates, 2 claims, 1 complete
        self.assertEqual(task_summary(s2), before)
        # The next id continues after the replayed ones instead of reusing 1.
        self.assertEqual(s2.connect().call("create", title="four")["task"]["id"], 4)

    def test_state_survives_kill_9(self) -> None:
        s = self.start()
        self.make_some_state(s)
        before = task_summary(s)
        self.stop(s, signal.SIGKILL)  # no shutdown code runs at all
        self.assertEqual(task_summary(self.start()), before)

    def test_log_format_matches_the_design_doc(self) -> None:
        # Decoding with Python's zlib.crc32 checks the C++ CRC against an independent one.
        s = self.start()
        s.connect().call("create", title="hello")
        self.stop(s)
        records = decode_log(Path(self.wal).read_bytes())
        self.assertEqual(len(records), 1)
        rtype, payload = records[0]
        self.assertEqual(rtype, RECORD_CREATE)
        self.assertEqual(payload["title"], "hello")
        self.assertEqual(payload["id"], 1)

    def test_torn_tail_is_cut_off_on_restart(self) -> None:
        s = self.start()
        self.make_some_state(s)
        before = task_summary(s)
        self.stop(s, signal.SIGKILL)
        good_size = os.path.getsize(self.wal)
        # Simulate dying halfway through writing a record: append the first part of one.
        torn = encode_record(RECORD_CREATE, b'{"id":4,"title":"lost","description":"","ts":0}')
        with open(self.wal, "ab") as f:
            f.write(torn[: len(torn) // 2])
        s2 = self.start()
        self.assertIn("truncated a torn tail", "".join(s2.log))
        self.assertEqual(os.path.getsize(self.wal), good_size)
        self.assertEqual(task_summary(s2), before)
        s2.connect().call("create", title="four")
        self.stop(s2)
        # New records went right after the good ones: the next restart is clean.
        s3 = self.start()
        self.assertNotIn("truncated", "".join(s3.log))
        self.assertEqual(len(task_summary(s3)), 4)

    def test_damaged_log_refuses_to_start(self) -> None:
        s = self.start()
        self.make_some_state(s)
        self.stop(s)
        data = bytearray(Path(self.wal).read_bytes())
        data[12] ^= 0xFF  # inside the first record's payload; four good records follow
        Path(self.wal).write_bytes(bytes(data))
        with self.assertRaises(ServerDidNotStart) as ctx:
            self.start()
        self.assertEqual(ctx.exception.code, 1)
        self.assertIn("Refusing to start", ctx.exception.log)
        self.assertEqual(Path(self.wal).read_bytes(), bytes(data))  # left untouched

    def test_group_commit_covers_a_batch_with_one_fsync(self) -> None:
        s = self.start()
        c = s.connect()
        n = 50
        # One write, so the whole batch lands in one read() and one loop iteration.
        c.send_raw(b"".join(
            (json.dumps({"req_id": i, "op": "create", "title": f"t{i}"}) + "\n").encode()
            for i in range(n)
        ))
        for i in range(n):
            self.assertEqual(c.recv()["req_id"], i)
        log = self.stop(s)
        m = re.search(r"wal: (\d+) records in (\d+) fsyncs", log)
        self.assertIsNotNone(m, log)
        records, fsyncs = int(m.group(1)), int(m.group(2))
        self.assertEqual(records, n)
        # Normally 1. Allow a few in case the kernel split the data across reads.
        self.assertLessEqual(fsyncs, 5, log)

    def test_fsync_really_reaches_the_kernel(self) -> None:
        # kill -9 cannot catch a missing fsync: the page cache survives a process crash, so the
        # crash test passes even with fsync deleted (checked by hand). This test watches the
        # syscalls themselves instead. Needs strace, which the dev container has and CI does not.
        if shutil.which("strace") is None:
            self.skipTest("strace not installed")
        # LeakSanitizer cannot run under ptrace and would fail the exit; the other checks stay on.
        asan = SERVER_ENV.get("ASAN_OPTIONS", "")
        s = self.start(env={"ASAN_OPTIONS": f"{asan}:detect_leaks=0".lstrip(":")})
        trace = os.path.join(self.dir.name, "trace")
        # Attach to the running server rather than launching it under strace, so SIGTERM still
        # goes straight to the server; strace exits on its own when the server does.
        tracer = subprocess.Popen(
            ["strace", "-qq", "-e", "trace=fsync", "-o", trace, "-p", str(s.proc.pid)],
            stderr=subprocess.PIPE, text=True,
        )
        try:
            # Wait until strace has attached: the server shows a TracerPid in /proc.
            deadline = time.monotonic() + 5
            while "TracerPid:\t0" in Path(f"/proc/{s.proc.pid}/status").read_text():
                if tracer.poll() is not None or time.monotonic() > deadline:
                    self.skipTest(f"strace cannot attach here: {tracer.stderr.read()[:200]}")
                time.sleep(0.02)
            c = s.connect()
            for i in range(3):  # one at a time: three loop iterations, three commits
                self.assertTrue(c.call("create", title=f"t{i}")["ok"])
            self.stop(s)
            tracer.wait(timeout=10)
        finally:
            if tracer.poll() is None:
                tracer.kill()
            tracer.stderr.close()
        calls = [line for line in Path(trace).read_text().splitlines() if "fsync(" in line]
        self.assertEqual(len(calls), 3, "\n".join(calls))
        self.assertTrue(all(line.rstrip().endswith("= 0") for line in calls), calls)

    def test_no_group_commit_fsyncs_every_write(self) -> None:
        # The benchmark-only mode: same batch as above, one fsync per record instead of ~1.
        s = self.start(extra_args=["--no-group-commit"])
        c = s.connect()
        n = 50
        c.send_raw(b"".join(
            (json.dumps({"req_id": i, "op": "create", "title": f"t{i}"}) + "\n").encode()
            for i in range(n)
        ))
        for i in range(n):
            self.assertEqual(c.recv()["req_id"], i)
        self.assertIn(f"wal: {n} records in {n} fsyncs", self.stop(s))

    def test_reads_and_errors_do_not_fsync(self) -> None:
        s = self.start()
        c = s.connect()
        c.call("list")
        self.assertFalse(c.call("claim", agent="a", task=99)["ok"])
        self.assertIn("wal: 0 records in 0 fsyncs", self.stop(s))


# ---------------------------------------------------------------------------------------------
# Leases: real time, short leases (--lease-ms), so expiry is observable in well under a second.
# ---------------------------------------------------------------------------------------------

LEASE_MS = 400


def state_of(c: Client, task: int) -> dict:
    return next(t for t in c.call("list")["tasks"] if t["id"] == task)


class LeaseTest(DurableServerTest):
    """Every server here has a short lease."""

    def start(self, env: dict[str, str] | None = None, lease_ms: int | None = LEASE_MS) -> Server:
        return super().start(env=env, lease_ms=lease_ms)

    def test_idle_server_expires_the_lease_on_its_own(self) -> None:
        s = self.start()
        c = s.connect()
        c.call("create", title="t")
        self.assertTrue(c.call("claim", agent="a", task=1)["ok"])
        # Send nothing for longer than the lease. Within an iteration, expiries are handled AFTER
        # requests, so if the loop had not woken up by itself, this list would still see the task
        # as claimed. Seeing it open proves the epoll_wait timeout fired.
        time.sleep(LEASE_MS / 1000 + 0.3)
        self.assertEqual(state_of(c, 1)["state"], "open")
        # The agent that lost it is told, in words, and can't complete it.
        r = c.call("complete", agent="a", task=1, text="too late")
        self.assertFalse(r["ok"])
        self.assertEqual(r["code"], "NOT_HOLDER")
        self.assertIn("lease expired", r["message"])
        # Someone else can take it, and sees it is the second attempt.
        r = c.call("claim", agent="b", task=1)
        self.assertTrue(r["ok"], r)
        self.assertEqual(r["task"]["attempts"], 2)

    def test_reclaim_is_on_time(self) -> None:
        s = self.start()
        c = s.connect()
        c.call("create", title="t")
        claimed_at = time.monotonic()
        c.call("claim", agent="a", task=1)
        while state_of(c, 1)["state"] != "open":
            time.sleep(0.01)
        took = time.monotonic() - claimed_at
        self.assertGreaterEqual(took, LEASE_MS / 1000 - 0.02)  # not early...
        self.assertLess(took, LEASE_MS / 1000 + 0.25)  # ...and not much late

    def test_heartbeats_keep_the_lease(self) -> None:
        s = self.start()
        c = s.connect()
        c.call("create", title="t")
        c.call("claim", agent="a", task=1)
        end = time.monotonic() + 3 * LEASE_MS / 1000
        while time.monotonic() < end:
            r = c.call("heartbeat", agent="a", task=1)
            self.assertTrue(r["ok"], r)
            time.sleep(LEASE_MS / 4000)
        t = state_of(c, 1)
        self.assertEqual((t["state"], t["holder"]), ("claimed", "a"))
        self.assertTrue(c.call("complete", agent="a", task=1, text="done")["ok"])

    def test_heartbeat_from_another_agent_is_refused(self) -> None:
        s = self.start()
        c = s.connect()
        c.call("create", title="t")
        c.call("claim", agent="a", task=1)
        r = c.call("heartbeat", agent="b", task=1)
        self.assertEqual(r["code"], "NOT_HOLDER")
        self.assertEqual(r["held_by"]["agent"], "a")

    def test_expiry_is_logged_and_survives_restart(self) -> None:
        s = self.start()
        c = s.connect()
        c.call("create", title="t")
        c.call("claim", agent="a", task=1)
        while state_of(c, 1)["state"] != "open":
            time.sleep(0.01)
        self.stop(s, signal.SIGKILL)
        records = decode_log(Path(self.wal).read_bytes())
        self.assertEqual([r[0] for r in records], [1, 2, 7])  # Create, Claim, Expire
        self.assertEqual(state_of(self.start().connect(), 1)["state"], "open")

    def test_restart_gives_held_tasks_a_fresh_lease(self) -> None:
        s = self.start()
        c = s.connect()
        c.call("create", title="t")
        c.call("claim", agent="a", task=1)
        self.stop(s, signal.SIGKILL)
        time.sleep(LEASE_MS / 1000 + 0.1)  # down for longer than the whole lease
        c2 = self.start().connect()
        # Still held right after restart: the dead time doesn't count against the agent...
        t = state_of(c2, 1)
        self.assertEqual(t["state"], "claimed")
        self.assertGreater(t["lease_expires_in_ms"], LEASE_MS // 2)
        # ...and a live agent keeps it by heartbeating.
        self.assertTrue(c2.call("heartbeat", agent="a", task=1)["ok"])


    # ---- notes and release ----

    def test_handoff_notes_survive_expiry_and_restart(self) -> None:
        # The design doc's story: C notes progress, then dies; its lease expires; the server is
        # restarted for good measure; A claims the task and reads C's note.
        s = self.start()
        c = s.connect()
        c.call("create", title="add inference route")
        c.call("claim", agent="agent-c", task=1)
        self.assertTrue(c.call("note", agent="agent-c", task=1,
                               text="loader refactored; tests failing on empty payload")["ok"])
        while state_of(c, 1)["state"] != "open":  # agent-c stops heartbeating
            time.sleep(0.01)
        self.stop(s, signal.SIGKILL)
        r = self.start().connect().call("claim", agent="agent-a", task=1)
        self.assertTrue(r["ok"], r)
        notes = r["task"]["notes"]
        self.assertEqual([(n["agent"], n["text"]) for n in notes],
                         [("agent-c", "loader refactored; tests failing on empty payload")])
        self.assertEqual(r["task"]["attempts"], 2)

    def test_release_hands_the_task_back_with_its_reason(self) -> None:
        s = self.start()
        c = s.connect()
        c.call("create", title="t")
        c.call("claim", agent="a", task=1)
        self.assertEqual(c.call("release", agent="b", task=1)["code"], "NOT_HOLDER")
        self.assertTrue(c.call("release", agent="a", task=1, text="needs a schema change")["ok"])
        r = c.call("claim", agent="b", task=1)
        self.assertTrue(r["ok"], r)
        self.assertEqual(r["task"]["notes"][-1]["text"], "Released: needs a schema change")
        # a's leftover lease must not take the task away from b early.
        time.sleep(LEASE_MS / 2000)
        self.assertEqual(state_of(c, 1)["holder"], "b")


    # ---- path locks ----

    def test_path_lock_conflict_names_the_holder(self) -> None:
        s = self.start(lease_ms=60_000)
        c = s.connect()
        for title in ("route", "loader", "docs"):
            c.call("create", title=title)
        self.assertTrue(c.call("claim", agent="agent-c", task=2, paths=["models/loader.py"])["ok"])
        r = c.call("claim", agent="agent-b", task=1, paths=["api/predict/", "models/"])
        self.assertFalse(r["ok"])
        self.assertEqual(r["code"], "PATH_LOCKED")
        self.assertEqual(r["held_by"]["agent"], "agent-c")
        self.assertEqual(r["held_by"]["task"], 2)
        self.assertIn("locked by agent-c (task 2)", r["message"])
        # All or nothing: api/predict/ was not locked by the refused claim.
        self.assertTrue(c.call("claim", agent="agent-d", task=3, paths=["api/"])["ok"])
        # lock_paths on a held task: refused while someone holds an overlapping path...
        r = c.call("lock", agent="agent-d", task=3, paths=["models/"])
        self.assertEqual(r["code"], "PATH_LOCKED")
        # ...and granted once they finish.
        c.call("complete", agent="agent-c", task=2, text="done")
        r = c.call("lock", agent="agent-d", task=3, paths=["models/"])
        self.assertTrue(r["ok"], r)
        self.assertEqual(r["paths"], ["api/", "models/"])

    def test_dot_dot_paths_are_rejected(self) -> None:
        c = self.start().connect()
        c.call("create", title="t")
        r = c.call("claim", agent="a", task=1, paths=["src/../secrets"])
        self.assertEqual(r["code"], "BAD_REQUEST")

    def test_locks_survive_kill_9(self) -> None:
        s = self.start(lease_ms=60_000)
        c = s.connect()
        c.call("create", title="t1")
        c.call("create", title="t2")
        c.call("claim", agent="a", task=1, paths=["src/"])
        c.call("lock", agent="a", task=1, paths=["docs/"])
        self.stop(s, signal.SIGKILL)
        c2 = self.start(lease_ms=60_000).connect()
        for path in ("src/x.cpp", "docs/"):
            r = c2.call("claim", agent="b", task=2, paths=[path])
            self.assertEqual(r["code"], "PATH_LOCKED", (path, r))

    def test_expired_lease_frees_its_locks(self) -> None:
        s = self.start()
        c = s.connect()
        c.call("create", title="t1")
        c.call("create", title="t2")
        c.call("claim", agent="a", task=1, paths=["api/", "models/loader.py"])
        self.assertEqual(c.call("claim", agent="b", task=2, paths=["api/x"])["code"], "PATH_LOCKED")
        while state_of(c, 1)["state"] != "open":  # a stops heartbeating
            time.sleep(0.01)
        self.assertEqual(state_of(c, 1)["paths"], [])
        self.assertTrue(c.call("claim", agent="b", task=2, paths=["api/x", "models/"])["ok"])


if __name__ == "__main__":
    if not Path(SERVER).exists():
        sys.exit(f"server binary not found at {SERVER}; build it or set BATON_SERVER")
    unittest.main()
