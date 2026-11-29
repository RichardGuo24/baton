#include "baton/path_trie.h"

namespace baton {

// ---------------------------------------------------------------------------------------------
// Paths
//
// A path is a list of segments: "src/parser/lexer.cpp" -> {"src", "parser", "lexer.cpp"}. Empty
// segments (leading '/', trailing '/', "a//b") and "." are dropped, so "src", "src/", "/src" and
// "./src" all name the same node. That is deliberate: a lock is about a place in the repo, and two
// spellings of one place must conflict. ".." is rejected earlier, by the protocol parser, because
// "src/../secrets" would otherwise land on a different node than "secrets" and dodge its lock.
//
// A path with no segments at all ("/") is the root: the whole repo.
// ---------------------------------------------------------------------------------------------

std::vector<std::string> split_path(std::string_view path) {
    std::vector<std::string> parts;
    size_t start = 0;
    while (start <= path.size()) {
        size_t slash = path.find('/', start);
        if (slash == std::string_view::npos) slash = path.size();
        std::string_view seg = path.substr(start, slash - start);
        if (!seg.empty() && seg != ".") parts.emplace_back(seg);
        start = slash + 1;
    }
    return parts;
}

namespace {

std::string join(const std::vector<std::string>& parts, size_t n) {
    if (n == 0) return "/";  // the root
    std::string out;
    for (size_t i = 0; i < n; ++i) {
        if (i > 0) out += '/';
        out += parts[i];
    }
    return out;
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// Conflicts
//
// Locking P for task T conflicts with another task's lock on:
//   1. an ancestor of P (including the root): walk down from the root, checking each node;
//   2. P itself;
//   3. a descendant of P: if P's locked_below is 0 there are none, in O(1). Otherwise a DFS of
//      P's subtree finds them, which we need anyway to name the holders in the error.
// Locks held by T itself never conflict, so a task can re-lock its own paths, or lock "src/" and
// "src/api/" together.
//
// Cost: O(depth of P) for 1 and 2. Step 3 is O(size of P's subtree), but only when something is
// locked below P, and then the DFS visits only nodes that exist (locked paths and their parents).
// ---------------------------------------------------------------------------------------------

// Every lock strictly below `node` held by a task other than `task`. `parts` is the path to `node`
// and is extended and restored as the DFS goes down and back up.
void PathTrie::collect_below(const Node& node, std::vector<std::string>& parts, TaskId task,
                             const std::string& requested, std::vector<LockConflict>& out) const {
    for (const auto& [name, child] : node.children) {
        parts.push_back(name);
        if (child->holder != 0 && child->holder != task) {
            out.push_back(LockConflict{requested, join(parts, parts.size()), child->holder});
        }
        // locked_below says whether going further down can find anything.
        if (child->locked_below > 0) collect_below(*child, parts, task, requested, out);
        parts.pop_back();
    }
}

std::vector<LockConflict> PathTrie::conflicts(TaskId task,
                                              const std::vector<std::string>& paths) const {
    std::vector<LockConflict> out;
    for (const std::string& requested : paths) {
        std::vector<std::string> parts = split_path(requested);
        const Node* node = &root_;
        bool reached = true;  // did the walk reach P's node, or run out of trie first?
        for (size_t depth = 0;; ++depth) {
            // `node` is the ancestor at `depth` segments (depth == parts.size() means P itself).
            if (node->holder != 0 && node->holder != task) {
                out.push_back(LockConflict{requested, join(parts, depth), node->holder});
            }
            if (depth == parts.size()) break;
            auto it = node->children.find(parts[depth]);
            if (it == node->children.end()) {
                // No node for the rest of the path: nothing is locked at or below P.
                reached = false;
                break;
            }
            node = it->second.get();
        }
        if (reached && node->locked_below > 0) collect_below(*node, parts, task, requested, out);
    }
    return out;
}

// ---------------------------------------------------------------------------------------------
// Locking and unlocking
// ---------------------------------------------------------------------------------------------

std::vector<LockConflict> PathTrie::try_lock(TaskId task, const std::vector<std::string>& paths) {
    // All or nothing: check every path first, then lock them all. Checking and locking one at a
    // time would leave the first few locked when a later one conflicts.
    std::vector<LockConflict> found = conflicts(task, paths);
    if (!found.empty()) return found;
    for (const std::string& p : paths) lock_one(task, split_path(p));
    return {};
}

void PathTrie::lock_one(TaskId task, const std::vector<std::string>& parts) {
    // First find or create the node, remembering the path down so we can bump locked_below on
    // every ancestor. If this task already holds the node (a repeated path), there is nothing to
    // do, and bumping the counters again would make them wrong forever.
    std::vector<Node*> ancestors;  // root .. P's parent
    Node* node = &root_;
    for (const std::string& seg : parts) {
        ancestors.push_back(node);
        std::unique_ptr<Node>& child = node->children[seg];
        if (!child) child = std::make_unique<Node>();
        node = child.get();
    }
    if (node->holder == task) return;
    node->holder = task;
    for (Node* a : ancestors) a->locked_below += 1;
}

void PathTrie::unlock(TaskId task, const std::vector<std::string>& paths) {
    for (const std::string& p : paths) {
        std::vector<std::string> parts = split_path(p);
        std::vector<Node*> ancestors;
        Node* node = &root_;
        bool found = true;
        for (const std::string& seg : parts) {
            auto it = node->children.find(seg);
            if (it == node->children.end()) {
                found = false;
                break;
            }
            ancestors.push_back(node);
            node = it->second.get();
        }
        // Unknown paths, or paths held by someone else, are ignored: unlock only ever removes
        // this task's own locks. (A task may list the same path twice; the second is a no-op.)
        if (!found || node->holder != task) continue;
        node->holder = 0;
        for (Node* a : ancestors) a->locked_below -= 1;

        // Prune from the bottom up: a node with no lock, nothing locked below and no children is
        // dead weight. Stop at the first node still in use; everything above it is in use too.
        for (size_t i = parts.size(); i-- > 0;) {
            Node* parent = ancestors[i];
            auto it = parent->children.find(parts[i]);
            Node* child = it->second.get();
            if (child->holder != 0 || child->locked_below != 0 || !child->children.empty()) break;
            parent->children.erase(it);
        }
    }
}

std::optional<TaskId> PathTrie::holder_of(std::string_view path) const {
    // The nearest lock at or above `path`. Walking down, the first holder we meet is the
    // outermost one; any lock on `path` itself is also covered by it, so it is the answer.
    std::vector<std::string> parts = split_path(path);
    const Node* node = &root_;
    for (size_t depth = 0;; ++depth) {
        if (node->holder != 0) return node->holder;
        if (depth == parts.size()) return std::nullopt;
        auto it = node->children.find(parts[depth]);
        if (it == node->children.end()) return std::nullopt;
        node = it->second.get();
    }
}

size_t PathTrie::size() const {
    // locked_below on the root counts every lock except one on the root itself.
    return root_.locked_below + (root_.holder != 0 ? 1 : 0);
}

}  // namespace baton
