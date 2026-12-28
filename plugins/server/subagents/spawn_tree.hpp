#pragma once

// The plugin's own record of the children it started: who spawned whom, how
// deep, under which top-level session. In memory only -- none outlives the
// server -- so the limits need no core count: a child is counted from the
// moment its spawn is admitted (an admission ticket, before the child exists)
// until its task's turn ends. Its place in the tree (depth, root) is kept
// until the session itself ends: a person may keep working in a finished
// child's tab, and what it spawns then still nests under it.
//
// Thread-safe: spawns of one round run concurrently (parallel tool dispatch),
// and a child ends on its own worker.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "subagents_config.hpp"

namespace minimal::subagents {

class SpawnTree {
public:
    struct Node;
    // What Admit decided: a ticket to start the child, or why not.
    struct Admission {
        std::shared_ptr<Node> ticket;  // null when refused
        std::string refusal;           // model-facing; empty when admitted
        int depth = 0;                 // the child's depth (1 = a top-level session's child)
    };

    // The depth of `session_id`: 0 for a session this plugin did not start
    // (a top-level one), else its spawn depth.
    int DepthOf(const std::string& session_id) const;

    // Admits one more child of `parent_id` under `limits` -- the depth, the
    // per-parent count, and (once max_depth > 1) the per-run count -- and
    // counts it from now on. The check and the count are one critical
    // section: two concurrent spawns at the limit cannot both pass.
    Admission Admit(const std::string& parent_id, const SubagentsConfig& limits);

    // The admitted child exists, as `child_id`: its own spawns find their
    // depth and run through it.
    void Started(const std::shared_ptr<Node>& ticket, const std::string& child_id);

    // The child's task ended (or its start failed): it no longer counts
    // against the limits. Its depth and root stay known (Forget drops them).
    // Idempotent.
    void Release(const std::shared_ptr<Node>& ticket);

    // The session `session_id` ended: if it was a child of this tree, its
    // place in the tree goes. No-op for any other session -- except that a
    // child can end before its spawn's Started runs (its tab closed during
    // the start): while any admitted child is not yet started, an id Forget
    // did not find is remembered, so a late Started does not enter it.
    void Forget(const std::string& session_id);

    // Testing seam: whether `session_id` has a place in the tree.
    bool KnowsForTesting(const std::string& session_id) const;

    // Testing seams: what is counted now, in all and under one root.
    std::size_t LiveForTesting() const;
    std::int64_t LiveUnderRootForTesting(const std::string& root_id) const;

private:
    // The ticket is no longer pending a start (under mu_).
    void Settle(Node& ticket);

    mutable std::mutex mu_;
    std::unordered_map<std::string, std::int64_t> per_parent_;
    std::unordered_map<std::string, std::int64_t> per_root_;
    std::unordered_map<std::string, std::shared_ptr<Node>> by_child_;
    // Admitted tickets neither Started nor Released yet, and the ids Forget
    // saw meanwhile that were not in the tree (cleared once none is
    // pending, so it holds only what ended during a start).
    std::int64_t unstarted_ = 0;
    std::unordered_set<std::string> ended_before_start_;
};

struct SpawnTree::Node {
    std::string parent_id;
    std::string root_id;
    std::string child_id;  // set by Started
    int depth = 0;
    bool released = false;  // under SpawnTree::mu_
    bool settled = false;   // Started or Released: no longer unstarted_ (under mu_)
};

}  // namespace minimal::subagents
