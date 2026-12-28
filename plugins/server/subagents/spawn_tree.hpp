#pragma once

// The plugin's count of the tasks its children are running: per owner (the
// session a task is for) and per unit (the top-level session above it). In
// memory only -- none outlives the server -- so the limits need no core
// count: a task is counted from the moment its spawn (or continue) is
// admitted (an admission ticket, before the child exists or is reopened)
// until its turn ends. Where a child sits -- its root and depth -- is core's
// record (ChildSessionService::PlaceOf), stored with the session, so a
// continued or resumed child keeps its place and the depth limit holds
// across both.
//
// Thread-safe: spawns of one round run concurrently (parallel tool dispatch),
// and a child ends on its own worker.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include "subagents_config.hpp"

namespace minimal::subagents {

class SpawnTree {
public:
    struct Node;
    // What Admit decided: a ticket to run the task, or why not.
    struct Admission {
        std::shared_ptr<Node> ticket;  // null when refused
        std::string refusal;           // model-facing; empty when admitted
    };

    // Admits one more task for `owner_id`, run by a child at `child_depth`
    // (1 = a top-level session's child) under the unit topped by `root_id`,
    // under `limits` -- the depth, the per-owner count, and (once max_depth >
    // 1) the per-run count -- and counts it from now on. The check and the
    // count are one critical section: two concurrent spawns at the limit
    // cannot both pass.
    Admission Admit(const std::string& owner_id, const std::string& root_id, int child_depth,
                    const SubagentsConfig& limits);

    // The task ended (or never started): it no longer counts against the
    // limits. Idempotent.
    void Release(const std::shared_ptr<Node>& ticket);

    // Testing seams: what is counted now, in all and under one root.
    std::size_t LiveForTesting() const;
    std::int64_t LiveUnderRootForTesting(const std::string& root_id) const;

private:
    mutable std::mutex mu_;
    std::unordered_map<std::string, std::int64_t> per_owner_;
    std::unordered_map<std::string, std::int64_t> per_root_;
};

struct SpawnTree::Node {
    std::string owner_id;
    std::string root_id;
    bool released = false;  // under SpawnTree::mu_
};

}  // namespace minimal::subagents
