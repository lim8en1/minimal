#include "memory_runtime.hpp"

#include <algorithm>
#include <system_error>

#include "minimal/agent/session_support_service.hpp"
#include "minimal/common/utf8.hpp"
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

const skills::SkillNames* MemoryRuntime::SkillNames() const {
    if (services == nullptr) return nullptr;
    return static_cast<const skills::SkillNames*>(
        services->Find(skills::kSkillNamesServiceName));
}

std::optional<std::filesystem::path> MemoryRuntime::RootOf(const std::string& session_id) const {
    if (services == nullptr || session_id.empty()) return std::nullopt;
    auto* support = static_cast<agent::SessionSupportService*>(
        services->Find(agent::kSessionSupportServiceName));
    if (support == nullptr) return std::nullopt;
    // The open set only: the view addresses a session open in a tab, and a
    // live listing reads just those rows.
    agent::SessionListQuery open_only;
    open_only.live_only = true;
    for (const auto& session : support->ListSessions(open_only)) {
        if (session.session_id == session_id) return std::filesystem::path(session.project_root);
    }
    return std::nullopt;
}

std::optional<std::string> OverBudget(const std::vector<Entry>& visible, const Entry& candidate,
                                      int budget_tokens, const std::string& forget_tool) {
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
        // Folded: a hand-named file keeps its control bytes in the scan.
        out += "- " + common::TruncateCodePoints(common::FoldControls(entry->name), kMaxNameChars) +
               " (" + TypeName(entry->type) + ", " + ScopeName(entry->scope) +
               (entry->pinned ? ", pinned" : "") + "): " + std::to_string(CostTokens(*entry)) +
               " tokens\n";
        ++listed;
    }
    out += "Make room first -- forget an outdated or unneeded entry (" + forget_tool +
           ", if you have it), save a shorter version under an existing name, or unpin a fact "
           "-- or tell the user the memory is full.";
    return out;
}

}  // namespace minimal::memory
