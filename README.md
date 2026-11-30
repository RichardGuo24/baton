# Baton

A crash-safe coordination server that lets several AI coding agents work on one repo at the same time without stepping on each other.

Agents connect over [MCP](https://modelcontextprotocol.io). They claim tasks, **lock the files they are about to edit**, leave **handoff notes** as they go, and mark work done. If an agent crashes, its task and file locks are reclaimed after one lease period, and the next agent picks up from its notes instead of starting over.

The server is written from scratch in C++20: a single-threaded `epoll` event loop, a write-ahead log with replay-based crash recovery, a lease heap, and a path trie for hierarchical file locks.

> **Status:** early development. The protocol, MCP shim, epoll event loop, create/claim/complete, the write-ahead log with group commit and crash recovery, leases with expiry, handoff notes and hierarchical path locks work, with measured benchmarks and a chaos test that runs in containers (Kubernetes manifests and GKE Terraform are written but not yet run on a cluster). See [Roadmap](#roadmap).

## How it works

```
 Agent A ... Agent D                (Claude Code, etc.)
    | MCP (stdio)
 Python MCP shim, one per agent     (auto-heartbeats every 20 s)
    | newline-delimited JSON over TCP
 baton-server (C++20, one thread)
    epoll loop -> handler -> WAL append + fsync -> apply -> reply
    state: task table, lease heap, path trie
    baton.wal replayed on startup
```

- **Atomic claims.** One thread applies requests in order, so two agents can never hold the same task.
- **Durable before "ok".** Every change is appended to the log and `fsync`'d before the agent hears back. Requests in the same loop iteration share one `fsync` (group commit).
- **Leases.** A claim lives 60 s past its last heartbeat. Dead agent, no heartbeats, task and locks go back to the pool.
- **Hierarchical file locks.** Locking `src/` blocks `src/parser/lexer.cpp` and the reverse; siblings never conflict.
- **Handoff notes.** The next agent to claim a task gets every note from earlier attempts.

Full design: [docs/design.md](docs/design.md). What it does not handle yet: [docs/known-gaps.md](docs/known-gaps.md).

## Layout

```
server/include/baton/   headers: types, protocol, mutation, task_store, path_trie, lease_heap, wal, event_loop
server/src/             implementations + main.cpp
tests/                  GoogleTest unit tests (spec tests for unbuilt parts are DISABLED_)
shim/                   Python MCP shim (pip install -e shim)
scripts/                smoke, end-to-end and kill -9 crash tests, load generator, benchmarks, profiler, dev container
deploy/                 Dockerfiles, Kubernetes manifests (kind and GKE), Terraform; see deploy/README.md
docs/                   design doc
```

## Build and test

Requires CMake 3.20+ and a C++20 compiler. nlohmann/json and GoogleTest are used from the system if installed (`apt install nlohmann-json3-dev libgtest-dev`, `brew install nlohmann-json googletest`), otherwise downloaded.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DBATON_SANITIZE=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

Run the server and poke it directly:

```bash
./build/server/baton-server --port 7000 --wal baton.wal   # durable: replays baton.wal on start
./build/server/baton-server --port 7000 --no-wal          # in memory only
./build/server/baton-server --port 7000 --lease-ms 500    # short leases, for tests only
python3 scripts/smoke.py
```

### Developing on macOS

The server uses `epoll`, so it only builds on Linux. On macOS, CMake builds the core library and
unit tests and skips `baton-server`. Build the Mac side without sanitizers: with recent macOS and
Apple clang, AddressSanitizer binaries hang at startup inside `malloc` initialization.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DBATON_SANITIZE=OFF
```

To build and run the server, use the Linux dev container (Ubuntu 24.04, same as CI). It needs
Docker Desktop running. Docker Desktop runs a real Linux kernel in a VM it manages itself, so
`epoll`, `fsync` and `kill -9` behave exactly as on Linux.

```bash
scripts/dev.sh test             # build with ASan + UBSan, then unit, end-to-end, smoke, short crash test
scripts/dev.sh crash --kills 150   # kill -9 crash test: load, kill, restart, check invariants
scripts/dev.sh bench            # Release build + benchmarks (docs/benchmarks.md)
scripts/dev.sh perf             # Release build + perf CPU profile
scripts/docker_chaos.sh 20 120  # chaos test in containers: 20 agents, server and agents SIGKILLed
scripts/dev.sh demo             # live dashboard of simulated agents: http://localhost:8080
scripts/dev.sh build            # just build
scripts/dev.sh server           # run baton-server on 127.0.0.1:7000, reachable from the Mac
scripts/dev.sh shell            # shell in the container (repo at /baton, build at /build)
scripts/dev.sh clean            # drop the build volume and the image
```

The repo is bind-mounted, so edits on the Mac show up immediately. The Linux build lives in a Docker
volume, not in `./build`: Mac and Linux object files can't share a directory, and the volume is
faster than the shared folder.

Two limits matter only for week 5's benchmarks. `fsync` goes through Docker's virtual disk, so its
latency differs from bare metal. `perf` is awkward under Docker Desktop's kernel. Report numbers with
the setup named, and profile on a real Linux host if needed.

(Week 1 used a Multipass VM. It kept breaking, with duplicate QEMU processes and dropped mounts, so
it was replaced by the container. See `docs/walkthrough-week1.md`.)

## Use it from an agent

```bash
pip install -e shim
```

Add to the repo's `.mcp.json` (one per agent; give each a distinct id):

```json
{
  "mcpServers": {
    "baton": {
      "command": "baton-shim",
      "env": { "BATON_HOST": "127.0.0.1", "BATON_PORT": "7000", "BATON_AGENT_ID": "agent-a" }
    }
  }
}
```

Tools the agent gets: `create_task`, `list_tasks`, `claim_task`, `lock_paths`, `add_note`, `complete_task`, `release_task`.

## Roadmap

- [x] Wire protocol, mutation codec, MCP shim, CI
- [x] Week 1: epoll event loop; create, list, claim, complete in memory
- [x] Week 2: write-ahead log, replay, `kill -9` crash test
- [x] Week 3: leases with expiry, handoff notes
- [x] Week 4: hierarchical path locks
- [x] Week 5: load generator, benchmarks, `perf` (dogfooding with real agents not done yet)
- [x] Week 6: Kubernetes chaos test: images, manifests, chaos and check jobs, Terraform (Docker version run; kind and GKE runs not yet)

## Benchmarks

Measured on a MacBook Pro (M3 Pro, 18 GB) inside Docker Desktop's Linux VM, Release build, Python
load generator on the same VM over loopback. `fsync` goes through Docker's virtual disk, so these
are not bare-metal disk numbers. Full method, tables and profile: [docs/benchmarks.md](docs/benchmarks.md).

| Measurement | Result |
| --- | --- |
| Claims/s, durable, group commit, 128 connections | 19,648 (p50 1.75 ms, p99 5.67 ms) |
| Claims/s, durable, `fsync` per write, 128 connections | 742 (p50 58.6 ms) |
| Claims/s, durable, 1 connection | 697 (p50 369 µs) |
| Claims/s, in memory (`--no-wal`), 128 connections | 58,405 (server at 95% of one core) |
| Records per `fsync` at 128 connections | 64 |
| Recovery: 10k / 100k / 1M records | 0.026 s / 0.25 s / 2.63 s |
| Lease expiry lateness (500 ms lease, 20 trials) | 1 to 11 ms, median 10 ms |

Each claim in the load is paired with a create and a complete, so the server handles three writes
per claim. Durable mode is disk-bound (server CPU at most 41%); `perf` shows Baton's own code is
under 4% of CPU even when it isn't.
