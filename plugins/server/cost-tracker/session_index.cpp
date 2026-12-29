#include "session_index.hpp"

#include <algorithm>
#include <set>
#include <utility>

#include "minimal/common/logger.hpp"

namespace minimal::cost_tracker {

void SessionIndex::Note(const std::string& session_id, const std::string& parent_session_id) {
    if (session_id.empty()) return;
    std::lock_guard<std::mutex> lock(mtx_);
    AddEdgeLocked(session_id, parent_session_id);
}

std::vector<std::string> SessionIndex::Subtree(const std::string& root) {
    EnsureBuilt();
    std::lock_guard<std::mutex> lock(mtx_);
    std::vector<std::string> subtree{root};
    std::set<std::string> visited{root};
    for (std::size_t i = 0; i < subtree.size(); ++i) {
        const auto kids = children_.find(subtree[i]);
        if (kids == children_.end()) continue;
        for (const auto& child : kids->second) {
            if (visited.insert(child).second) subtree.push_back(child);
        }
    }
    return subtree;
}

std::vector<std::string> SessionIndex::Ancestors(const std::string& session_id) {
    EnsureBuilt();
    std::lock_guard<std::mutex> lock(mtx_);
    std::vector<std::string> ancestors;
    std::set<std::string> visited{session_id};
    for (auto it = parent_.find(session_id); it != parent_.end() && !it->second.empty();
         it = parent_.find(it->second)) {
        if (!visited.insert(it->second).second) break;
        ancestors.push_back(it->second);
    }
    return ancestors;
}

void SessionIndex::EnsureBuilt() {
    if (built_.load(std::memory_order_acquire)) return;
    const std::lock_guard<std::mutex> build(build_mtx_);
    if (built_.load(std::memory_order_acquire)) return;
    // Marked built only once the id listing succeeded: a storage error there
    // throws to the caller, and the next query retries the build instead of
    // trusting an index that was never filled.
    const auto ids = store_.SessionIds();
    std::vector<std::pair<std::string, std::string>> edges;
    edges.reserve(ids.size());
    for (const auto& id : ids) {
        try {
            edges.emplace_back(id, store_.LoadFields(id).parent_session_id);
        } catch (const std::exception& error) {
            // One unreadable head loses one edge, not the index. Its edge
            // is all the index needs, so a corrupt chunk behind a readable
            // head loses nothing here.
            minimal::common::DefaultLogger().warn(
                "cost-tracker: skipping unreadable cost history for session {}: {}", id,
                error.what());
        }
    }
    // Edges Note() learned meanwhile are already in: the merge follows the
    // same first-write rule, so the order the two arrive in does not matter.
    {
        const std::lock_guard<std::mutex> lock(mtx_);
        for (const auto& [id, parent] : edges) AddEdgeLocked(id, parent);
    }
    built_.store(true, std::memory_order_release);
}

void SessionIndex::AddEdgeLocked(const std::string& session_id,
                                 const std::string& parent_session_id) {
    // First write pins the parent (the store's rule): a known edge is final.
    const auto [it, inserted] = parent_.emplace(session_id, parent_session_id);
    if (!inserted) {
        if (!it->second.empty() || parent_session_id.empty()) return;
        it->second = parent_session_id;   // a root-by-default learns its real parent
    }
    if (parent_session_id.empty()) return;
    auto& kids = children_[parent_session_id];
    if (std::find(kids.begin(), kids.end(), session_id) == kids.end()) kids.push_back(session_id);
}

}  // namespace minimal::cost_tracker
