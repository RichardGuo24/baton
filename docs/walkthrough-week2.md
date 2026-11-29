# Week 2 walkthrough: durability

What got built: the write-ahead log (`server/src/wal.cpp`: CRC-32, record encode/decode,
`WalWriter`, `replay_wal`), group commit wired into the event loop, a minimal `rearm_leases` so the
server can start on a log, durable-mode end-to-end tests (`WalTest` in `scripts/test_server.py`),
and the `kill -9` crash test (`scripts/crash_test.py`). Development moved from a Multipass VM to a
Docker container (`scripts/dev.sh`, `deploy/dev.Dockerfile`).

The rule the whole week serves: **no reply leaves the server until every change it depends on is
in the log and `fsync`'d.**

## How one request flows through the code

Agent A sends `{"req_id": 7, "op": "complete", "agent": "a", "task": 3, "text": "done"}\n`, and in
the same loop iteration agent B sends a `claim`.

1. **Read and split** exactly as in week 1: `epoll_wait` wakes, `on_readable` reads into `in_buf`,
   each complete line goes to `handle_line`.
2. **Prepare.** `TaskStore::prepare` checks A holds task 3 and builds a `CompleteM` with the
   summary and a timestamp. No state changes.
3. **Encode.** `to_record(m)` turns the mutation into `Record{Complete, "{...json...}"}`. This is
   done *before* touching memory because it is the step that can fail on bad input.
4. **Apply.** `store_.apply(m)` marks task 3 Done and returns the response body. B's claim, later
   in the same iteration, sees this change.
5. **Append.** `wal_->append(record)` runs `encode_record`, which builds
   `[len u32][crc32 u32][type u8][payload]` in little-endian and adds it to `buffer_`. Nothing has
   touched the disk yet.
6. **Hold the reply** in `held_`. B's request goes through steps 2 to 6 too.
7. **Commit point** (`commit_and_release_replies`). If `pending_bytes() > 0`, `sync()`:
   - loop on `write()` until every buffered byte is in the file (short writes, `EINTR`);
   - one `fsync()` for both records: this is group commit;
   - any failure throws. The exception leaves `run()`, `main` exits with status 1, and the held
     replies are never sent.
8. **Release replies** in arrival order, then `flush` as in week 1.

On restart, `main` calls `replay_wal`: read the whole file, decode records until the first bad
one, decide torn tail vs. damage (below), truncate a torn tail with `ftruncate` + `fsync`, then
`apply()` every record through the same code the live server used. `rearm_leases` gives every
claimed task a fresh expiry, and only then does the server open the log for appending and listen.

## Design decisions and their alternatives

- **Table-driven CRC-32 vs. bit-at-a-time.** Bitwise is 8 steps per byte; the table precomputes
  all 256 byte outcomes at compile time (`constexpr`). Alternative: hardware CRC32C (SSE4.2 /
  ARMv8 instructions) is much faster, but it is a different polynomial, so the `zlib.crc32`
  cross-check and the known test vector would no longer apply.
- **Checksum covers type + payload, not the length.** A damaged length still shows up: either as
  a short read or as a body whose CRC fails. Alternative: a second CRC over the header, which
  would make the "damaged length" case below unambiguous at 4 more bytes per record.
- **Bytes built with shifts, not `memcpy` of a `uint32_t`.** The file format is fixed
  little-endian whatever the CPU. Reading goes through `unsigned char` to avoid sign extension.
- **`len == 0` is Corrupt.** We never write it (the type byte is always there), and zeros are what
  a file can contain after a power cut when its size was updated but its data blocks weren't.
- **Encode, apply, then append (not "log, then apply").** If `apply()` threw after the record was
  logged, the record would throw again on every replay (apply is deterministic) and the server
  could never restart: a "poison record". Applying first keeps a failing mutation out of the log.
  This is still write-*ahead* where it matters, because no reply leaves before the `fsync`.
- **`sync()` with an empty buffer does nothing.** Reads and errors cost no `fsync`. Tested both by
  the shutdown counters and by `strace`.
- **No retry after a failed `fsync`.** After a failure Linux may have dropped the dirty pages and
  marked them clean, so a retried `fsync` can report success for data that never reached disk
  (PostgreSQL "fsyncgate", 2018). Exit and recover from what is actually on disk. Alternative:
  retry, which is exactly what PostgreSQL did before 2018.
- **`fsync`, not `fdatasync`.** `fdatasync` would be enough for appends (it still flushes the file
  size) and is slightly cheaper. Kept `fsync` per the design doc; a week 5 benchmark candidate.
- **The directory is `fsync`'d when the log is created.** A file's name lives in its directory, so
  without this a power cut could make a new log, and everything acknowledged in it, disappear.
  Only on creation: opening an existing log tries without `O_CREAT` first to know.
- **The destructor drops unsynced bytes.** They were never acknowledged, and a destructor cannot
  report a failed write. Flushing them would be a write that nobody checks.
- **Torn tail vs. damage: scan forward for any valid record.** Alternatives:
  (a) "always treat the first bad record as the end" (PostgreSQL's approach): never refuses to
  start, but silently drops intact records after mid-log damage;
  (b) "a Corrupt record followed by more bytes is damage": fooled by a damaged *length* in the
  middle, which reads as Incomplete and would truncate away intact records.
  The scan is cheap in practice: a torn tail is at most one batch long.
- **Truncation is `fsync`'d.** Otherwise a second crash could bring the garbage back, now sitting
  *in front of* records appended after restart, and the next replay would refuse to start.
- **Replay reads the whole file into memory.** Simple, and the log is small for now. Alternative:
  stream it in chunks; needed once logs are large (see gaps).
- **`rearm_leases` only sets the expiry for now.** Leases don't expire until week 3, which adds the
  heap push and the generation bump.
- **Crash test reuses the end-to-end harness** (`Server`, `Client`, the Python `encode_record`)
  instead of duplicating it.

## Bugs and edge cases hit along the way

- **Server couldn't start on a log.** `main` calls `rearm_leases` after replay, and it was still a
  `todo()` that throws. Week 1 never noticed because `--no-wal` skips replay entirely.
- **Poison-record ordering.** The event loop logged before applying. Nothing triggers it today
  (`prepare` rejects the unbuilt ops), but a future `apply()` bug would have bricked restarts.
- **Commit point skipped `sync()` when no reply was held.** Harmless now, but week 3's lease
  expiries append records that no client is waiting on. Sync is now checked first.
- **A retry loop on `fsync` `EINTR`.** Written first, then removed: Linux doesn't interrupt `fsync`
  on regular files, and a retry loop beside "never retry `fsync`" invites the fsyncgate mistake.
- **kill -9 doesn't tear records.** A single `write()` to a regular file finishes before the
  killed process dies, so the crash test would never exercise torn-tail recovery on its own. It
  now appends half a record after ~30% of kills.
- **kill -9 can't see a missing `fsync`.** Verified: with the `fsync` call deleted, 20 kills still
  passed, because the page cache survives a process crash. Added an `strace` test that counts real
  `fsync` syscalls (it skips in CI, which has no strace).
- **The crash test was checked against planted bugs** (in a scratch copy): replay dropping the
  last record failed in round 2; allowing a second claim of a claimed task failed immediately.
- **LeakSanitizer under ptrace.** Attaching strace made the server exit with status 1: LSan
  refuses to run under ptrace. That test turns off only leak detection. A first version that
  launched the server *under* strace hung, because SIGTERM went to strace instead of the server.
- **Harness expected "listening" as the first stderr line**, but a durable server prints
  "replayed N records" first.

## Known gaps

- **No power-loss testing.** Everything here survives a process crash. Surviving a power cut also
  depends on the `fsync`s actually reaching stable storage. The `strace` test shows they are made,
  not that the disk honors them. Real testing needs a fault-injecting filesystem (e.g. LazyFS or
  dm-log-writes) or a VM whose power is pulled.
- **Out-of-order page loss after a power cut can cause a false refusal.** If a later page of the
  last (unacknowledged) batch reached disk but an earlier one didn't, replay finds a valid record
  after garbage and refuses to start, although nothing acknowledged was lost. Safe direction (no
  silent loss), but it needs a manual truncate. A per-batch commit marker would fix it.
- **The short-write loop has no direct test.** Regular files almost never short-write; testing it
  needs a seam to fake `write()`.
- **Replay holds the whole log in memory and the log never shrinks.** Recovery time and memory
  grow with history. Snapshots and log compaction are future work. The crash test already shows
  the slowdown: 20 kills took 14 s, 150 took 541 s.
- **The forward scan is quadratic in the worst case** (a large garbage region with no valid
  record). Fine for torn tails; would matter for a big damaged file.
- **Docker Desktop's disk is virtual**, so `fsync` latency here is not bare-metal latency.

## Interview questions

1. Walk through what happens between B's request being applied in memory and B receiving "ok".
   Which syscalls run, in what order, and what does each one guarantee?
2. Why does the record carry a CRC when it already carries a length? Describe a crash that the
   length alone would not catch.
3. Why is the event loop's order "encode, apply, append" instead of "append, apply"? What breaks,
   and when, with the other order?
4. `write()` returned success. Why isn't that enough to reply "ok"? What does `fsync` add, and what
   does it still not guarantee?
5. After a failed `fsync`, why not just call it again?
6. Why `fsync` the directory when the log is created? Which failure does this protect against
   that `kill -9` would never show?
7. Replay finds a bad record. How does it decide between truncating and refusing to start? Give an
   example where "Corrupt followed by more bytes means damage" would give the wrong answer.
8. Why must the truncation itself be `fsync`'d?
9. What is group commit, and how do the tests show it is happening? What would you expect to see
   in throughput and latency with it turned off?
10. The crash test passed with `fsync` deleted. Why? What would a test that catches it look like?
11. Why does the crash test append half a record after some kills, instead of relying on the kill
    to tear one?
12. Which invariants does the crash test check, and why does "ids 1..N with no gaps" follow from
    how replay works?
13. Why does `WalWriter`'s destructor throw away buffered records instead of writing them?
14. Heartbeats aren't logged. What does `rearm_leases` do after replay, and what is the cost of
    that choice?
15. Your log is 10 GB. What gets slow, and what would you build next?
