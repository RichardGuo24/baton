#pragma once

// Hierarchical path locks. Paths are split on '/', one trie node per segment.
// Locking "src/" conflicts with any lock on "src/..." held by another task, and vice versa.
// Sibling paths ("src/api/" and "src/parser/") never conflict. A task never conflicts with itself.

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "baton/types.h"

namespace baton {

// "src/parser/" -> {"src", "parser"};  "/README.md" -> {"README.md"};  "a//b" -> {"a", "b"}.
// "." segments are dropped too. ".." is rejected by the protocol parser before paths get here.
std::vector<std::string> split_path(std::string_view path);

struct LockConflict {
    std::string requested;  // the path the caller asked for
    std::string held;       // the path that is already locked
    TaskId holder = 0;      // the task holding `held`
};

class PathTrie {
   public:
    // All or nothing: if every path can be locked for `task`, lock them all and return {}.
    // Otherwise lock nothing and return every conflict found.
    std::vector<LockConflict> try_lock(TaskId task, const std::vector<std::string>& paths);

    // The check half of try_lock, without changing anything. TaskStore::prepare is const, so it
    // uses this; apply() then calls try_lock, which must find no conflicts.
    std::vector<LockConflict> conflicts(TaskId task, const std::vector<std::string>& paths) const;

    // Release the given paths held by `task`. Decrement locked_below on the way and prune
    // nodes that become empty. Unknown paths, and paths held by other tasks, are ignored.
    void unlock(TaskId task, const std::vector<std::string>& paths);

    // The task holding `path` itself or any ancestor of it, if any. Useful for tests and errors.
    std::optional<TaskId> holder_of(std::string_view path) const;

    // Number of locked paths.
    size_t size() const;

   private:
    struct Node {
        std::unordered_map<std::string, std::unique_ptr<Node>> children;
        TaskId holder = 0;          // task locking exactly this node, 0 if none
        uint32_t locked_below = 0;  // locks strictly inside this subtree
    };
    void lock_one(TaskId task, const std::vector<std::string>& parts);
    void collect_below(const Node& node, std::vector<std::string>& parts, TaskId task,
                       const std::string& requested, std::vector<LockConflict>& out) const;

    Node root_;
};

}  // namespace baton
