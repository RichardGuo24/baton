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
