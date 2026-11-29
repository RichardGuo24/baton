# Week 3 walkthrough: leases and notes

What got built: `LeaseHeap` (`server/src/lease_heap.cpp`); leases in `TaskStore` (heartbeat,
`collect_expired`, `ExpireM`, a real `rearm_leases`); the event loop as the lease timer
(`epoll_timeout_ms`, `expire_leases` in `server/src/event_loop.cpp`); `note` and `release`; one
shared holder check that produces every `NOT_HOLDER` error; a `--lease-ms` flag so tests can use
short leases; lease and handoff end-to-end tests (`LeaseTest` in `scripts/test_server.py`); and a
crash test that now checks invariants 1, 2, 4 and 5.

## How one lease flows through the code

Agent C claims task 3 at server time `t`, heartbeats once, then dies.

1. **Claim.** `prepare_claim` computes `expiry = t + lease_ms` and puts it in the `ClaimM`. `apply`
   bumps `lease_gen` (say to 1), sets `lease_expiry`, and pushes `(t + L, task 3, gen 1)` onto the
   heap. The claim is logged like any mutation.
2. **Event loop sleeps until the earliest expiry.** `epoll_timeout_ms()` asks
   `store_.next_expiry()` (the heap top, O(1)) and returns `t + L - now`, or `-1` if nothing is held.
3. **Heartbeat at `t + 20 s`.** The shim sends `heartbeat`. `TaskStore::heartbeat` runs
   `holder_error` (C still holds it), sets `lease_expiry = t + 20 s + L`, and pushes a *second* heap
   entry `(t + 20 s + L, 3, gen 1)`. Nothing is logged. The first entry is now stale but stays in the
   heap.
4. **The loop wakes at `t + L`** because of the timeout, with no client activity. After handling
   any requests in this iteration, `expire_leases()` calls `collect_expired(now)`: it pops the first
   entry, sees `lease_expiry` no longer matches it, and skips it. Nothing expires. The loop sleeps
   again, until `t + 20 s + L`.
5. **C is dead, so no more heartbeats.** At `t + 20 s + L` the second entry pops. Task 3 is still
   Claimed, gen 1, same expiry: it's current. `collect_expired` returns `ExpireM{3, gen 1, now}`.
6. **Expire like any mutation.** `expire_leases` encodes the record, applies it (task 3 goes back to
   Open with its notes kept), and appends it. The iteration's `fsync` covers it. No reply is waiting
   on it.
7. **A claims task 3.** The claim response includes C's notes and `attempts: 2`. `lease_gen` becomes
   2, so if anything from C's era is still in the heap, the generation check makes it stale.
8. **If C comes back** and sends `complete` or `note`, `holder_error` answers `NOT_HOLDER`, says the
   lease probably expired and who holds the task now, and tells it to pick another task.

After a restart, replay re-applies `ClaimM`, `ExpireM`, `ReleaseM` and so on, pushing heap entries
with their old expiries. `rearm_leases(now)` then clears the heap and pushes exactly one fresh entry
per Claimed task, with `now + L`.

## Design decisions and their alternatives

- **Heap with lazy deletion vs. a structure that supports updates.** A `std::set` ordered by expiry,
  or an indexed heap, could update an entry in place on each heartbeat. Lazy deletion keeps the heap
  a plain `std::priority_queue`: a heartbeat is one `push`, and stale entries are skipped when they
  surface. The price is extra entries, about lease / heartbeat interval + 1 per task (4 with the
  defaults), and occasional early wake-ups when the top is stale.
- **Three-part staleness check: still Claimed, same `lease_gen`, same `lease_expiry`.** Each catches
  a different case: completed or released tasks; a task that was released and claimed again
  (possibly in the same millisecond, with the same expiry, so only the generation tells them apart:
  `LeftoverEntryFromAnEarlierClaimIsStale`); and a lease renewed by a heartbeat.
- **Expire each task at most once per `collect_expired` call.** Two heartbeats in the same
  millisecond push two identical, equally valid entries. Without the `seen` set the task would
  produce two `ExpireM`s.
- **Expiries are logged as their own records (`ExpireM`), with the decision already made.** Replay
  never asks the heap or the clock whether a lease ran out; it applies what was logged. The
  alternative, recomputing expiry on replay from timestamps, would depend on the clock at replay time.
- **Heartbeats change memory without a logged mutation.** This is the one exception to "every state
  change goes through `apply`". It's safe because `lease_expiry` is exactly the field `rearm_leases`
  overwrites after replay. Logging every heartbeat would roughly triple log writes. The cost: after a
  restart, a dead agent's task stays held for up to one more full lease.
- **Expire after requests within an iteration, not before.** A heartbeat that arrives in the same
  iteration as its lease's expiry wins. The other order would take a task away from an agent that
  did heartbeat in time. The cost: a claim on a lease that has *just* run out can get `TASK_TAKEN`
  for one more iteration.
- **The loop wakes itself (`epoll_wait` timeout) vs. a separate timer thread or `timerfd`.** A timer
  thread would need locks around `TaskStore`, breaking the single-threaded design. A `timerfd` would
  work, but it's another fd and syscall to re-arm; the timeout argument does the same job.
- **One `holder_error` for heartbeat, note, complete and release.** All four had to make the same
  check and give the same explanation. An agent that lost its task is told whether it's open (claim
  it again) or held by someone else (stop and pick another), with `held_by` details.
- **Only the holder may add notes.** An agent whose lease expired can't leave a last note. The
  alternative (anyone may note) would interleave two agents' notes on one task. It's recorded in
  `known-gaps.md` as a cost.
- **A non-empty release reason becomes a note.** Otherwise the reason would be logged but invisible
  to the next claimer.
- **`--lease-ms` instead of a fake clock in the real server.** Tests need expiries in well under a
  second. A configurable lease is a startup flag. Faking time in a running server would need a
  test-only protocol op. Replay doesn't depend on the lease length, because each claim's expiry is
  logged.
- **Crash-test invariant 1 is "sound, not complete".** The checker knows a holder's expiry only from
  acknowledged claim and heartbeat replies. It reports a violation only when a later claim happened
  before an expiry it *knows* about and the holder never sent a release. Lost replies can hide a
  violation but never invent one.

## Bugs and edge cases hit along the way

- **A week 1 test asserted that `note` and `release` were refused.** It failed as soon as they
  worked, which was intended. It was narrowed to `lock`, the only op still unbuilt.
- **The first lease crash test barely tested handovers.** Only 3 of about 2,800 claims took over an
  expired lease. Workers claimed from the 8 most recent tasks, and abandoned tasks fell off that list
  within milliseconds. Workers now sometimes claim without an id (the oldest open task), which gives
  about 670 handovers per 20 kills.
- **A `__getattribute__` hack to reuse `WalTest` setup** without re-running its tests broke
  `unittest`'s test loading. Replaced by a plain shared base class, `DurableServerTest`.
- **Planted bugs, each caught** (in scratch copies, crash test, seed 1, 20 kills):
  - expiry ignoring heartbeat renewals: invariant 1 failed in round 7;
  - release wiping notes: invariant 5 failed in round 2;
  - restart not rebuilding the heap: invariant 4 failed in round 2.
  Also, with the `epoll_wait` timeout replaced by `-1`, exactly the idle-server end-to-end test
  failed. The other lease tests send traffic, which wakes the loop anyway.
- **"Note count equals acknowledged" is the wrong invariant.** A note can be durable while its reply
  is lost in the crash. The design doc now says: acknowledged ⊆ present ⊆ sent.

## Interview questions

1. Walk through what happens, from heap to log, between an agent's last heartbeat and another agent
   successfully claiming its task.
2. Why does a heartbeat push a new heap entry instead of updating the old one? What does that cost,
   and how many entries per task can pile up?
3. `collect_expired` checks three things before expiring a task. Give a concrete sequence of events
   that each check alone is needed for.
4. Two heartbeats in the same millisecond: what goes wrong without the `seen` set?
5. Heartbeats aren't logged. Why is that safe for replay, and what does it cost after a restart?
6. Why is the expiry decision logged as an `ExpireM`, instead of replay working out from
   timestamps which leases ran out?
7. The event loop expires leases after handling requests, not before. What changes for an agent if
   you swap the order?
8. How does the server wake up to expire a lease when no client sends anything? Why not a timer
   thread?
9. What does `rearm_leases` do, and why must it clear the heap first?
10. A slow agent whose lease expired calls `complete_task`. What does it get back, and why must the
    server refuse it?
11. Why can't the crash test check "no two holders at once" exactly? What rule does it use, and why
    can that rule miss a violation but never report a false one?
12. Why "acknowledged ⊆ present ⊆ sent" for notes instead of "count equals acknowledged"?
13. Making the lease length a flag: what could go wrong in production, and what stops replay from
    depending on it?
14. An NTP correction steps the server's wall clock back by 30 seconds. What happens to leases?
15. An agent hangs but its shim keeps heartbeating. What happens to its task, and how would you fix
    that?
