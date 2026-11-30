#pragma once

// All in-memory state and the rules for changing it. No I/O and no clock reads: time is passed in,
// which keeps this class deterministic and easy to test.
//
// Write path used by the server for every mutating request:
//   1. prepare(req, now)  -> validate against current state, build a Mutation (or an error)
//   2. apply(mutation)    -> change state, return the response body (held, not sent yet)
//   3. wal.append(to_record(mutation)); once per loop iteration: wal.sync(), then send replies
// Replay on startup calls apply() on every logged Mutation, in order, through the same code.

#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

#include "baton/lease_heap.h"
#include "baton/mutation.h"
#include "baton/path_trie.h"
#include "baton/protocol.h"
#include "baton/types.h"

namespace baton {

struct StoreError {
    ErrorCode code = ErrorCode::Internal;
    std::string message;  // a sentence an LLM agent can act on
    nlohmann::json extra = nlohmann::json::object();  // e.g. {"held_by": {...}}
};

using PrepareResult = std::variant<Mutation, StoreError>;

class TaskStore {
   public:
    // `lease_ms` is how long a claim (or a heartbeat) keeps a task. It only affects new claims,
    // heartbeats and rearm_leases: a claim's expiry is computed once in prepare() and logged, so
    // replay gives the same state whatever lease length the server is restarted with.
    explicit TaskStore(TimeMs lease_ms = kDefaultLeaseMs) : lease_ms_(lease_ms) {}
    TimeMs lease_ms() const { return lease_ms_; }

    // Validate a mutating request (create, claim, lock, note, complete, release) and build the
    // Mutation that would carry it out. Must NOT change any state.
    // Examples of errors: claiming a non-open task -> TaskTaken; acting on a task you do not hold
    // -> NotHolder; lock conflict -> PathLocked with held_by details and open task suggestions.
    PrepareResult prepare(const Request& req, TimeMs now) const;

    // Apply a Mutation. Must be deterministic: replay depends on it producing the same state.
    // Returns the response body for the client (e.g. the claimed task including all prior notes).
    // Throws std::logic_error if a Claim or Lock conflicts with existing locks: prepare() checks
    // that, so it can only mean memory and log disagree.
    nlohmann::json apply(const Mutation& m);

    // Renew the lease on a task the agent holds (and so its locks): lease_expiry = now +
    // lease_ms(), and a new heap entry. Not logged. NotHolder / NotFound otherwise.
    std::variant<TimeMs, StoreError> heartbeat(const AgentId& agent, TaskId task, TimeMs now);

    // Read-only view for the `list` op.
    nlohmann::json list(std::optional<TaskState> filter, TimeMs now) const;

    // Pop due heap entries and return an ExpireM for each one that is still current (not stale).
    // The popped entries are gone, so the caller MUST apply and log every ExpireM returned (the
    // event loop does both in the same iteration, before its fsync).
    std::vector<ExpireM> collect_expired(TimeMs now);

    // After replay: give every Claimed task a fresh lease of now + lease_ms() and rebuild the heap.
    void rearm_leases(TimeMs now);

    std::optional<TimeMs> next_expiry() const { return leases_.next_expiry(); }
    const Task* find(TaskId id) const;
    size_t size() const { return tasks_.size(); }

   private:
    PrepareResult prepare_create(const Request& req, TimeMs now) const;
    PrepareResult prepare_claim(const Request& req, TimeMs now) const;
    PrepareResult prepare_complete(const Request& req, TimeMs now) const;
    PrepareResult prepare_note(const Request& req, TimeMs now) const;
    PrepareResult prepare_lock(const Request& req, TimeMs now) const;
    StoreError path_locked_error(const std::vector<LockConflict>& conflicts, TimeMs now) const;
    void lock_or_throw(TaskId task, const std::vector<std::string>& paths);
    void release_locks(Task& t);
    PrepareResult prepare_release(const Request& req, TimeMs now) const;
    std::optional<StoreError> holder_error(TaskId id, const AgentId& agent) const;
    std::string open_suggestions() const;

    TimeMs lease_ms_;
    std::unordered_map<TaskId, Task> tasks_;
    std::set<TaskId> open_;  // ordered: oldest open task first
    PathTrie locks_;
    LeaseHeap leases_;
    TaskId next_id_ = 1;
};

}  // namespace baton
