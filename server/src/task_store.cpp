#include "baton/task_store.h"

#include <algorithm>
#include <stdexcept>
#include <string>


namespace baton {

using nlohmann::json;

namespace {

// std::visit helper: build one callable out of several lambdas, one per variant alternative.
template <class... Ts>
struct overloaded : Ts... {
    using Ts::operator()...;
};

std::string task_str(TaskId id) { return "task " + std::to_string(id); }

}  // namespace

// ---------------------------------------------------------------------------------------------
// prepare: validate a request against current state and describe the change as a Mutation.
//
// prepare() is const, so it cannot change state. That is the point: the caller may still decide
// not to go through with the change (for example if the WAL write fails), and in that case nothing
// should have happened. Every decision that depends on current state is made here, so that apply()
// can be a dumb, deterministic "do exactly what the Mutation says" step that replay can trust.
// ---------------------------------------------------------------------------------------------

PrepareResult TaskStore::prepare(const Request& req, TimeMs now) const {
    switch (req.op) {
        case Op::Create:
            return prepare_create(req, now);
        case Op::Claim:
            return prepare_claim(req, now);
        case Op::Complete:
            return prepare_complete(req, now);
        case Op::Note:
            return prepare_note(req, now);
        case Op::Release:
            return prepare_release(req, now);
        case Op::Lock:
            return prepare_lock(req, now);
        case Op::List:
        case Op::Heartbeat:
            // Not mutations: the event loop answers these directly. Reaching here is a server bug.
            break;
    }
    return StoreError{ErrorCode::Internal,
                      "The server routed a read-only request to prepare(). This is a server bug; "
                      "please report it."};
}

PrepareResult TaskStore::prepare_create(const Request& req, TimeMs now) const {
    // The id is decided HERE, not in apply(), and written into the Mutation. On replay, apply()
    // just uses the logged id, so ids come out identical no matter how many times we replay.
    return CreateM{next_id_, req.title, req.description, now};
}

PrepareResult TaskStore::prepare_claim(const Request& req, TimeMs now) const {
    TaskId id = 0;
    if (req.task) {
        id = *req.task;
        const Task* t = find(id);
        if (!t) {
            return StoreError{ErrorCode::NotFound,
                              task_str(id) + " does not exist. Call list_tasks to see valid ids." +
                                  open_suggestions()};
        }
        if (t->state == TaskState::Claimed) {
            if (t->holder == req.agent) {
                return StoreError{ErrorCode::TaskTaken,
                                  "You already hold " + task_str(id) + ". Keep working on it."};
            }
            return StoreError{ErrorCode::TaskTaken,
                              task_str(id) + " is already claimed by " + t->holder + "." +
                                  open_suggestions(),
                              json{{"held_by", {{"agent", t->holder}, {"task", id}}}}};
        }
        if (t->state == TaskState::Done) {
            return StoreError{ErrorCode::TaskTaken,
                              task_str(id) + " is already done." + open_suggestions()};
        }
    } else {
        // No task given: take the oldest open one. open_ is a std::set, so begin() is the
        // smallest id, which is also the oldest because ids only ever increase.
        if (open_.empty()) {
            return StoreError{ErrorCode::NoOpenTasks,
                              "There are no open tasks right now. Create one, or try again later."};
        }
        id = *open_.begin();
    }

    // The paths the agent says it will edit must be free (or already this task's, which they
    // can't be: the task is open, and open tasks hold no locks).
    if (auto c = locks_.conflicts(id, req.paths); !c.empty()) return path_locked_error(c, now);

    // The lease expiry is computed here from `now` and stored in the Mutation, so replay
    // reproduces it exactly instead of reading a clock.
    return ClaimM{id, req.agent, req.paths, now + lease_ms_, now};
}

// Every write to a claimed task (heartbeat, note, complete, release) must come from its current
// holder. This is what stops an agent whose lease expired, and whose task someone else has since
// claimed, from renewing, annotating, finishing or giving away the other agent's work.
// Returns nullopt if `agent` holds `id`, otherwise the error to send back.
std::optional<StoreError> TaskStore::holder_error(TaskId id, const AgentId& agent) const {
    const Task* t = find(id);
    if (!t) {
        return StoreError{ErrorCode::NotFound,
                          task_str(id) + " does not exist. Call list_tasks to see valid ids."};
    }
    if (t->state == TaskState::Claimed && t->holder == agent) return std::nullopt;

    std::string why;
    if (t->state == TaskState::Done) {
        why = " It is already done.";
    } else if (t->state == TaskState::Open) {
        // The usual way to get here: your lease ran out (no heartbeat for one lease period) and
        // the task went back to the pool. Your notes are still on it.
        why = " It is open, probably because your lease expired. Claim it again to keep working.";
    } else {
        why = " It is held by " + t->holder +
              ", probably because your lease expired and they claimed it. Stop working on it and "
              "pick another task.";
    }
    return StoreError{ErrorCode::NotHolder, "You do not hold " + task_str(id) + "." + why,
                      t->state == TaskState::Claimed
                          ? json{{"held_by", {{"agent", t->holder}, {"task", id}}}}
                          : json::object()};
}

PrepareResult TaskStore::prepare_complete(const Request& req, TimeMs now) const {
    TaskId id = *req.task;  // parse_request guarantees complete has a task
    if (auto err = holder_error(id, req.agent)) return *err;
    return CompleteM{id, req.agent, req.text, now};
}

// Lock more paths for a task you hold, e.g. when the work turns out to touch another file.
PrepareResult TaskStore::prepare_lock(const Request& req, TimeMs now) const {
    if (auto err = holder_error(*req.task, req.agent)) return *err;
    if (auto c = locks_.conflicts(*req.task, req.paths); !c.empty()) {
        return path_locked_error(c, now);
    }
    return LockM{*req.task, req.paths};
}

// PATH_LOCKED, worded for an agent: which path, held by whom (agent and task), for about how
// much longer, and what else it could do. The first conflict is described in full and goes in
// `held_by`; every conflict is listed in `conflicts`.
StoreError TaskStore::path_locked_error(const std::vector<LockConflict>& conflicts,
                                        TimeMs now) const {
    json list = json::array();
    std::string msg;
    json held_by;
    for (const LockConflict& c : conflicts) {
        const Task* holder = find(c.holder);
        // Only claimed tasks hold locks (complete, release and expire all unlock), so holder is
        // always a claimed task. Guard anyway rather than crash on a bug.
        std::string agent = holder ? holder->holder : "";
        TimeMs left = holder && holder->lease_expiry > now ? holder->lease_expiry - now : 0;
        json entry = {{"requested", c.requested}, {"held", c.held}, {"task", c.holder},
                      {"agent", agent}, {"expires_in_ms", left}};
        if (msg.empty()) {
            msg = (c.requested == c.held || split_path(c.requested) == split_path(c.held))
                      ? c.held + " is locked by "
                      : c.requested + " overlaps " + c.held + ", which is locked by ";
            if (holder && holder->state == TaskState::Claimed) {
                msg += agent + " (" + task_str(c.holder) + "); its lease has about " +
                       std::to_string((left + 999) / 1000) +
                       " more seconds unless renewed. Wait for it, work on paths that don't "
                       "overlap, or take another task.";
            } else {
                // A lock whose task isn't held any more should be impossible: complete, release
                // and expire all unlock. Say so instead of naming an empty agent.
                msg += task_str(c.holder) +
                       ", which is no longer held. This is a server bug; please report it. Work "
                       "on paths that don't overlap in the meantime.";
            }
            held_by = {{"agent", agent}, {"task", c.holder}, {"path", c.held},
                       {"expires_in_ms", left}};
        }
        list.push_back(std::move(entry));
    }
    if (conflicts.size() > 1) {
        msg += " (" + std::to_string(conflicts.size() - 1) + " more conflicting path" +
               (conflicts.size() > 2 ? "s" : "") + " listed in 'conflicts'.)";
    }
    return StoreError{ErrorCode::PathLocked, msg + open_suggestions(),
                      json{{"held_by", held_by}, {"conflicts", list}}};
}

PrepareResult TaskStore::prepare_note(const Request& req, TimeMs now) const {
    // Only the holder may add notes. An agent whose lease expired may still have useful progress
    // to report, but letting it write onto a task someone else now holds would interleave two
    // agents' stories. It is told it lost the task, and can claim it again if it's open.
    if (auto err = holder_error(*req.task, req.agent)) return *err;
    return NoteM{*req.task, req.agent, req.text, now};
}

PrepareResult TaskStore::prepare_release(const Request& req, TimeMs now) const {
    if (auto err = holder_error(*req.task, req.agent)) return *err;
    return ReleaseM{*req.task, req.agent, req.text, now};
}

// " Open tasks you could take instead: 4, 6." (at most 5 ids), or "" if there are none.
std::string TaskStore::open_suggestions() const {
    if (open_.empty()) return "";
    std::string s = " Open tasks you could take instead: ";
    int n = 0;
    for (TaskId id : open_) {
        if (n == 5) break;
        if (n++ > 0) s += ", ";
        s += std::to_string(id);
    }
    return s + ".";
}

// ---------------------------------------------------------------------------------------------
// apply: carry out a Mutation. Used by both the live server and WAL replay.
//
// Rules that keep replay trustworthy:
//   - No clock reads and no randomness: every value comes from the Mutation itself.
//   - No validation that could fail differently on replay: prepare() already checked everything.
//   - Keep every index (tasks_, open_, and later the lock trie and lease heap) in sync in one place.
// ---------------------------------------------------------------------------------------------

json TaskStore::apply(const Mutation& m) {
    return std::visit(
        overloaded{
            [this](const CreateM& c) -> json {
                Task t;
                t.id = c.id;
                t.title = c.title;
                t.description = c.description;
                tasks_[c.id] = std::move(t);
                open_.insert(c.id);
                // max() rather than ++: the next id must be past every id we have seen, and this
                // stays correct even if records were ever applied out of id order.
                next_id_ = std::max(next_id_, c.id + 1);
                return json{{"task", task_to_json(tasks_.at(c.id), c.ts)}};
            },
            [this](const ClaimM& c) -> json {
                // Lock first, before touching anything else, so a failure leaves no partial
                // change. prepare() already checked these paths; a conflict here means memory and
                // log disagree (a bug), so stop rather than let two tasks share a path. The live
                // server never logs a record whose apply() threw (apply comes before append).
                lock_or_throw(c.task, c.paths);
                Task& t = tasks_.at(c.task);
                t.state = TaskState::Claimed;
                t.holder = c.agent;
                t.lease_expiry = c.expiry;
                // A new generation per claim. Week 3's lease heap uses it to recognize entries
                // left over from an earlier claim of the same task as stale.
                t.lease_gen += 1;
                t.attempts += 1;
                t.paths = c.paths;
                open_.erase(c.task);
                // The expiry comes from the Mutation (decided in prepare), not from a clock, so
                // replay pushes exactly the same entry. rearm_leases replaces these after replay.
                leases_.push(c.expiry, c.task, t.lease_gen);
                // c.ts stands in for "now" so the response is the same on every replay.
                return json{{"task", task_to_json(t, c.ts)}, {"lease_expiry", c.expiry}};
            },
            [this](const CompleteM& c) -> json {
                Task& t = tasks_.at(c.task);
                t.state = TaskState::Done;
                t.holder.clear();
                t.lease_expiry = 0;
                t.summary = c.summary;
                release_locks(t);
                // Not re-added to open_: done is final.
                return json{{"task", task_to_json(t, c.ts)}};
            },
            [this](const LockM& l) -> json {
                lock_or_throw(l.task, l.paths);
                Task& t = tasks_.at(l.task);
                for (const std::string& p : l.paths) {
                    if (std::find(t.paths.begin(), t.paths.end(), p) == t.paths.end()) {
                        t.paths.push_back(p);
                    }
                }
                // No timestamp in LockM, so no lease_expires_in_ms here; the agent already
                // knows its lease from the claim and heartbeats.
                return json{{"task_id", l.task}, {"paths", t.paths}};
            },
            [this](const NoteM& n) -> json {
                // Notes are append-only and belong to the task, not the attempt: they survive
                // expiry, release and re-claim, so whoever claims next reads the whole history.
                Task& t = tasks_.at(n.task);
                t.notes.push_back(Note{n.agent, n.ts, n.text});
                return json{{"task", task_to_json(t, n.ts)}};
            },
            [this](const ReleaseM& r) -> json {
                Task& t = tasks_.at(r.task);
                // Keep a non-empty reason as one more note, so the next claimer learns why the
                // last agent stopped. Otherwise it would be in the log but nowhere in the state.
                if (!r.reason.empty()) t.notes.push_back(Note{r.agent, r.ts, "Released: " + r.reason});
                t.state = TaskState::Open;
                t.holder.clear();
                t.lease_expiry = 0;
                release_locks(t);
                open_.insert(r.task);
                // Its heap entry stays, and is skipped as stale when it comes due: the task is no
                // longer Claimed, and if it is claimed again first, lease_gen will have moved on.
                return json{{"task", task_to_json(t, r.ts)}};
            },
            [this](const ExpireM& e) -> json {
                // collect_expired already checked this lease is current (right generation, not
                // renewed, still claimed), and logged that decision as this record. Replay just
                // repeats it: no clock, no heap lookup.
                Task& t = tasks_.at(e.task);
                t.state = TaskState::Open;
                t.holder.clear();
                t.lease_expiry = 0;
                release_locks(t);  // a dead agent's locks go back with its task
                // Notes stay: the next claimer gets them. That's the point of notes.
                open_.insert(e.task);
                return json{{"task", task_to_json(t, e.ts)}};
            },
        },
        m);
}

void TaskStore::lock_or_throw(TaskId task, const std::vector<std::string>& paths) {
    if (!locks_.try_lock(task, paths).empty()) {
        throw std::logic_error("lock conflict in apply() for " + task_str(task) +
                               ": prepare() should have refused this. The log and memory disagree.");
    }
}

// Locks belong to the task, so they are all released together when the task stops being held.
void TaskStore::release_locks(Task& t) {
    locks_.unlock(t.id, t.paths);
    t.paths.clear();
}

std::variant<TimeMs, StoreError> TaskStore::heartbeat(const AgentId& agent, TaskId task, TimeMs now) {
    if (auto err = holder_error(task, agent)) return *err;

    // Heartbeats are not logged (see docs/design.md, "Heartbeats are not logged"): the shim sends
    // one every 20 s per task, and logging them would roughly triple log writes for state that
    // rearm_leases rebuilds anyway after a restart. So this changes memory directly, outside
    // apply(). That is the one exception to "every state change is a logged Mutation", and it's
    // safe because lease_expiry is exactly the field that replay throws away and re-arms.
    Task& t = tasks_.at(task);
    t.lease_expiry = now + lease_ms_;
    // Push a new heap entry rather than updating the old one; the old one is now stale because
    // its expiry no longer matches t.lease_expiry (lazy deletion, see lease_heap.cpp).
    leases_.push(t.lease_expiry, task, t.lease_gen);
    return t.lease_expiry;
}

json TaskStore::list(std::optional<TaskState> filter, TimeMs now) const {
    json tasks = json::array();
    std::vector<TaskId> ids;
    ids.reserve(tasks_.size());
    for (const auto& [id, _] : tasks_) ids.push_back(id);
    std::sort(ids.begin(), ids.end());
    for (TaskId id : ids) {
        const Task& t = tasks_.at(id);
        if (!filter || t.state == *filter) tasks.push_back(task_to_json(t, now));
    }
    return json{{"tasks", tasks}};
}

std::vector<ExpireM> TaskStore::collect_expired(TimeMs now) {
    std::vector<ExpireM> out;
    std::set<TaskId> seen;
    for (const LeaseEntry& e : leases_.pop_due(now)) {
        const Task* t = find(e.task);
        // An entry is current only if all three still hold. Otherwise it is stale and skipped:
        //   - still Claimed:      completed or released tasks have nothing to expire;
        //   - same generation:    the task was expired or released and claimed again since this
        //                         entry was pushed (a new claim bumps lease_gen);
        //   - same expiry:        a heartbeat has since renewed the lease (and pushed a newer
        //                         entry, still in the heap).
        if (!t || t->state != TaskState::Claimed || t->lease_gen != e.gen ||
            t->lease_expiry != e.expiry) {
            continue;
        }
        // Two heartbeats in the same millisecond push two identical entries, and both pass the
        // checks above. Expire each task at most once per call.
        if (!seen.insert(e.task).second) continue;
        out.push_back(ExpireM{e.task, e.gen, now});
    }
    return out;
}

void TaskStore::rearm_leases(TimeMs now) {
    // Heartbeats are not logged, so the lease expiry a task replays with is whatever its claim
    // recorded, possibly long past. Give every held task a fresh full lease from restart time: a
    // live agent keeps it with its next heartbeat, a dead one loses it one lease later.
    //
    // The heap entries pushed during replay carry the old expiries (and include entries for tasks
    // since completed), so throw them all away and push exactly one entry per held task.
    leases_.clear();
    for (auto& [id, t] : tasks_) {
        if (t.state != TaskState::Claimed) continue;
        t.lease_expiry = now + lease_ms_;
        leases_.push(t.lease_expiry, id, t.lease_gen);
    }
}

const Task* TaskStore::find(TaskId id) const {
    auto it = tasks_.find(id);
    return it == tasks_.end() ? nullptr : &it->second;
}

}  // namespace baton
