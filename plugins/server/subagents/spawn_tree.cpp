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

SpawnTree::Admission SpawnTree::Admit(const std::string& owner_id, const std::string& root_id,
                                      int child_depth, const SubagentsConfig& limits) {
    std::lock_guard<std::mutex> lock(mu_);
    Admission out;
    if (child_depth > limits.max_depth) {
        out.refusal = limits.max_depth == 1
                          ? "a subagent cannot spawn subagents"
                          : "a subagent at this depth cannot spawn subagents";
        return out;
    }
    // Over-limit spawns are an error the model adapts to, not a queue it
    // blocks in -- a tool that hangs is a turn that never ends.
    if (CountOf(per_owner_, owner_id) >= limits.max_concurrent) {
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
    ticket->owner_id = owner_id;
    ticket->root_id = root_id;
    ++per_owner_[owner_id];
    ++per_root_[root_id];
    out.ticket = std::move(ticket);
    return out;
}

void SpawnTree::Release(const std::shared_ptr<Node>& ticket) {
    if (ticket == nullptr) return;
    std::lock_guard<std::mutex> lock(mu_);
    if (ticket->released) return;
    ticket->released = true;
    Decrement(per_owner_, ticket->owner_id);
    Decrement(per_root_, ticket->root_id);
}

std::int64_t SpawnTree::LiveUnderRootForTesting(const std::string& root_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    return CountOf(per_root_, root_id);
}

std::size_t SpawnTree::LiveForTesting() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::size_t live = 0;
    for (const auto& [owner, count] : per_owner_) live += static_cast<std::size_t>(count);
    return live;
}

}  // namespace minimal::subagents
