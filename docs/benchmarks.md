# Benchmarks

Every number here was measured on the machine below, on 2026-11-28, with `scripts/dev.sh bench`
(raw results: [bench/results-2026-11-28.json](bench/results-2026-11-28.json)). None are estimates.

## Machine

| | |
| --- | --- |
| Host | MacBook Pro (Mac15,6), Apple M3 Pro, 12 cores (6 performance + 6 efficiency), 18 GB, macOS 26.5.1 |
| Where Baton ran | Docker Desktop Linux VM: 12 vCPUs, 8 GB, kernel 7.0.12-linuxkit, Ubuntu 24.04 container |
| Disk | Docker's virtual disk, backed by the Mac's SSD. `fsync` goes through the VM to macOS, so its latency is **not** bare-metal SSD latency |
| Build | Release (`-O3`), GCC 13, no sanitizers |
| Client | `scripts/loadgen.py` (Python, asyncio in up to 8 processes), same VM, loopback TCP |

## Throughput and claim latency

Each connection loops: create a task, claim it (timed), complete it. Every task is its own, so
nothing contends: this measures the request path (parse, prepare, apply, WAL append, group
commit, reply). **Each claim comes with a create and a complete, so the server handles 3 write
requests per claim.** Latency is client-side, for the claim request only. 10 s measured after 1 s
of warm-up.

| Mode | Connections | Claims/s | p50 claim latency | p99 | Server CPU | Records per `fsync` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Group commit (default) | 1 | 697 | 369 µs | 1,907 µs | 6% | 1.0 |
| | 8 | 2,757 | 713 µs | 3,076 µs | 11% | 4.0 |
| | 32 | 8,430 | 968 µs | 3,501 µs | 22% | 16.1 |
| | 128 | 19,648 | 1,754 µs | 5,673 µs | 41% | 64.0 |
| `fsync` per write (`--no-group-commit`) | 1 | 621 | 366 µs | 2,096 µs | 6% | 1.0 |
| | 8 | 642 | 3,933 µs | 7,391 µs | 5% | 1.0 |
| | 32 | 698 | 15,244 µs | 27,188 µs | 5% | 1.0 |
| | 128 | 742 | 58,588 µs | 68,011 µs | 5% | 1.0 |
| No WAL (`--no-wal`, memory only) | 1 | 6,772 | 48 µs | 76 µs | 28% | – |
| | 8 | 38,977 | 66 µs | 105 µs | 94% | – |
| | 32 | 53,733 | 196 µs | 248 µs | 95% | – |
| | 128 | 58,405 | 717 µs | 997 µs | 95% | – |

What it shows:

- **Group commit is the main lever.** At 128 connections it handles 26× the claims of an `fsync`
  per write (19,648 vs 742 claims/s), because one `fsync` covers 64 records on average. With an
  `fsync` per write, throughput stays flat around 700 claims/s however many clients there are, and
  latency grows with the queue (p50 58.6 ms at 128 connections).
- **Durable mode is disk-bound, not CPU-bound.** Server CPU stays at 41% or less: the single thread
  spends most of its time blocked in `fsync`, during which it reads nothing. With one connection
  the two modes are almost the same (697 vs 621), since there's only ever one record to commit.
- **Without the WAL the server is CPU-bound.** It plateaus around 58k claims/s at 95% of one core.
  At one connection, the 48 µs p50 is mostly the Python client and the loopback round trip.

## Recovery time

Logs written directly in the server's record format, a realistic mix: each task is created,
claimed with one path, noted and completed. Timed from process start to "listening", which covers
reading the file, checking every CRC, decoding and applying every record, and `rearm_leases`.
3 runs each.

| Records | Log size | Median | Min | Max |
| ---: | ---: | ---: | ---: | ---: |
| 10,000 | 0.8 MB | 0.026 s | 0.026 s | 0.027 s |
| 100,000 | 7.9 MB | 0.252 s | 0.250 s | 0.258 s |
| 1,000,000 | 80.4 MB | 2.632 s | 2.530 s | 2.651 s |

Linear, about 2.6 µs per record. A log that never shrinks means recovery grows with history (see
`known-gaps.md`, "The log never shrinks").

## Lease reclaim

Reclaim time is the lease length plus how late the server notices the expiry. The lateness was
measured with a 500 ms lease, 20 trials, from the log itself (each `Expire` record's timestamp
minus its claim's expiry), with no clients talking to the server meanwhile:

| Lease | Trials | Lateness min | Median | Max |
| ---: | ---: | ---: | ---: | ---: |
| 500 ms | 20 | 1 ms | 10 ms | 11 ms |

So with the default 60 s lease, a dead agent's task should be back in Open about 60.01 s after its
last heartbeat. (The 60 s case itself wasn't run.) The lateness is the VM's timer, not Baton's
arithmetic: traced with `strace`, `epoll_pwait` asked to sleep 299 ms returned after 302.8 and
304.6 ms. A quicker run earlier the same day measured 2 to 6 ms, so it varies.

## Profile (`perf`)

`perf record -e cpu-clock -F 1999` on the Release server, in a privileged container (Docker
Desktop exposes software events, not hardware counters), with 64 connections for 8 s.

**No WAL (CPU-bound, 55,370 claims/s during the profile).** Share of CPU samples:

| Where | Share |
| --- | ---: |
| Kernel: TCP send/receive, `epoll`, syscall entry | 39.1% |
| JSON parse and serialize (nlohmann/json) | 20.9% |
| Other libc (send/read wrappers, `memcpy`, ...) | 16.3% |
| Memory allocation (`malloc`/`free`/`new`/`delete`) | 12.7% |
| Unresolved addresses in `baton-server` | 4.9% |
| Baton's own code (`TaskStore`, `PathTrie`, event loop) | 3.8% |
| libstdc++ (strings, maps) | 2.4% |

**Durable, group commit (`strace -c -w` for 5 s; strace slows the cheap syscalls a lot, so only the
`fsync` row is meaningful):** 949 `fsync`s averaging 669 µs, covering about 64 requests each.

What it means:

- In durable mode the cost that matters is the `fsync` (about 0.5 to 0.7 ms in this VM), and the
  loop sits idle during it. The next step would be to overlap: let a second thread `fsync` batch N
  while the loop reads and applies batch N+1, then release N's replies. That's the classic
  group-commit pipeline. It is not built (see `known-gaps.md`).
- JSON shows up (21% when there's no disk), but durable throughput is bounded by the disk, so
  switching the WAL payload to binary would change little. That matches the design doc's rule:
  "switch only if encoding shows up in `perf`".
- Baton's data structures are under 4% of CPU. The trie, heap and maps aren't the bottleneck.

## Reproducing

```bash
scripts/dev.sh bench            # Release build + all benchmarks, about 3 minutes
scripts/dev.sh bench --quick    # shorter runs, to check the scripts work
scripts/dev.sh perf             # Release build + perf CPU profile, no WAL (add --wal for durable)
```

A second profile run (`scripts/dev.sh perf`) gave the same split within about a percentage point
per category.
