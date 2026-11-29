# Week 4 walkthrough: path locks

What got built: `PathTrie` (`server/src/path_trie.cpp`), locks taken on `claim` and `lock` and
released with the task on complete, release and expire (`server/src/task_store.cpp`),
`PATH_LOCKED` errors naming the holder, its time left and the alternatives, `..` and size limits
on paths in the protocol parser, end-to-end lock tests, and crash-test invariant 3 plus a
leaked-lock probe.

## How a lock request flows through the code

Agent C holds task 2 with `models/loader.py`. Agent B sends
`{"op":"claim","agent":"agent-b","task":1,"paths":["api/predict/","models/"]}`.

1. **Parse.** `parse_request` checks each path: non-empty, at most 4096 bytes and 64 segments, no
   `..` segment.
2. **Prepare.** `prepare_claim` checks task 1 is open, then calls `locks_.conflicts(1, paths)`, the
   const half of `try_lock`. For `models/`:
   - `split_path("models/")` gives `{"models"}`;
   - walk down from the root: the root has no holder; `models` exists and has no holder (ancestors
     and the node itself are free);
   - `models` has `locked_below = 1`, so DFS its subtree: `loader.py` is held by task 2, which isn't
     task 1, so that's a conflict `{requested "models/", held "models/loader.py", holder 2}`.
   `api/predict/` has no node at all, so it's free in O(depth).
3. **Error.** `path_locked_error` looks up task 2 (holder agent-c, lease expiry) and builds:
   "models/ overlaps models/loader.py, which is locked by agent-c (task 2); its lease has about 40
   more seconds unless renewed. Wait for it, work on paths that don't overlap, or take another task.
   Open tasks you could take instead: 3." `held_by` and the full `conflicts` list go alongside.
   Nothing was locked: the check never changes the trie.
4. **When C completes,** `apply(CompleteM)` calls `release_locks`: `unlock(2, {"models/loader.py"})`
   clears the holder, decrements `locked_below` on `models` and the root, and prunes `loader.py` and
   then `models`, since both are now empty.
5. **B retries and succeeds.** `apply(ClaimM)` calls `lock_or_throw` *first*. `try_lock` re-checks
   (no conflicts) and runs `lock_one` for each path: it creates nodes, sets the holder, and bumps
   `locked_below` on every ancestor. Only then are the task's other fields changed.
6. **`lock` mid-task** goes through the same path: `holder_error` (B must hold the task), then
   `conflicts`, then `LockM` and `lock_or_throw` in apply, appending the new paths to `t.paths`.

Replay runs the same `apply`, so the trie is rebuilt lock by lock from the log.

## Design decisions and their alternatives

- **A trie, not a flat set of path strings.** A set would need a prefix scan of every lock to answer
  "is anything below `src/` locked?". The trie answers ancestors in O(depth), and `locked_below`
  makes "nothing below" O(1).
- **`locked_below` counters, with a DFS only when something is below.** The DFS is needed anyway to
  name every holder in the error. Alternative: per-node sets of holders below, which is faster to
  query and slower and bigger to update.
- **Segment-based normalization.** Empty and `.` segments are dropped, so `src`, `src/`, `/src` and
  `./src/` are one node. Two spellings of one place must conflict.
- **`..` is rejected** instead of resolved. Resolving it means deciding what `a/../../b` means
  outside the repo. Rejecting keeps the trie a pure function of the string.
- **`/` locks the whole repo.** It falls out of the trie for free (the root node) and is useful.
  The crash test's leak probe uses it.
- **All or nothing.** `try_lock` checks every path before locking any. Locking one at a time would
  leave the first few locked when a later one conflicts.
- **`conflicts()` split out of `try_lock`.** `prepare` is const and must not change state, so it
  needs a check-only call. `apply` then calls `try_lock`, which re-checks.
- **`apply` throws on a lock conflict instead of trusting `prepare`.** A conflict there can only mean
  memory and log disagree. Silently overwriting a holder would let two tasks share a path, so it
  fails loudly. It locks first, so the throw leaves no partial change, and because the event loop
  applies before it appends, a throwing mutation never reaches the log.
- **Locks belong to the task, not the agent.** One `release_locks` call frees them all on complete,
  release or expire. A new claimer of the same task starts with no locks and declares its own paths.
- **No waiting or queueing.** A conflict is refused immediately, with enough detail to decide what
  to do. Waiting would need fairness and deadlock rules. Agents can retry or pick other work.
- **Size limits on paths.** The DFS recurses once per segment. Without a limit, a single 1 MiB
  request could hold a path deep enough to overflow the stack, and the crash would repeat on every
  replay.

## Bugs and edge cases hit along the way

- **A false violation from the new crash-test check, twice in 150-kill runs.** The first theory, a
  backwards step of the container's wall clock, was plausible (measured: one 0.08 ms backwards step
  in 40 s) but wrong. Decoding the kept log showed no timestamp ever went backwards. The real story:
  a claim without paths, then the other task's lease expiring, *then* a `lock` op for the freed path,
  sent 1 ms before the expiry and applied just after. The checker had tested the other hold against
  the *send* time. A violation needs the other task to hold the path for the whole window
  `[sent, acked]` in which the lock could have been applied. Fixed in the checker; the server was
  right.
- **Week 1's "unsupported ops" test** had nothing left to test once `lock` worked, so it was removed.
- **An empty agent name in an error.** The leak bug planted in a scratch copy produced "locked by
  (task 184)". That branch is only reachable through a bug, but it now says so in a sentence.
- **Locking your own path twice** must not bump `locked_below` twice. Otherwise one unlock would
  leave every ancestor looking busy forever (`RelockingOwnPathDoesNotDoubleCount`).
- **Pruning must stop at the first node still in use** (`PruningStopsAtNodesStillInUse`).
- **Planted bugs, each caught in round 2:** the conflict check ignoring descendants (invariant 3) and
  expiry not unlocking (the leak probe). The leak probe exists because invariant 3 only catches
  *unsafe* bugs. A leaked lock is safe but blocks everyone forever.

## Interview questions

1. Walk through `conflicts()` for `src/` when `src/parser/lexer.cpp` is locked by another task.
   Which nodes are visited, and what makes the common case O(depth)?
2. What does `locked_below` count exactly, and what goes wrong if re-locking your own path
   increments it again?
3. Why is `try_lock` all or nothing, and how is that implemented?
4. Why does the trie need a const `conflicts()` in addition to `try_lock`?
5. `apply(ClaimM)` re-checks locks and throws on a conflict. Why not trust `prepare`, and why lock
   *before* changing the task's other fields?
6. `src`, `/src/` and `./src` must conflict. How, and why is `..` rejected rather than resolved?
7. What does a lock on `/` mean, and how does the crash test use it?
8. Why do locks belong to the task and not the agent? What happens to them when a lease expires?
9. What's in a `PATH_LOCKED` error, and why is each part there for an LLM agent?
10. Why limit a path to 64 segments and 4096 bytes? Describe the attack without them, and why it's
    worse than a single crash.
11. The crash test reported a double-held path that wasn't real. How did you prove the server was
    right, and what was wrong with the check?
12. Why does invariant 3 need the server and the test to share a clock, and when would that break?
13. Why add a leak probe when invariant 3 already exists? What kind of bug does each catch?
14. Two agents each hold one path and want the other's. Can they deadlock? Why or why not, and what
    happens instead?
15. On macOS, `Src/` and `src/` are the same directory. What does Baton do with them, and how would
    you fix it?
