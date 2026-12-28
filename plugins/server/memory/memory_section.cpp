// The "Memory" section of each session's context (the core
// context-contributor seam): every saved entry the session sees, pinned facts
// in full and the rest as one line each. The budget guarantees it all fits,
// so the model never has to search for what it might have saved -- recall is
// by construction, not by initiative.
//
// A prompt: reviewed with the memory tools' descriptions (memory_tools.cpp)
// and the skill tool's listing as one whole. Rendered once per session and
// frozen with the rest of the system context, so the prompt cache stays
// stable; entries saved during the session show from the next one.

#include <algorithm>
#include <string_view>

#include "memory_runtime.hpp"

namespace minimal::memory {
namespace {

class MemorySectionContributor final : public agent::ContextContributor {
public:
    explicit MemorySectionContributor(std::shared_ptr<MemoryRuntime> runtime)
        : runtime_(std::move(runtime)) {}

    std::optional<agent::ContextSection> Contribute(const agent::ContextRequest& request) override {
        const OfferedMemoryTools offered = OfferedFrom(request.tool_keys);
        runtime_->RememberSession(request.session_id, request.project_root, offered.skill);
        std::string body = RenderMemorySection(*runtime_, request.project_root, offered);
        if (body.empty()) return std::nullopt;
        return agent::ContextSection{"Memory", std::move(body), ""};
    }

private:
    std::shared_ptr<MemoryRuntime> runtime_;
};

class SessionRootObserver final : public agent::SessionObserver {
public:
    explicit SessionRootObserver(std::shared_ptr<MemoryRuntime> runtime)
        : runtime_(std::move(runtime)) {}
    void OnSessionEnded(const agent::SessionInfo& info) override {
        runtime_->ForgetSession(info.session_id);
    }

private:
    std::shared_ptr<MemoryRuntime> runtime_;
};

}  // namespace

OfferedMemoryTools OfferedFrom(const std::vector<std::string>& tool_keys) {
    const auto offers = [&](std::string_view key) {
        return std::find(tool_keys.begin(), tool_keys.end(), key) != tool_keys.end();
    };
    return {.read = offers(kMemoryReadToolName),
            .save = offers(kMemorySaveToolName),
            .skill = offers(kSkillToolName)};
}

std::string RenderMemorySection(MemoryRuntime& runtime, const std::filesystem::path& session_root,
                                const OfferedMemoryTools& offered) {
    const Locations where = runtime.LocationsFor(session_root);
    std::vector<Entry> entries = ScanVisible(where);
    entries.erase(std::remove_if(entries.begin(), entries.end(),
                                 [](const Entry& e) { return !e.error.empty(); }),
                  entries.end());
    // Over everything saved, skills included, whatever this session lists:
    // the budget is what memory_save enforces.
    const int used = TotalTokens(entries);
    // A saved skill is only loadable through the skill tool: without it the
    // name is noise the model can do nothing with.
    if (!offered.skill) {
        std::erase_if(entries, [](const Entry& e) { return e.type == EntryType::kSkill; });
    }

    std::string untrusted;
    if (!where.project_root.empty() && !where.project_trusted) {
        if (const std::size_t count = CountProjectEntries(where.project_root)) {
            untrusted = "This project has " + std::to_string(count) +
                        (count == 1 ? " saved entry that is" : " saved entries that are") +
                        " not loaded because the project is not trusted; the user can run "
                        "/trust-directory to load them.\n";
        }
    }
    if (entries.empty()) return untrusted;

    std::string pinned;
    std::string facts;
    std::string skills;
    bool any_global = false;
    for (const auto& entry : entries) {
        if (entry.type == EntryType::kSkill) {
            // Marked like a fact: memory_read and memory_forget take the
            // entry's scope, and the section is where the model reads it.
            skills += (skills.empty() ? "" : ", ") + entry.name +
                      (entry.scope == Scope::kGlobal ? " (global)" : "");
            any_global = any_global || entry.scope == Scope::kGlobal;
            continue;
        }
        // Facts and skills alike carry the (global) mark the legend explains.
        any_global = any_global || entry.scope == Scope::kGlobal;
        if (entry.pinned) {
            pinned += RenderPinned(entry);
        } else {
            facts += RenderLine(entry);
        }
    }

    // Each sentence that names a tool is there only when the session has it.
    const bool any_facts = !pinned.empty() || !facts.empty();
    std::string out = !any_facts           ? "Skills saved in earlier sessions."
                      : skills.empty()     ? "Facts saved in earlier sessions."
                                           : "Facts and skills saved in earlier sessions.";
    if (any_facts) {
        out += " Pinned facts are standing rules: follow them. Every other fact is shown as its "
               "one-line summary";
        out += offered.read ? "; when one bears on what you are doing and you need its details, "
                              "read the full text with memory_read."
                            : ".";
    }
    // Whether a saved skill may load is the skills plugin's rule, not
    // memory's: its list carries the ones this session may load.
    if (!skills.empty()) {
        out += " The skill tool's list describes the saved skills this session may load; load "
               "one when its description fits the task.";
    }
    if (any_global) out += " (global) marks an entry saved for every project.";
    out += "\n";
    if (offered.save) {
        const int budget = runtime.Settings()->budget_tokens;
        out += "Budget: " + std::to_string(used) + " of " + std::to_string(budget) + " tokens used";
        out += used > budget ? " -- over budget: saving fails until entries are forgotten.\n"
                             : ".\n";
    }
    out += untrusted;
    if (!pinned.empty()) out += "\nPinned facts:\n" + pinned;
    if (!facts.empty()) out += "\nFacts:\n" + facts;
    if (!skills.empty()) {
        out += "\nSaved skills: " + skills + "\n";
    }
    return out;
}

std::shared_ptr<agent::ContextContributor> MakeMemorySectionContributor(
    std::shared_ptr<MemoryRuntime> runtime) {
    return std::make_shared<MemorySectionContributor>(std::move(runtime));
}

std::shared_ptr<agent::SessionObserver> MakeSessionRootObserver(
    std::shared_ptr<MemoryRuntime> runtime) {
    return std::make_shared<SessionRootObserver>(std::move(runtime));
}

}  // namespace minimal::memory
