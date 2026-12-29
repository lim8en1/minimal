#pragma once

// In-memory child -> parent map over the cost history, so the totals path
// can walk ONE session's subagent subtree (or its ancestor chain) without
// loading every stored history per call. The totals RPC used to do exactly
// that -- SessionIds() + Load() of every session ever recorded -- on every
// status-line poll, a cost that grew without bound with history.
//
// BUILT LAZILY, ONCE: the first query reads every history's head a single
// time to learn the parent edges (a corrupt head is skipped and logged, the
// same rule the totals path always followed). After that the observer keeps it
// current through Note() -- it sees each session's rollup parent (a child
// session's launcher: RollupParentOf) on every round
// and turn, and it is the store's only writer, so no edge can appear that
// the index does not hear about. A parent is pinned by the first write (the
// store's own rule), so an edge never changes once known.
//
// THREADING: Note() is called on the observer thread, queries on gRPC
// handler threads, the push hub's worker and the budget gate. The lazy build
// reads the store OUTSIDE the map's mutex (under a build mutex only queries
// wait on) and merges what it read in one step: a whole-store scan must
// never hold up Note(), which the observer calls with a turn just committed.
//
// SIZE: one edge per stored cost history -- the store keeps a history per
// session that ever ran a turn, deleted ones included (cost_store.hpp
// "LIFETIME"), and the index mirrors it -- plus one per live session a
// budget check noted before its first turn was stored. A few dozen bytes a
// session; it grows with the store and no faster.

#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "cost_store.hpp"

namespace minimal::cost_tracker {

class SessionIndex {
public:
    // Borrowed; process lifetime.
    explicit SessionIndex(const CostStore& store) : store_(store) {}

    // Records the edge learned live. An empty parent marks a root. Cheap
    // before the lazy build (the build will learn the same edge from the
    // store, or keep this one if the blob is not written yet).
    void Note(const std::string& session_id, const std::string& parent_session_id);

    // `root` first, then its descendants breadth-first. Visited-guarded: a
    // corrupt blob forging a parent cycle still terminates.
    std::vector<std::string> Subtree(const std::string& root);

    // `session_id`'s parent, grandparent, ... (not `session_id` itself).
    // Cycle-guarded like Subtree.
    std::vector<std::string> Ancestors(const std::string& session_id);

private:
    // Fills the index from the store, once; throws (unbuilt, retried by the
    // next query) when the store cannot list its sessions.
    void EnsureBuilt();
    void AddEdgeLocked(const std::string& session_id, const std::string& parent_session_id);

    const CostStore& store_;
    std::mutex build_mtx_;          // one builder; never taken by Note()
    std::atomic<bool> built_{false};
    std::mutex mtx_;                // the maps below
    std::map<std::string, std::string> parent_;
    std::map<std::string, std::vector<std::string>> children_;
};

}  // namespace minimal::cost_tracker
