# Week 5 walkthrough: prove it

What got built: a load generator (`scripts/loadgen.py`), a benchmark runner (`scripts/bench.py`),
a profiler script (`scripts/profile.sh`), `scripts/dev.sh bench` and `scripts/dev.sh perf` (Release
builds in their own volume), a benchmark-only `--no-group-commit` flag, and the results in
[benchmarks.md](benchmarks.md) and the README. Not done: dogfooding with real agents.

## How a benchmark request flows

One loadgen connection, one loop: `create`, then `claim` (timed), then `complete`.

1. **Client.** Each loadgen process runs its connections on one asyncio event loop. The claim is
   timed from just before `writer.write` to just after `readline` returns its reply, so the number
   includes Python, loopback TCP and the server.
2. **Server, durable mode with group commit.** The claim's line is read, prepared, applied and
   appended to the WAL buffer, and its reply is held. Every other connection whose request arrived
   in the same `epoll_pwait` wake-up is handled the same way. Then one `write` and one `fsync`
   cover all of them, and the replies go out. At 128 connections that is 64 records per `fsync`.
3. **With `--no-group-commit`,** step 2 calls `sync()` after every append instead. Replies are still
   held to the end of the iteration, so the only difference is the number of `fsync`s.
4. **While the server sits in `fsync`,** it isn't reading. New requests pile up in the kernel's
   socket buffers, which is exactly why the next batch is bigger. Group commit gets better as load
   rises.

## Design decisions and their alternatives

- **One loop of create + claim + complete per connection, each on its own task.** Measures the
  request path without contention. A contended benchmark (everyone claiming the oldest open task)
  would mostly measure `TASK_TAKEN` replies. The crash test already covers contention.
- **The Python load generator, in several processes with asyncio.** No new dependencies (CLAUDE.md).
  The cost is a client that may saturate before the server does. The server's own CPU is recorded
  from `/proc/<pid>/stat` in every run so the table shows which side was the bottleneck: at most 41%
  in durable mode (disk-bound), 95% without the WAL (server-bound). Alternative: `wrk`-style C
  clients, or a C++ load generator.
- **Release build in its own Docker volume.** Sanitizers would dominate the numbers, and the Debug
  build has to stay around for tests.
- **`--no-group-commit` as a real server flag** instead of a patched build. The comparison runs the
  same binary, and an end-to-end test checks the flag really does one `fsync` per write.
- **Recovery logs written directly in the record format** instead of by driving the server. A
  million records through the server would take minutes; writing them takes seconds and gives an
  exact count. The cost is a second encoder (in Python), already cross-checked against the server's
  by the `WalTest` format test.
- **Reclaim lateness read from the log** (`Expire.ts - Claim.expiry`) instead of by polling. A
  polling client wakes the loop, and expiries run at the end of every iteration, so polling would
  make expiry look prompt.
- **`perf` installed on each run, not baked into the dev image.** It's a one-off tool, not a
  dependency. Docker Desktop only exposes software events, so the profile samples `cpu-clock`.
- **No optimization shipped.** The profile shows durable mode bound by `fsync`, and Baton's own code
  under 4% of CPU. The change that would matter, overlapping `fsync` with reading the next batch, is
  a design change (threads, or `io_uring`), written down as a gap rather than rushed in.

## Bugs and edge cases hit along the way

- **A failed `fsync` would have become an ordinary error reply.** The per-request
  `catch (const std::exception&)` would also have caught a `WalError` from the new per-request
  `sync()` call, answered `INTERNAL`, and kept serving after a failed `fsync`. It now rethrows
  `WalError` first. The normal commit point was never affected, because it sits outside that `try`.
- **`strace -e trace=epoll_wait` showed nothing.** arm64 Linux has no `epoll_wait` syscall: glibc
  implements it with `epoll_pwait`. Worth remembering for any arm64 tracing.
- **Expiry lateness is the VM's timer, not Baton.** Asked for a 299 ms timeout, `epoll_pwait` came
  back after 302.8 and 304.6 ms. Measured lateness was 2 to 6 ms in one run and 1 to 11 ms (median
  10 ms) in the next, so it varies with the VM.
- **The first `perf` summary covered 61% of samples.** It had only parsed the top 40 symbols.
  Re-reporting the whole profile fixed it. The second, scripted run matched within about a point per
  category.
- **`strace -c` overhead.** Under `strace`, durable throughput dropped from about 13,700 to 7,300
  claims/s, and cheap syscalls like `sendto` looked expensive. Only the `fsync` average (669 µs)
  was used.

## Interview questions

1. At 128 connections, group commit gives about 26× the throughput of an `fsync` per write. Explain
   where the 26× comes from, and why it gets better as load increases.
2. With one connection, group commit and `fsync` per write perform about the same. Why?
3. Durable mode never goes above 41% CPU. Where is the rest of the time, and what does the server
   do with new requests meanwhile?
4. How would you overlap `fsync` with reading the next batch without breaking "no reply before
   durable" or reply ordering?
5. Your load generator is Python. How do you know the numbers measure the server and not the
   client?
6. Why time only the claim and not the whole loop? What does the client-side latency include?
7. Recovery is linear at about 2.6 µs per record. What dominates it, and what would you do for a
   100M-record log?
8. Why read reclaim lateness from the log instead of polling the server?
9. Lateness was 1 to 11 ms with a 500 ms lease. Where does it come from, and how did you prove it
   wasn't Baton's arithmetic?
10. The profile shows 21% in JSON. Should the WAL switch to a binary payload? Argue from the
    numbers.
11. What does a `cpu-clock` profile miss compared with hardware counters, and why could you only
    use `cpu-clock` here?
12. Why are these numbers not comparable with bare-metal results, and which ones would change most
    on a real server with an NVMe SSD?
13. How would you benchmark contention (many agents racing for the same tasks or paths)?
14. You added `--no-group-commit` to production code for a benchmark. Defend that, or argue for a
    different way.
15. Which single change would you make first to raise durable throughput, and how would you measure
    that it worked?
