#include "memory_runtime.hpp"

#include <algorithm>
#include <system_error>

#include "minimal/config/project_trust.hpp"
#include "minimal/ext/skills/skill_names.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "policy.hpp"

namespace minimal::memory {

std::filesystem::path WorktreeRoot(const std::filesystem::path& session_root) {
    std::filesystem::path current = session_root;
    while (!current.empty()) {
        std::error_code ec;
        if (std::filesystem::exists(current / ".git", ec)) return current;
        auto parent = current.parent_path();
        if (parent == current) break;
        current = parent;
    }
    return session_root;
}

Locations MemoryRuntime::LocationsFor(const std::filesystem::path& session_root) const {
    Locations where;
    where.config_dir = config_dir;
    if (!session_root.empty()) {
        where.project_root = WorktreeRoot(session_root);
        where.project_trusted = trust == nullptr || trust->Allows(where.project_root);
    }
    return where;
}

void MemoryRuntime::RememberSession(const std::string& session_id,
                                    const std::filesystem::path& root, bool offers_skill) {
    if (session_id.empty()) return;
    std::lock_guard<std::mutex> lock(roots_mu);
    session_roots[session_id] = root;
    session_offers_skill[session_id] = offers_skill;
    ++session_refs[session_id];
}

void MemoryRuntime::ForgetSession(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(roots_mu);
    // A resume reuses the id: its context is built (RememberSession) before
    // the old session's end -- delivered asynchronously -- arrives here, so
    // that end must not take what the new one just recorded. Each end
    // releases one recording; the last takes the state.
    const auto it = session_refs.find(session_id);
    if (it != session_refs.end() && --it->second > 0) return;
    session_refs.erase(session_id);
    session_roots.erase(session_id);
    session_offers_skill.erase(session_id);
}

bool MemoryRuntime::OffersSkill(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(roots_mu);
    const auto it = session_offers_skill.find(session_id);
    return it != session_offers_skill.end() && it->second;
}

const skills::SkillNames* MemoryRuntime::SkillNames() const {
    if (services == nullptr) return nullptr;
    return static_cast<const skills::SkillNames*>(
        services->Find(skills::kSkillNamesServiceName));
}

std::optional<std::filesystem::path> MemoryRuntime::RootOf(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(roots_mu);
    const auto it = session_roots.find(session_id);
    if (it == session_roots.end()) return std::nullopt;
    return it->second;
}

std::optional<std::string> OverBudget(const std::vector<Entry>& visible, const Entry& candidate,
                                      int budget_tokens) {
    std::vector<const Entry*> others;
    for (const auto& entry : visible) {
        const bool replaced = entry.name == candidate.name && entry.type == candidate.type &&
                              entry.scope == candidate.scope;
        if (!replaced) others.push_back(&entry);
    }
    int used = 0;
    for (const Entry* entry : others) used += CostTokens(*entry);
    const int cost = CostTokens(candidate);
    if (used + cost <= budget_tokens) return std::nullopt;

    const std::string how_cost =
        " (a pinned fact costs its whole body; any other entry costs its one description line)";
    if (cost > budget_tokens) {
        return "not saved: this entry alone costs " + std::to_string(cost) +
               " tokens, more than the whole memory budget of " + std::to_string(budget_tokens) +
               how_cost + ". Shorten it" +
               (candidate.pinned ? ", or save it unpinned" : std::string()) + ".";
    }
    std::stable_sort(others.begin(), others.end(), [](const Entry* a, const Entry* b) {
        return CostTokens(*a) > CostTokens(*b);
    });
    std::string out = "not saved: this entry costs " + std::to_string(cost) + " tokens and " +
                      std::to_string(std::max(0, budget_tokens - used)) + " of the memory budget's " +
                      std::to_string(budget_tokens) + " are free" + how_cost +
                      ". Saved entries, costliest first:\n";
    std::size_t listed = 0;
    for (const Entry* entry : others) {
        if (listed == kOverBudgetListed) {
            out += "(+" + std::to_string(others.size() - listed) + " smaller)\n";
            break;
        }
        out += "- " + entry->name + " (" + TypeName(entry->type) + ", " + ScopeName(entry->scope) +
               (entry->pinned ? ", pinned" : "") + "): " + std::to_string(CostTokens(*entry)) +
               " tokens\n";
        ++listed;
    }
    out += "Make room first -- memory_forget an entry that is outdated or no longer needed, "
           "save a shorter version under an existing name, or unpin a fact -- or tell the user "
           "the memory is full.";
    return out;
}

}  // namespace minimal::memory
