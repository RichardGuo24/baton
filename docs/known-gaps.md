# Known gaps

Things Baton does not handle yet, or handles in a way with a known cost. Each entry says what the
gap is, why it matters, and what would fix it. Keep this list current: add gaps as they are
found, and move an entry to "Closed" (with the commit) when it is fixed.

## Durability (week 2)

### No power-loss testing
Every durability test so far (`scripts/crash_test.py`, the `WalTest` end-to-end tests) kills the
*process*. The kernel and its page cache keep running, so anything passed to `write()` survives
even without `fsync`. Verified: with the `fsync` call deleted, 20 kills still passed. The
`strace` test (`test_fsync_really_reaches_the_kernel`) proves `fsync` is *called*, not that the
disk actually stores the data when it returns.

- **Why it matters:** "durable before ok" is only proven against process crashes.
- **Fix:** run the crash test on a filesystem that drops unsynced writes on a simulated power
  cut (LazyFS, or `dm-log-writes` with replay), or pull the power on a VM.

### Possible false refusal to start after a power cut
On a power cut the disk may persist the pages of the last batch out of order: a later page
lands, an earlier one doesn't. Replay then sees garbage followed by a valid record, which looks
like mid-log damage, and refuses to start. Nothing acknowledged was lost (that batch was never
`fsync`'d), so this is safe but annoying: someone must truncate the log by hand to the byte
offset given in the error message.

- **Why it matters:** an outage that needs a human, after a crash the server should survive alone.
- **Fix:** write a commit marker (or a batch header with a batch CRC) per `sync()`. Replay keeps
  only complete batches, and anything after the last complete batch is a torn tail by definition.

### The log never shrinks
Every mutation since the server was first started is replayed on every restart, and replay reads
the whole file into memory. Recovery time and memory both grow without bound. The crash test
already shows it: 20 kills took 14 s and 150 took 541 s, mostly because each round replays and
lists a larger history.

- **Why it matters:** the "recovery time" benchmark in week 5 will scale with history, not state.
- **Fix:** periodic snapshots of the task table plus log truncation (compaction); stream replay in
  chunks instead of reading the whole file.

### The short-write loop in `WalWriter::sync` has no direct test
Regular files almost never return a short `write()`, so the loop that handles one is never run
by the tests. It is only verified by reading it.

- **Fix:** a test seam that substitutes `write()` (a function pointer or a small file interface)
  so a test can return short counts and `EINTR`. Not done yet, to keep the production code plain.

### The forward scan in replay is quadratic in the worst case
After the first bad record, replay tries to decode a record at every byte offset to the end of
the file. A torn tail is at most one batch long, so this is cheap in practice. A large damaged
region with no valid record in it would be slow to scan.

- **Fix:** comes for free with the per-batch commit marker above (scan only to the next batch).

### Benchmarks in the Docker container won't reflect real disks
On macOS, Docker Desktop's disk is virtual, so `fsync` latency is not bare-metal latency, and
`perf` is awkward under its kernel.

- **Fix:** report week 5 numbers with the setup named; do the `perf` pass and the headline
  benchmarks on a real Linux host if needed.

### `fsync` where `fdatasync` would do
For an append-only log, `fdatasync` is enough (it still flushes the file size) and is slightly
cheaper. Kept `fsync` because the design doc says so.

- **Fix:** measure both in week 5; switch if the difference shows.

## Leases and notes (week 3)

### Leases run on the wall clock
`SystemClock` reads `std::chrono::system_clock`, which jumps when NTP or an admin corrects the
time. A step backwards makes leases last longer than they should; a step forwards expires them
early, so a healthy agent can lose its task. (`epoll_wait`'s timeout is relative, so the loop
doesn't hang, but the expiry it compares against has moved.)

Measured in the Docker dev container: one 0.08 ms backwards step of the wall clock in 40 s
(week 4). No backwards timestamps appeared in a 53,000-record crash-test log.

- **Fix:** compute leases from `steady_clock`, which never jumps, and keep wall-clock time only
  for the timestamps shown to people. After a restart `rearm_leases` already starts every lease
  fresh, so steady-clock values never need to survive one.

### An agent whose lease expired can't leave a last note
Only the holder may add notes, so a slow agent that comes back after expiry is told
`NOT_HOLDER`, and anything it learned is lost unless it claims the task again.

- **Why it's this way:** letting anyone note a task would interleave two agents' notes.
- **Fix if needed:** accept notes from the previous holder for a grace period, marked as late.

### Restart extends every lease
Heartbeats aren't logged, so after a restart every claimed task gets a fresh full lease. A task
held by an agent that died just before the restart stays held for up to one more lease.

- **Why it's this way:** logging heartbeats would roughly triple log writes (design decision).

### Timing-based tests could flake on a slow machine
The lease end-to-end tests expect reclaim within 250 ms of a 400 ms lease, and the crash test
expects every reclaim within lease + 1 s. With sanitizers on a loaded CI runner, a stall longer
than that would fail them without a real bug. They have been stable locally (5 back-to-back runs
of `LeaseTest`, 150 crash-test kills).

- **Fix if it happens:** widen the slack, or run timing checks only in non-sanitizer builds.

### Crash-test invariant 1 can miss violations
The checker only knows a holder's lease from acknowledged claim and heartbeat replies, and treats
a sent-but-unacknowledged release as a release. Some real double-holds could slip through; none
can be reported falsely. Server-side tracing of lease ownership would make the check exact.

## Path locks (week 4)

### Locks are advisory
Nothing stops an agent from editing a file it never locked. Baton only coordinates agents that ask
first (the shim's tool descriptions tell them to).

- **Fix:** enforcement would have to live where edits happen, e.g. a pre-commit hook or editor
  integration that checks `holder_of` before writing.

### Paths are compared as strings, not as files
Segments are normalized (`src`, `/src/` and `./src` are one node), but nothing is checked against
the filesystem. On a case-insensitive filesystem (macOS by default) `Src/` and `src/` are the
same directory and don't conflict. Symlinks give a file several names that don't conflict.

- **Fix:** have the shim resolve paths (`realpath`, case folding on case-insensitive volumes)
  before sending them; the server stays filesystem-agnostic.

### No waiting, no fairness
A conflicting request is refused straight away. An agent that keeps retrying a busy path can be
starved by others that happen to get in first. (There's no deadlock, because nobody ever waits
while holding.)

- **Fix:** an optional wait queue per path, with FIFO wake-ups and a timeout.

### `PATH_LOCKED` lists every conflict
`conflicts` names every lock below a requested path. Locking `/` in a busy repo could return
thousands of entries in one reply.

- **Fix:** cap the list (say 20) and report the total count.

### `lock` replies carry no lease time
`LockM` has no timestamp, so its reply can't say how long the lease has left (claims and
heartbeats do). Agents already know it from those.

### Crash-test invariant 3 relies on a shared clock
The checker compares the test's own clock (for `lock` ack times) with server timestamps. That's
valid only while both run on one machine, as they do now. It can also miss violations, like
invariant 1.

## Benchmarks and performance (week 5)

### The event loop sits idle during `fsync`
Durable mode is disk-bound: the single thread blocks in `fsync` (about 0.5 to 0.7 ms in the dev
VM) and reads nothing meanwhile. Server CPU never goes above 41%.

- **Fix:** pipeline the commit. A second thread (or `io_uring`) `fsync`s batch N while the loop
  reads and applies batch N+1, and batch N's replies are released when its `fsync` completes. Reply
  ordering per connection still holds, because batches are released in order.

### Numbers come from a VM on a laptop
Every result in `docs/benchmarks.md` was measured in Docker Desktop's VM on a MacBook, with a
virtual disk. `fsync` latency, and so every durable number, would be different on a real Linux
server with an NVMe SSD.

- **Fix:** rerun `scripts/dev.sh bench` on bare-metal Linux and report both.

### The load generator is Python
It's enough to saturate the durable server, but in memory-only mode, at one connection, most of the
measured 48 µs is client overhead. Throughput there plateaued with the server at 95% CPU, so the
plateau is real, but per-request latency at low load isn't the server's alone.

### Not benchmarked
- Contention: many agents racing for the same tasks or overlapping paths.
- Reclaim with the real 60 s lease (only lateness was measured, with a 500 ms lease).
- Recovery beyond 1M records, or with large notes.

### Not dogfooded with real agents
The MCP shim has an import check in CI, but no real coding agents have run against the server yet.

### The server's "exit on failed `fsync`" path is tested only at the `WalWriter` level
`SyncFailureThrows` covers `sync()` throwing on a full disk. Nothing tests, end to end, that the
server then exits without sending the held replies. That would need a filesystem that can be made
to fail on demand (a small tmpfs that fills up, or a FUSE layer).

## Kubernetes (week 6)

### The kind and GKE runs haven't happened
Only the Docker version of the chaos test (`scripts/docker_chaos.sh`) has run. The manifests render
and the Terraform validates, but neither has been applied to a real cluster. `kind` needs
installing (`brew install kind`), and GKE needs a project, billing and an explicit go-ahead.

### The agents' ledger needs a single node
Agents write their acknowledgements to a hostPath, which pods can share only on one node. Fine for
`kind` and the one-node GKE pool, but it caps the test at one node's worth of pods.

- **Fix:** send acknowledgements to a small collector Service (or object storage) instead of a
  local file.

### Chaos only deletes pods
No network partitions, no slow or full disks, no node failures, no clock skew. The server's PVC is
also never lost: with one node, losing the node loses the whole test.

- **Fix:** add network chaos (e.g. Chaos Mesh, or `tc` in a sidecar), a full-disk volume, and on
  GKE, delete the node itself.

### Simulated agents, not real ones
`agent_sim.py` speaks the wire protocol directly. The MCP shim, which real agents use, isn't in the
loop, so its heartbeating and reconnect behavior aren't tested under chaos.

### GKE images are built under emulation
`k8s_chaos.sh gke` builds amd64 images on an arm64 Mac with QEMU. Slow, and not tested yet.

### The tools image runs as root
It writes to the hostPath ledger. The server image runs as uid 10001.

## Protocol and leases (from docs/design.md)

### Retries can repeat non-idempotent writes
If a reply is lost (the connection drops after the `fsync` but before the reply arrives), a
client that retries can apply the same write twice, e.g. `add_note` twice.

- **Fix:** idempotency keys on writes (see "Future work" in `docs/design.md`).

### A hung agent keeps its task forever
The shim heartbeats on its own, so an agent whose process is alive but stuck keeps its lease,
and its locks, until it releases or exits.

- **Fix:** a maximum lease age, after which the task is reclaimed even with heartbeats.

## Closed

(None yet.)
