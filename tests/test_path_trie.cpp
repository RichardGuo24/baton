// Tests for PathTrie.

#include <gtest/gtest.h>

#include <set>

#include "baton/path_trie.h"

using namespace baton;

TEST(PathTrie, SplitPath) {
    EXPECT_EQ(split_path("src/parser/"), (std::vector<std::string>{"src", "parser"}));
    EXPECT_EQ(split_path("/README.md"), (std::vector<std::string>{"README.md"}));
    EXPECT_EQ(split_path("a//b"), (std::vector<std::string>{"a", "b"}));
}

TEST(PathTrie, SiblingsDoNotConflict) {
    PathTrie t;
    EXPECT_TRUE(t.try_lock(1, {"src/parser/"}).empty());
    EXPECT_TRUE(t.try_lock(2, {"src/api/"}).empty());
    EXPECT_EQ(t.size(), 2u);
}

TEST(PathTrie, AncestorBlocksDescendant) {
    PathTrie t;
    ASSERT_TRUE(t.try_lock(1, {"src/"}).empty());
    auto conflicts = t.try_lock(2, {"src/parser/lexer.cpp"});
    ASSERT_EQ(conflicts.size(), 1u);
    EXPECT_EQ(conflicts[0].holder, 1u);
}

TEST(PathTrie, DescendantBlocksAncestor) {
    PathTrie t;
    ASSERT_TRUE(t.try_lock(1, {"src/parser/lexer.cpp"}).empty());
    auto conflicts = t.try_lock(2, {"src/"});
    ASSERT_EQ(conflicts.size(), 1u);
    EXPECT_EQ(conflicts[0].holder, 1u);
}

TEST(PathTrie, SameTaskNeverConflicts) {
    PathTrie t;
    ASSERT_TRUE(t.try_lock(1, {"README.md"}).empty());
    EXPECT_TRUE(t.try_lock(1, {"README.md"}).empty());
}

TEST(PathTrie, AllOrNothing) {
    PathTrie t;
    ASSERT_TRUE(t.try_lock(1, {"models/loader.py"}).empty());
    auto conflicts = t.try_lock(2, {"api/predict/", "models/loader.py"});
    EXPECT_FALSE(conflicts.empty());
    EXPECT_FALSE(t.holder_of("api/predict/").has_value());  // nothing from the failed call stuck
}

TEST(PathTrie, UnlockFreesPathsAndPrunes) {
    PathTrie t;
    ASSERT_TRUE(t.try_lock(1, {"src/parser/", "docs/"}).empty());
    t.unlock(1, {"src/parser/", "docs/"});
    EXPECT_EQ(t.size(), 0u);
    EXPECT_TRUE(t.try_lock(2, {"src/"}).empty());  // locked_below was decremented correctly
}

TEST(PathTrie, HolderOfSeesAncestors) {
    PathTrie t;
    ASSERT_TRUE(t.try_lock(4, {"api/"}).empty());
    EXPECT_EQ(t.holder_of("api/predict/route.py"), std::optional<TaskId>(4));
    EXPECT_FALSE(t.holder_of("models/").has_value());
}

TEST(PathTrie, SplitPathDropsDotsAndNormalizesSpellings) {
    EXPECT_EQ(split_path("./src/./api"), (std::vector<std::string>{"src", "api"}));
    EXPECT_EQ(split_path("/"), std::vector<std::string>{});
    EXPECT_EQ(split_path("src"), split_path("/src/"));
}

// Two spellings of one place must conflict.
TEST(PathTrie, DifferentSpellingsOfOnePathConflict) {
    PathTrie t;
    ASSERT_TRUE(t.try_lock(1, {"src/"}).empty());
    EXPECT_EQ(t.try_lock(2, {"/src"}).size(), 1u);
    EXPECT_EQ(t.try_lock(2, {"./src/./"}).size(), 1u);
}

// "/" is the whole repo: it conflicts with everything, and everything conflicts with it.
TEST(PathTrie, RootLockCoversEverything) {
    PathTrie t;
    ASSERT_TRUE(t.try_lock(1, {"/"}).empty());
    auto c = t.try_lock(2, {"deep/inside/file.cpp"});
    ASSERT_EQ(c.size(), 1u);
    EXPECT_EQ(c[0].held, "/");
    EXPECT_EQ(t.size(), 1u);
    t.unlock(1, {"/"});
    ASSERT_TRUE(t.try_lock(2, {"a/b"}).empty());
    EXPECT_EQ(t.try_lock(3, {"/"}).size(), 1u);
}

// The DFS names every holder below, with the full held path, so the error can say who to wait for.
TEST(PathTrie, ConflictsBelowAreAllReportedWithFullPaths) {
    PathTrie t;
    ASSERT_TRUE(t.try_lock(1, {"src/parser/lexer.cpp"}).empty());
    ASSERT_TRUE(t.try_lock(2, {"src/api/"}).empty());
    auto c = t.try_lock(3, {"src/"});
    ASSERT_EQ(c.size(), 2u);
    std::set<std::string> held{c[0].held, c[1].held};
    EXPECT_EQ(held, (std::set<std::string>{"src/parser/lexer.cpp", "src/api"}));
    for (const auto& x : c) EXPECT_EQ(x.requested, "src/");
}

// Locking the same path twice must not bump locked_below twice, or unlocking once would leave
// the ancestors looking busy forever.
TEST(PathTrie, RelockingOwnPathDoesNotDoubleCount) {
    PathTrie t;
    ASSERT_TRUE(t.try_lock(1, {"src/a"}).empty());
    ASSERT_TRUE(t.try_lock(1, {"src/a", "src/a"}).empty());
    EXPECT_EQ(t.size(), 1u);
    t.unlock(1, {"src/a"});
    EXPECT_EQ(t.size(), 0u);
    EXPECT_TRUE(t.try_lock(2, {"src/"}).empty());
}

// A task may hold a directory and something inside it; other tasks are blocked by both.
TEST(PathTrie, TaskCanHoldNestedPaths) {
    PathTrie t;
    ASSERT_TRUE(t.try_lock(1, {"src/", "src/api/x.cpp"}).empty());
    EXPECT_EQ(t.size(), 2u);
    EXPECT_FALSE(t.try_lock(2, {"src/api/"}).empty());
    t.unlock(1, {"src/"});
    EXPECT_FALSE(t.try_lock(2, {"src/api/"}).empty());  // x.cpp is still held
    t.unlock(1, {"src/api/x.cpp"});
    EXPECT_TRUE(t.try_lock(2, {"src/api/"}).empty());
}

TEST(PathTrie, UnlockIgnoresOtherTasksAndUnknownPaths) {
    PathTrie t;
    ASSERT_TRUE(t.try_lock(1, {"src/"}).empty());
    t.unlock(2, {"src/"});           // not 2's lock
    t.unlock(1, {"nowhere/else"});   // never locked
    EXPECT_EQ(t.holder_of("src/x"), std::optional<TaskId>(1));
}

// Unlocking a deep path must not prune a parent that something else still needs.
TEST(PathTrie, PruningStopsAtNodesStillInUse) {
    PathTrie t;
    ASSERT_TRUE(t.try_lock(1, {"a/b/c"}).empty());
    ASSERT_TRUE(t.try_lock(2, {"a/x"}).empty());
    t.unlock(1, {"a/b/c"});
    EXPECT_EQ(t.holder_of("a/x"), std::optional<TaskId>(2));
    EXPECT_FALSE(t.try_lock(3, {"a/"}).empty());
    EXPECT_TRUE(t.try_lock(3, {"a/b/"}).empty());
}

// conflicts() is the const check prepare() relies on: it must not lock anything.
TEST(PathTrie, ConflictsChecksWithoutLocking) {
    PathTrie t;
    EXPECT_TRUE(t.conflicts(1, {"src/"}).empty());
    EXPECT_EQ(t.size(), 0u);
}
