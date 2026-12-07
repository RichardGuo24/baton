# Week 6 walkthrough: Kubernetes

What got built: a server image (`deploy/server.Dockerfile`) and a tools image
(`deploy/tools.Dockerfile`); a simulated agent (`scripts/agent_sim.py`); a chaos job
(`scripts/chaos.py`); an invariant check (`scripts/invariant_check.py`) that reuses the crash
test's checks; kustomize manifests with `kind` and GKE overlays (`deploy/k8s`); an orchestration
script (`scripts/k8s_chaos.sh`); a Kubernetes-free version of the same test
(`scripts/docker_chaos.sh`); and Terraform for a one-off GKE cluster (`deploy/terraform`).

What ran: the Docker version of the chaos test (`scripts/docker_chaos.sh 20 120`, twice: 17 server
kills and 92 agent kills in total, about 3,250 claims, every invariant held). The `kind` run is waiting on installing `kind`, and
the GKE run on Richard's go-ahead to spend money. Neither has run yet. The manifests render with
`kubectl kustomize` and the Terraform passes `terraform validate`, but neither has met a real
cluster.

## How the chaos test flows

1. **Server.** StatefulSet `baton`, one replica: pod `baton-0` with PVC `data-baton-0` mounted at
   `/data`. The headless Service `baton` gives it the DNS name `baton-0.baton`. The container runs
   `baton-server --wal /data/baton.wal --lease-ms 3000` as uid 10001.
2. **Agents.** Deployment `baton-agent`. Each container picks a fresh agent id (hostname plus a
   random suffix, so a restarted container is a new agent) and loops: claim the oldest open task
   with 0 to 2 paths (or create work if none is open); heartbeat every second from a thread; work
   for an exponentially distributed time, adding notes and sometimes locking another path; then
   complete it (80%), release it (20%), or, 5% of the time, `os._exit(1)` without a word. Before
   each request it appends a "sent" line to `/ledger/<agent>.jsonl`, and after each "ok" an
   "acked" line.
3. **Chaos.** A Job with a Role that may only list and delete pods. For two minutes it deletes a
   random agent pod, or about 15% of the time `baton-0`, with `gracePeriodSeconds=0` (SIGKILL).
   The StatefulSet recreates `baton-0` on the same PVC, which replays the log; agents notice their
   connection is gone, forget whatever they held, and reconnect through DNS.
4. **Stop.** The script waits for `baton-0` to be ready, scales the agents to 0, and waits for every
   agent pod to be gone.
5. **Check.** A Job reads every ledger, replays the events into the crash test's `Ledger` (which
   checks invariants 1 and 3 as it goes), then compares with the server's state (2 and 5), waits
   for every claimed task to come back to Open within one lease + 1 s (4), and locks `/` to prove no
   lock leaked.

## Design decisions and their alternatives

- **StatefulSet, not Deployment, for the server.** A stable name (`baton-0`), and a PVC tied to
  that name, so the replacement pod replays the same log. A Deployment's rolling update could start
  a second server on the same volume before the first is gone, and two writers on one log would
  break every guarantee.
- **Headless Service.** Agents need *the* server, not a load-balanced one. `baton-0.baton` always
  resolves to the current pod's IP after a restart.
- **SIGKILL, not graceful deletion.** `gracePeriodSeconds=0` is Kubernetes' `kill -9`. A graceful
  SIGTERM would let the server finish its iteration and exit cleanly, which tests much less.
- **A ledger on the node instead of pod logs.** Chaos deletes agent pods, and their logs go with
  them. The ledger is a hostPath, so it outlives the pods but needs every pod on one node. That's
  true for `kind` and for the one-node GKE pool. Alternative: ship acknowledgements to a collector
  service, which would work across nodes and is more machinery.
- **Agents forget their tasks when the connection drops.** After a server restart they can't know
  which of their last requests took effect. Forgetting is the safe choice: the server expires
  those tasks one lease after replay.
- **The checker reuses the crash test's `Ledger` and checks.** One implementation of the
  invariants, tested locally by planted bugs, used in both places.
- **Replay order in the checker.** Claims and heartbeats go by server time, which is exact. "Sent"
  events go by the agent's time before sending, which is no later than the server's. At equal
  milliseconds: sent, then claims, then acked. That last rule came from a false alarm (below).
- **A Docker-only version of the test.** Same images, agents and checks, with `docker kill` as the
  chaos. It runs anywhere Docker does, so the logic got tested before any cluster existed.
- **kustomize, not Helm.** It's built into `kubectl`, and the differences between `kind` and GKE are
  just a replica count and image names.
- **Terraform: one zonal cluster, one node, `deletion_protection = false`.** The smallest thing
  that runs 120 agents. The pod limit is raised to 256 (VPC-native networking), because GKE's
  default of 110 pods per node is less than 120 agents plus the server and system pods.
- **Chaos as an in-cluster Job using the API directly** (stdlib `urllib` with the service-account
  token). No `kubectl` or client library in the image, and RBAC scoped to exactly list and delete
  pods.

## Bugs and edge cases hit along the way

- **Six false alarms from the checker, all in the replay order, none in the server.** For the
  first four, the kept ledgers and `baton.wal` were decoded side by side, and each time the WAL
  showed the server had done the right thing. For 5 and 6, the order of lines in the agents' own
  ledgers (from a local reproduction) was enough to show it:
  1. An agent released a task and claimed again **in the same millisecond**. The checker sorted
     claims before "sent" events at equal times, so it replayed the claim before the release.
     Fix: at equal times, sent, then claims, then acked.
  2. The same race, seen as a path held by two of one agent's tasks. Same fix.
  3. A `lock` was sent at …188, and another agent's `complete_sent` was also logged at …188. The
     lock was checked at its *sent* time, before the complete had been replayed. Fix: check a lock
     at its *ack* time, the latest it can have been applied, once everything before that is known.
  4. That fix exposed the next one: lock, release and re-claim of one task in one millisecond. The
     lock, now replayed after the re-claim, was attached to the new claim, which never had it.
     Fix: a lock belongs to the claim that already existed when the lock was *sent*.
  5. Fix 4 compared milliseconds (`claimed_at <= sent`), so it still failed when the lock was sent
     in the *same* millisecond as the re-claim. This failed CI on `main` after the same code had
     passed on the pull request. Fix: take the claim a lock belongs to from the order of lines in
     the agent's own ledger, which is exact, not from timestamps.
  6. Found while reproducing 5 with the log on tmpfs (fast fsyncs make same-millisecond sequences
     common): lock on task A, complete A, claim task B on the same path, in one millisecond. The
     lock is checked after B's claim, so B seemed to hold the path first. Fix: if A's hold may be
     over, only a lock from an earlier millisecond counts as a conflict.
  After each fix the kept ledgers were replayed again offline. To make sure the loosening hadn't made
  the checker blind, it was run against a server with a planted bug (conflict check ignoring
  descendants): it failed within a second. Then two clean 120 s runs.
- **Keeping evidence.** The first failure's ledger was deleted by the script's cleanup before it
  could be read. `docker_chaos.sh` now copies the ledgers and `baton.wal` out when the check fails.

## Interview questions

1. Why is the server a StatefulSet with one replica and not a Deployment? What would go wrong with
   a Deployment during a rolling update?
2. What does the headless Service give the agents that a normal ClusterIP Service wouldn't?
3. The chaos job deletes pods with `gracePeriodSeconds=0`. Why does that matter for what the test
   proves?
4. Where does the server's log live, and what happens to it when `baton-0` is deleted? When the
   node dies?
5. Why do agents write a ledger file instead of logging to stdout? Why does that force a single
   node, and how would you lift that limit?
6. After the server restarts, an agent drops every task it held. Why is that the safe choice, and
   what does it cost?
7. The checker replays ledger events from many agents. Why must claims be ordered by server time,
   and why does the tie order inside a millisecond matter? Describe the false alarm.
8. What exactly may the chaos job do in the cluster, and why scope its Role that tightly?
9. Why does the check job run only after the agents are scaled to zero?
10. Walk through how invariant 4 (reclaim within a lease) is checked on Kubernetes.
11. Why one zonal GKE cluster with one node? Why raise max pods per node, and what does that
    require?
12. The GKE images are built for amd64 on an arm64 Mac. What could break, and how would you catch
    it before the cloud run?
13. What does this chaos test *not* cover? Name three failure modes it never injects.
14. Why keep a Docker-only version of the test once Kubernetes exists?
15. How would you run this in CI without a cloud bill?
