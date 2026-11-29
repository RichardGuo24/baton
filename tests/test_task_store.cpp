// Tests for TaskStore.
// These run prepare() + apply() directly, the same way the server does (minus the WAL).

#include <gtest/gtest.h>

#include "baton/mutation.h"
#include "baton/task_store.h"

using namespace baton;
using nlohmann::json;

namespace {

Request req(Op op, std::string agent = "", std::optional<TaskId> task = std::nullopt,
            std::vector<std::string> paths = {}, std::string text = "") {
    Request r;
    r.op = op;
    r.agent = std::move(agent);
    r.task = task;
    r.paths = std::move(paths);
    r.text = std::move(text);
    if (op == Op::Create) r.title = r.text.empty() ? "task" : r.text;
    return r;
}

// prepare + apply; fails the test if prepare returns an error.
json run(TaskStore& s, const Request& r, TimeMs now) {
    PrepareResult p = s.prepare(r, now);
    if (auto* err = std::get_if<StoreError>(&p)) {
        ADD_FAILURE() << "unexpected error: " << err->message;
        return {};
    }
    return s.apply(std::get<Mutation>(p));
}

ErrorCode error_of(TaskStore& s, const Request& r, TimeMs now) {
    PrepareResult p = s.prepare(r, now);
    auto* err = std::get_if<StoreError>(&p);
    EXPECT_NE(err, nullptr) << "expected an error";
    return err ? err->code : ErrorCode::Internal;
}

constexpr TimeMs T0 = 1'000'000;

}  // namespace

TEST(TaskStore, CreateThenClaimOldestOpen) {
    TaskStore s;
    run(s, req(Op::Create), T0);
    run(s, req(Op::Create), T0);
    json claimed = run(s, req(Op::Claim, "a"), T0);
    EXPECT_EQ(s.find(1)->state, TaskState::Claimed);
    EXPECT_EQ(s.find(1)->holder, "a");
    EXPECT_EQ(s.find(2)->state, TaskState::Open);
    (void)claimed;
}

TEST(TaskStore, SecondClaimIsRefused) {
    TaskStore s;
    run(s, req(Op::Create), T0);
    run(s, req(Op::Claim, "a", 1), T0);
    EXPECT_EQ(error_of(s, req(Op::Claim, "b", 1), T0), ErrorCode::TaskTaken);
}

TEST(TaskStore, PrepareDoesNotChangeState) {
    TaskStore s;
    run(s, req(Op::Create), T0);
    (void)s.prepare(req(Op::Claim, "a", 1), T0);
    EXPECT_EQ(s.find(1)->state, TaskState::Open);
}

TEST(TaskStore, ClaimLocksPathsAndConflictsAreReported) {
    TaskStore s;
    run(s, req(Op::Create), T0);
    run(s, req(Op::Create), T0);
    run(s, req(Op::Claim, "a", 1, {"models/loader.py"}), T0);
    EXPECT_EQ(error_of(s, req(Op::Claim, "b", 2, {"models/"}), T0), ErrorCode::PathLocked);
}

TEST(TaskStore, OnlyHolderCanComplete) {
    TaskStore s;
    run(s, req(Op::Create), T0);
    run(s, req(Op::Claim, "a", 1), T0);
    EXPECT_EQ(error_of(s, req(Op::Complete, "b", 1), T0), ErrorCode::NotHolder);
    run(s, req(Op::Complete, "a", 1), T0);
    EXPECT_EQ(s.find(1)->state, TaskState::Done);
}

TEST(TaskStore, CompleteReleasesLocks) {
    TaskStore s;
    run(s, req(Op::Create), T0);
    run(s, req(Op::Create), T0);
    run(s, req(Op::Claim, "a", 1, {"src/"}), T0);
    run(s, req(Op::Complete, "a", 1), T0);
    run(s, req(Op::Claim, "b", 2, {"src/parser/"}), T0);  // would fail if src/ were still held
}

TEST(TaskStore, LeaseExpiresWithoutHeartbeat) {
    TaskStore s;
    run(s, req(Op::Create), T0);
    run(s, req(Op::Claim, "a", 1, {"api/"}), T0);
    EXPECT_TRUE(s.collect_expired(T0 + kDefaultLeaseMs - 1).empty());
    auto expired = s.collect_expired(T0 + kDefaultLeaseMs);
    ASSERT_EQ(expired.size(), 1u);
    s.apply(Mutation{expired[0]});
    EXPECT_EQ(s.find(1)->state, TaskState::Open);
    EXPECT_TRUE(s.find(1)->paths.empty());
}

TEST(TaskStore, HeartbeatExtendsLeaseAndOldEntryIsStale) {
    TaskStore s;
    run(s, req(Op::Create), T0);
    run(s, req(Op::Claim, "a", 1), T0);
    auto hb = s.heartbeat("a", 1, T0 + 30'000);
    ASSERT_TRUE(std::holds_alternative<TimeMs>(hb));
    EXPECT_TRUE(s.collect_expired(T0 + kDefaultLeaseMs).empty());  // original entry is stale now
    EXPECT_EQ(s.collect_expired(T0 + 30'000 + kDefaultLeaseMs).size(), 1u);
}

TEST(TaskStore, NextClaimerSeesNotes) {
    TaskStore s;
    run(s, req(Op::Create), T0);
    run(s, req(Op::Claim, "c", 1), T0);
    run(s, req(Op::Note, "c", 1, {}, "loader refactored; tests failing on empty payload"), T0);
    for (const auto& e : s.collect_expired(T0 + kDefaultLeaseMs)) s.apply(Mutation{e});
    json claimed = run(s, req(Op::Claim, "a", 1), T0 + kDefaultLeaseMs);
    EXPECT_EQ(s.find(1)->notes.size(), 1u);
    EXPECT_EQ(s.find(1)->attempts, 2u);
    (void)claimed;
}

TEST(TaskStore, ReplayingMutationsRebuildsSameState) {
    TaskStore live;
    std::vector<Mutation> log;
    auto step = [&](const Request& r, TimeMs now) {
        PrepareResult p = live.prepare(r, now);
        ASSERT_TRUE(std::holds_alternative<Mutation>(p));
        log.push_back(std::get<Mutation>(p));
        live.apply(log.back());
    };
    step(req(Op::Create), T0);
    step(req(Op::Create), T0);
    step(req(Op::Claim, "a", 1, {"src/"}), T0);
    step(req(Op::Note, "a", 1, {}, "progress"), T0);
    step(req(Op::Complete, "a", 1), T0);

    TaskStore replayed;
    for (const auto& m : log) replayed.apply(m);
    EXPECT_EQ(replayed.list(std::nullopt, T0), live.list(std::nullopt, T0));
}

// ---- Week 1: create, claim, complete (no leases, notes or locks yet) ----

TEST(TaskStore, CreateAssignsSequentialIdsAndReturnsTheTask) {
    TaskStore s;
    json a = run(s, req(Op::Create, "", std::nullopt, {}, "first"), T0);
    json b = run(s, req(Op::Create, "", std::nullopt, {}, "second"), T0);
    EXPECT_EQ(a["task"]["id"], 1);
    EXPECT_EQ(b["task"]["id"], 2);
    EXPECT_EQ(b["task"]["title"], "second");
    EXPECT_EQ(b["task"]["state"], "open");
    EXPECT_EQ(s.size(), 2u);
}

TEST(TaskStore, PrepareCreateDoesNotConsumeAnId) {
    // Ids are assigned in prepare() but only "used up" by apply(). Two prepares in a row without
    // an apply must propose the same id; this is why the event loop applies before the next prepare.
    TaskStore s;
    auto p1 = s.prepare(req(Op::Create), T0);
    auto p2 = s.prepare(req(Op::Create), T0);
    EXPECT_EQ(std::get<CreateM>(std::get<Mutation>(p1)).id, 1u);
    EXPECT_EQ(std::get<CreateM>(std::get<Mutation>(p2)).id, 1u);
}

TEST(TaskStore, ClaimResponseHasTaskAndLease) {
    TaskStore s;
    run(s, req(Op::Create), T0);
    json r = run(s, req(Op::Claim, "a", 1, {"src/"}), T0);
    EXPECT_EQ(r["task"]["id"], 1);
    EXPECT_EQ(r["task"]["state"], "claimed");
    EXPECT_EQ(r["task"]["holder"], "a");
    EXPECT_EQ(r["task"]["lease_expires_in_ms"], kDefaultLeaseMs);
    EXPECT_EQ(r["lease_expiry"], T0 + kDefaultLeaseMs);
    EXPECT_EQ(s.find(1)->attempts, 1u);
    EXPECT_EQ(s.find(1)->lease_gen, 1u);
}

TEST(TaskStore, ClaimWithoutIdSkipsClaimedAndDoneTasks) {
    TaskStore s;
    for (int i = 0; i < 3; ++i) run(s, req(Op::Create), T0);
    run(s, req(Op::Claim, "a", 1), T0);
    run(s, req(Op::Complete, "a", 1), T0);
    run(s, req(Op::Claim, "b", 2), T0);
    run(s, req(Op::Claim, "c"), T0);  // oldest open is now 3
    EXPECT_EQ(s.find(3)->holder, "c");
}

TEST(TaskStore, ClaimErrors) {
    TaskStore s;
    EXPECT_EQ(error_of(s, req(Op::Claim, "a"), T0), ErrorCode::NoOpenTasks);
    EXPECT_EQ(error_of(s, req(Op::Claim, "a", 42), T0), ErrorCode::NotFound);
    run(s, req(Op::Create), T0);
    run(s, req(Op::Claim, "a", 1), T0);
    EXPECT_EQ(error_of(s, req(Op::Claim, "a", 1), T0), ErrorCode::TaskTaken);  // already yours
    EXPECT_EQ(error_of(s, req(Op::Claim, "b"), T0), ErrorCode::NoOpenTasks);
    run(s, req(Op::Complete, "a", 1), T0);
    EXPECT_EQ(error_of(s, req(Op::Claim, "b", 1), T0), ErrorCode::TaskTaken);  // done
}

TEST(TaskStore, TakenErrorSuggestsOpenTasks) {
    TaskStore s;
    for (int i = 0; i < 3; ++i) run(s, req(Op::Create), T0);
    run(s, req(Op::Claim, "a", 1), T0);
    auto err = std::get<StoreError>(s.prepare(req(Op::Claim, "b", 1), T0));
    EXPECT_EQ(err.code, ErrorCode::TaskTaken);
    EXPECT_NE(err.message.find("claimed by a"), std::string::npos) << err.message;
    EXPECT_NE(err.message.find("2, 3"), std::string::npos) << err.message;
    EXPECT_EQ(err.extra["held_by"]["agent"], "a");
}

TEST(TaskStore, CompleteErrors) {
    TaskStore s;
    EXPECT_EQ(error_of(s, req(Op::Complete, "a", 1), T0), ErrorCode::NotFound);
    run(s, req(Op::Create), T0);
    EXPECT_EQ(error_of(s, req(Op::Complete, "a", 1), T0), ErrorCode::NotHolder);  // still open
    run(s, req(Op::Claim, "a", 1), T0);
    run(s, req(Op::Complete, "a", 1, {}, "shipped"), T0);
    EXPECT_EQ(s.find(1)->summary, "shipped");
    EXPECT_EQ(s.find(1)->holder, "");
    EXPECT_EQ(error_of(s, req(Op::Complete, "a", 1), T0), ErrorCode::NotHolder);  // already done
}

TEST(TaskStore, ReplayingCreateClaimCompleteRebuildsSameState) {
    // Week-1 version of ReplayingMutationsRebuildsSameState (which also needs notes and locks).
    TaskStore live;
    std::vector<Mutation> log;
    auto step = [&](const Request& r, TimeMs now) {
        PrepareResult p = live.prepare(r, now);
        ASSERT_TRUE(std::holds_alternative<Mutation>(p));
        log.push_back(std::get<Mutation>(p));
        live.apply(log.back());
    };
    step(req(Op::Create), T0);
    step(req(Op::Create), T0 + 1);
    step(req(Op::Create), T0 + 2);
    step(req(Op::Claim, "a", 1, {"src/"}), T0 + 3);
    step(req(Op::Complete, "a", 1, {}, "done"), T0 + 4);
    step(req(Op::Claim, "b"), T0 + 5);

    // Replay through the WAL encoding too, the way the server will from week 2.
    TaskStore replayed;
    for (const auto& m : log) replayed.apply(from_record(to_record(m)));
    EXPECT_EQ(replayed.list(std::nullopt, T0 + 10), live.list(std::nullopt, T0 + 10));
    // And the next id continues where the live store left off.
    auto next = replayed.prepare(req(Op::Create), T0);
    EXPECT_EQ(std::get<CreateM>(std::get<Mutation>(next)).id, 4u);
}

TEST(TaskStore, LeaseLengthIsConfigurable) {
    TaskStore s(500);
    EXPECT_EQ(s.lease_ms(), 500u);
    run(s, req(Op::Create), T0);
    json r = run(s, req(Op::Claim, "a", 1), T0);
    EXPECT_EQ(r["lease_expiry"], T0 + 500);
}

// ---- Week 3: leases ----

constexpr TimeMs L = kDefaultLeaseMs;

TEST(TaskStore, ExpiredTaskCanBeClaimedAgain) {
    TaskStore s;
    run(s, req(Op::Create), T0);
    run(s, req(Op::Claim, "a", 1), T0);
    for (const auto& e : s.collect_expired(T0 + L)) s.apply(Mutation{e});
    run(s, req(Op::Claim, "b", 1), T0 + L);
    EXPECT_EQ(s.find(1)->holder, "b");
    EXPECT_EQ(s.find(1)->attempts, 2u);
    EXPECT_EQ(s.find(1)->lease_gen, 2u);
}

TEST(TaskStore, HeartbeatFromNonHolderIsRefused) {
    TaskStore s;
    run(s, req(Op::Create), T0);
    run(s, req(Op::Claim, "a", 1), T0);
    auto hb = s.heartbeat("b", 1, T0 + 1);
    ASSERT_TRUE(std::holds_alternative<StoreError>(hb));
    EXPECT_EQ(std::get<StoreError>(hb).code, ErrorCode::NotHolder);
    auto missing = s.heartbeat("a", 99, T0 + 1);
    ASSERT_TRUE(std::holds_alternative<StoreError>(missing));
    EXPECT_EQ(std::get<StoreError>(missing).code, ErrorCode::NotFound);
    EXPECT_EQ(s.find(1)->lease_expiry, T0 + L);  // unchanged
}

// The agent that lost its lease must hear that it lost it, not just "no".
TEST(TaskStore, HeartbeatAfterExpiryTellsTheAgentWhatHappened) {
    TaskStore s;
    run(s, req(Op::Create), T0);
    run(s, req(Op::Claim, "a", 1), T0);
    for (const auto& e : s.collect_expired(T0 + L)) s.apply(Mutation{e});
    run(s, req(Op::Claim, "b", 1), T0 + L);
    auto hb = s.heartbeat("a", 1, T0 + L + 1);
    ASSERT_TRUE(std::holds_alternative<StoreError>(hb));
    const StoreError& err = std::get<StoreError>(hb);
    EXPECT_EQ(err.code, ErrorCode::NotHolder);
    EXPECT_NE(err.message.find("held by b"), std::string::npos) << err.message;
    EXPECT_EQ(err.extra["held_by"]["agent"], "b");
}

// Two heartbeats in the same millisecond push two identical, equally valid heap entries.
TEST(TaskStore, DuplicateHeapEntriesExpireTheTaskOnce) {
    TaskStore s;
    run(s, req(Op::Create), T0);
    run(s, req(Op::Claim, "a", 1), T0);
    ASSERT_TRUE(std::holds_alternative<TimeMs>(s.heartbeat("a", 1, T0)));  // same expiry as claim
    EXPECT_EQ(s.collect_expired(T0 + L).size(), 1u);
}

TEST(TaskStore, CompletedTaskDoesNotExpire) {
    TaskStore s;
    run(s, req(Op::Create), T0);
    run(s, req(Op::Claim, "a", 1), T0);
    run(s, req(Op::Complete, "a", 1), T0 + 1);
    EXPECT_TRUE(s.collect_expired(T0 + L).empty());
    EXPECT_EQ(s.find(1)->state, TaskState::Done);
}

TEST(TaskStore, NextExpiryTracksTheEarliestLease) {
    TaskStore s;
    EXPECT_FALSE(s.next_expiry().has_value());
    run(s, req(Op::Create), T0);
    run(s, req(Op::Create), T0);
    run(s, req(Op::Claim, "a", 1), T0 + 10);
    run(s, req(Op::Claim, "b", 2), T0);
    EXPECT_EQ(s.next_expiry(), std::optional<TimeMs>(T0 + L));
}

// After a restart, held tasks get a full lease from restart time, not the stale one they were
// claimed with (heartbeats aren't logged, so the replayed expiry may be long past).
TEST(TaskStore, RearmGivesEveryHeldTaskAFreshLease) {
    TaskStore live;
    std::vector<Mutation> log;
    auto step = [&](const Request& r, TimeMs now) {
        PrepareResult p = live.prepare(r, now);
        ASSERT_TRUE(std::holds_alternative<Mutation>(p));
        log.push_back(std::get<Mutation>(p));
        live.apply(log.back());
    };
    step(req(Op::Create), T0);
    step(req(Op::Create), T0);
    step(req(Op::Claim, "a", 1), T0);
    step(req(Op::Claim, "b", 2), T0);
    step(req(Op::Complete, "b", 2), T0);

    TaskStore replayed;
    for (const auto& m : log) replayed.apply(from_record(to_record(m)));
    const TimeMs restart = T0 + 5 * L;  // server was down well past the old expiry
    replayed.rearm_leases(restart);

    EXPECT_EQ(replayed.find(1)->lease_expiry, restart + L);
    EXPECT_EQ(replayed.next_expiry(), std::optional<TimeMs>(restart + L));
    EXPECT_TRUE(replayed.collect_expired(restart + L - 1).empty());
    EXPECT_EQ(replayed.collect_expired(restart + L).size(), 1u);
}

// ---- Week 3: notes and release ----

TEST(TaskStore, OnlyTheHolderCanNoteOrRelease) {
    TaskStore s;
    run(s, req(Op::Create), T0);
    run(s, req(Op::Claim, "a", 1), T0);
    EXPECT_EQ(error_of(s, req(Op::Note, "b", 1, {}, "hi"), T0), ErrorCode::NotHolder);
    EXPECT_EQ(error_of(s, req(Op::Release, "b", 1), T0), ErrorCode::NotHolder);
    EXPECT_EQ(error_of(s, req(Op::Note, "a", 2, {}, "hi"), T0), ErrorCode::NotFound);
    run(s, req(Op::Complete, "a", 1), T0);
    EXPECT_EQ(error_of(s, req(Op::Note, "a", 1, {}, "after"), T0), ErrorCode::NotHolder);
}

TEST(TaskStore, ReleaseReopensAndKeepsTheReasonAsANote) {
    TaskStore s;
    run(s, req(Op::Create), T0);
    run(s, req(Op::Claim, "a", 1, {"src/"}), T0);
    run(s, req(Op::Note, "a", 1, {}, "half done"), T0 + 1);
    run(s, req(Op::Release, "a", 1, {}, "blocked on the loader"), T0 + 2);
    const Task* t = s.find(1);
    EXPECT_EQ(t->state, TaskState::Open);
    EXPECT_TRUE(t->holder.empty());
    EXPECT_TRUE(t->paths.empty());
    ASSERT_EQ(t->notes.size(), 2u);
    EXPECT_EQ(t->notes[1].text, "Released: blocked on the loader");
    // The claim response is how the next agent reads them.
    json claimed = run(s, req(Op::Claim, "b", 1), T0 + 3);
    EXPECT_EQ(claimed["task"]["notes"].size(), 2u);
    EXPECT_EQ(claimed["task"]["notes"][0]["agent"], "a");
}

TEST(TaskStore, ReleaseWithoutReasonAddsNoNote) {
    TaskStore s;
    run(s, req(Op::Create), T0);
    run(s, req(Op::Claim, "a", 1), T0);
    run(s, req(Op::Release, "a", 1), T0);
    EXPECT_TRUE(s.find(1)->notes.empty());
}

// The case only the generation check catches: a is released and b claims in the same
// millisecond, so b's lease has exactly the expiry of a's leftover heap entry. When that entry
// comes due it must not expire b's claim early... it is b's real expiry too, so b expires once,
// at the right time, with b's generation.
TEST(TaskStore, LeftoverEntryFromAnEarlierClaimIsStale) {
    TaskStore s;
    run(s, req(Op::Create), T0);
    run(s, req(Op::Claim, "a", 1), T0);  // entry (T0+L, gen 1)
    run(s, req(Op::Release, "a", 1), T0);
    run(s, req(Op::Claim, "b", 1), T0);  // entry (T0+L, gen 2), same expiry
    auto expired = s.collect_expired(T0 + L);
    ASSERT_EQ(expired.size(), 1u);
    EXPECT_EQ(expired[0].lease_gen, 2u);
}

// Heartbeat after a release: the task is open, so the agent is told it no longer holds it.
TEST(TaskStore, HeartbeatAfterReleaseIsRefused) {
    TaskStore s;
    run(s, req(Op::Create), T0);
    run(s, req(Op::Claim, "a", 1), T0);
    run(s, req(Op::Release, "a", 1), T0);
    auto hb = s.heartbeat("a", 1, T0 + 1);
    ASSERT_TRUE(std::holds_alternative<StoreError>(hb));
    EXPECT_EQ(std::get<StoreError>(hb).code, ErrorCode::NotHolder);
}

// Every week 3 mutation through the WAL encoding and back.
TEST(TaskStore, ReplayWithNotesReleaseAndExpiryRebuildsSameState) {
    TaskStore live;
    std::vector<Mutation> log;
    auto step = [&](const Request& r, TimeMs now) {
        PrepareResult p = live.prepare(r, now);
        ASSERT_TRUE(std::holds_alternative<Mutation>(p));
        log.push_back(std::get<Mutation>(p));
        live.apply(log.back());
    };
    step(req(Op::Create), T0);
    step(req(Op::Create), T0);
    step(req(Op::Claim, "a", 1), T0);
    step(req(Op::Note, "a", 1, {}, "started"), T0 + 1);
    step(req(Op::Release, "a", 1, {}, "stuck"), T0 + 2);
    step(req(Op::Claim, "b", 1), T0 + 3);
    step(req(Op::Claim, "c", 2), T0 + 3);
    for (const ExpireM& e : live.collect_expired(T0 + 3 + L)) {
        log.push_back(e);
        live.apply(log.back());
    }

    TaskStore replayed;
    for (const auto& m : log) replayed.apply(from_record(to_record(m)));
    EXPECT_EQ(replayed.list(std::nullopt, T0), live.list(std::nullopt, T0));
    EXPECT_EQ(replayed.find(1)->notes.size(), 2u);
    EXPECT_EQ(replayed.find(1)->state, TaskState::Open);
}

// ---- Week 4: path locks ----

StoreError store_error(TaskStore& s, const Request& r, TimeMs now) {
    PrepareResult p = s.prepare(r, now);
    auto* err = std::get_if<StoreError>(&p);
    EXPECT_NE(err, nullptr) << "expected an error";
    return err ? *err : StoreError{};
}

TEST(TaskStore, PathLockedErrorSaysWhoWhatAndForHowLong) {
    TaskStore s;
    run(s, req(Op::Create), T0);
    run(s, req(Op::Create), T0);
    run(s, req(Op::Create), T0);
    run(s, req(Op::Claim, "agent-c", 1, {"models/loader.py"}), T0);
    StoreError e = store_error(s, req(Op::Claim, "agent-b", 2, {"models/"}), T0 + 20'000);
    EXPECT_EQ(e.code, ErrorCode::PathLocked);
    EXPECT_NE(e.message.find("models/ overlaps models/loader.py, which is locked by agent-c (task 1)"),
              std::string::npos) << e.message;
    EXPECT_NE(e.message.find("about 40 more seconds"), std::string::npos) << e.message;
    EXPECT_NE(e.message.find("Open tasks you could take instead: 2, 3."), std::string::npos)
        << e.message;
    EXPECT_EQ(e.extra["held_by"]["agent"], "agent-c");
    EXPECT_EQ(e.extra["held_by"]["task"], 1);
    EXPECT_EQ(e.extra["held_by"]["expires_in_ms"], L - 20'000);
    EXPECT_EQ(s.find(2)->state, TaskState::Open);  // the refused claim changed nothing
}

TEST(TaskStore, ExpiryAndReleaseFreeTheLocks) {
    TaskStore s;
    run(s, req(Op::Create), T0);
    run(s, req(Op::Create), T0);
    run(s, req(Op::Create), T0);
    run(s, req(Op::Claim, "a", 1, {"api/"}), T0);
    run(s, req(Op::Claim, "b", 2, {"docs/"}), T0 + 1);
    for (const auto& e : s.collect_expired(T0 + L)) s.apply(Mutation{e});  // a dies
    run(s, req(Op::Release, "b", 2), T0 + L);
    run(s, req(Op::Claim, "c", 3, {"api/", "docs/"}), T0 + L);  // would fail if either were held
}

TEST(TaskStore, LockAddsPathsToAHeldTask) {
    TaskStore s;
    run(s, req(Op::Create), T0);
    run(s, req(Op::Create), T0);
    run(s, req(Op::Claim, "a", 1, {"src/api/"}), T0);
    run(s, req(Op::Claim, "b", 2), T0);
    json r = run(s, req(Op::Lock, "a", 1, {"src/models/", "src/api/"}), T0);
    EXPECT_EQ(r["paths"], json::array({"src/api/", "src/models/"}));  // no duplicate
    EXPECT_EQ(error_of(s, req(Op::Lock, "b", 2, {"src/"}), T0), ErrorCode::PathLocked);
    EXPECT_EQ(error_of(s, req(Op::Lock, "b", 1, {"other/"}), T0), ErrorCode::NotHolder);
    run(s, req(Op::Complete, "a", 1), T0);
    run(s, req(Op::Lock, "b", 2, {"src/"}), T0);  // everything a held is free now
}

// A claim whose paths partly conflict locks none of them.
TEST(TaskStore, RefusedClaimLocksNothing) {
    TaskStore s;
    run(s, req(Op::Create), T0);
    run(s, req(Op::Create), T0);
    run(s, req(Op::Create), T0);
    run(s, req(Op::Claim, "a", 1, {"models/loader.py"}), T0);
    EXPECT_EQ(error_of(s, req(Op::Claim, "b", 2, {"api/", "models/loader.py"}), T0),
              ErrorCode::PathLocked);
    run(s, req(Op::Claim, "c", 3, {"api/"}), T0);
}

// If memory and log ever disagreed, apply() must refuse loudly and change nothing, rather than
// let two tasks share a path.
TEST(TaskStore, ConflictingClaimInApplyThrowsAndChangesNothing) {
    TaskStore s;
    run(s, req(Op::Create), T0);
    run(s, req(Op::Create), T0);
    run(s, req(Op::Claim, "a", 1, {"src/"}), T0);
    EXPECT_THROW(s.apply(Mutation{ClaimM{2, "b", {"src/x"}, T0 + L, T0}}), std::logic_error);
    EXPECT_EQ(s.find(2)->state, TaskState::Open);
    EXPECT_TRUE(s.find(2)->paths.empty());
}

TEST(TaskStore, ReplayRebuildsTheLocks) {
    TaskStore live;
    std::vector<Mutation> log;
    auto step = [&](const Request& r, TimeMs now) {
        PrepareResult p = live.prepare(r, now);
        ASSERT_TRUE(std::holds_alternative<Mutation>(p));
        log.push_back(std::get<Mutation>(p));
        live.apply(log.back());
    };
    for (int i = 0; i < 4; ++i) step(req(Op::Create), T0);
    step(req(Op::Claim, "a", 1, {"src/"}), T0);
    step(req(Op::Lock, "a", 1, {"docs/"}), T0);
    step(req(Op::Claim, "b", 2, {"tests/"}), T0);
    step(req(Op::Complete, "b", 2), T0);
    step(req(Op::Claim, "c", 3, {"tests/unit/"}), T0);

    TaskStore replayed;
    for (const auto& m : log) replayed.apply(from_record(to_record(m)));
    EXPECT_EQ(replayed.list(std::nullopt, T0), live.list(std::nullopt, T0));
    EXPECT_EQ(error_of(replayed, req(Op::Claim, "d", 4, {"src/a.cpp"}), T0), ErrorCode::PathLocked);
    EXPECT_EQ(error_of(replayed, req(Op::Claim, "d", 4, {"docs/"}), T0), ErrorCode::PathLocked);
    EXPECT_EQ(error_of(replayed, req(Op::Claim, "d", 4, {"tests/"}), T0), ErrorCode::PathLocked);
    run(replayed, req(Op::Claim, "d", 4, {"tests/e2e/"}), T0);  // b's lock was released
}
