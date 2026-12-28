#include "spawn_tree.hpp"

#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

namespace minimal::subagents {
namespace {

void Decrement(std::unordered_map<std::string, std::int64_t>& counts, const std::string& key) {
    const auto it = counts.find(key);
    if (it != counts.end() && --it->second <= 0) counts.erase(it);
}

std::int64_t CountOf(const std::unordered_map<std::string, std::int64_t>& counts,
                     const std::string& key) {
    const auto it = counts.find(key);
    return it == counts.end() ? 0 : it->second;
}

}  // namespace

int SpawnTree::DepthOf(const std::string& session_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = by_child_.find(session_id);
    return it == by_child_.end() ? 0 : it->second->depth;
}

SpawnTree::Admission SpawnTree::Admit(const std::string& parent_id,
                                      const SubagentsConfig& limits) {
    std::lock_guard<std::mutex> lock(mu_);
    Admission out;
    const auto parent = by_child_.find(parent_id);
    const int parent_depth = parent == by_child_.end() ? 0 : parent->second->depth;
    const std::string root_id = parent == by_child_.end() ? parent_id : parent->second->root_id;
    if (parent_depth >= limits.max_depth) {
        out.refusal = limits.max_depth == 1
                          ? "a subagent cannot spawn subagents"
                          : "a subagent at this depth cannot spawn subagents";
        return out;
    }
    // Over-limit spawns are an error the model adapts to, not a queue it
    // blocks in -- a tool that hangs is a turn that never ends.
    if (CountOf(per_parent_, parent_id) >= limits.max_concurrent) {
        out.refusal = "subagent limit reached (" + std::to_string(limits.max_concurrent) +
                      " concurrent); wait for one to finish";
        return out;
    }
    if (limits.max_depth > 1 && CountOf(per_root_, root_id) >= limits.max_per_run) {
        out.refusal = "subagent limit for this task reached (" +
                      std::to_string(limits.max_per_run) +
                      " running at once, nested ones included); wait for one to finish";
        return out;
    }
    auto ticket = std::make_shared<Node>();
    ticket->parent_id = parent_id;
    ticket->root_id = root_id;
    ticket->depth = parent_depth + 1;
    ++per_parent_[parent_id];
    ++per_root_[root_id];
    ++unstarted_;
    out.depth = ticket->depth;
    out.ticket = std::move(ticket);
    return out;
}

void SpawnTree::Settle(Node& ticket) {
    if (ticket.settled) return;
    ticket.settled = true;
    if (--unstarted_ <= 0) {
        unstarted_ = 0;
        ended_before_start_.clear();
    }
}

void SpawnTree::Started(const std::shared_ptr<Node>& ticket, const std::string& child_id) {
    std::lock_guard<std::mutex> lock(mu_);
    // The session already ended (Forget ran first): never enter it, or its
    // node would outlive it for good.
    const bool ended = ended_before_start_.erase(child_id) != 0;
    Settle(*ticket);
    if (ticket->released || ended) return;  // ended before it was announced
    ticket->child_id = child_id;
    by_child_[child_id] = ticket;
}

void SpawnTree::Release(const std::shared_ptr<Node>& ticket) {
    if (ticket == nullptr) return;
    std::lock_guard<std::mutex> lock(mu_);
    if (ticket->released) return;
    ticket->released = true;
    Settle(*ticket);
    Decrement(per_parent_, ticket->parent_id);
    Decrement(per_root_, ticket->root_id);
}

void SpawnTree::Forget(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(mu_);
    if (by_child_.erase(session_id) == 0 && unstarted_ > 0) {
        ended_before_start_.insert(session_id);
    }
}

bool SpawnTree::KnowsForTesting(const std::string& session_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    return by_child_.count(session_id) != 0;
}

std::int64_t SpawnTree::LiveUnderRootForTesting(const std::string& root_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    return CountOf(per_root_, root_id);
}

std::size_t SpawnTree::LiveForTesting() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::size_t live = 0;
    for (const auto& [parent, count] : per_parent_) live += static_cast<std::size_t>(count);
    return live;
}

}  // namespace minimal::subagents
