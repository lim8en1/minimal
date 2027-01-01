// The "Memory" section of each session's context (the core
// context-contributor seam): every saved entry the session sees, pinned facts
// in full and the rest as one line each. The budget guarantees it all fits,
// so the model never has to search for what it might have saved -- recall is
// by construction, not by initiative. Past the section's byte cap (a budget
// over the cap, entries added by hand), whole entries that fit are shown and
// the rest counted.
//
// A prompt: reviewed with the memory tools' descriptions (memory_tools.cpp)
// and the skill tool's listing as one whole. Rendered once per session and
// frozen with the rest of the system context, so the prompt cache stays
// stable; entries saved during the session show from the next one.

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include "memory_runtime.hpp"
#include "memory_scopes.hpp"

namespace minimal::memory {
namespace {

class MemorySectionContributor final : public agent::ContextContributor {
public:
    explicit MemorySectionContributor(std::shared_ptr<MemoryRuntime> runtime)
        : runtime_(std::move(runtime)) {}

    std::optional<agent::ContextSection> Contribute(const agent::ContextRequest& request) override {
        const OfferedMemoryTools offered = OfferedFrom(request.tool_keys);
        // The preset's scopes, as its tools read them at each call.
        const ScopeRules& rules = ScopeRulesOf(request.preset_state);
        // Budgeted to the cap core applies, so the section ends on a whole
        // entry instead of core's mid-entry cut.
        std::string body = RenderMemorySection(*runtime_, request.project_root, offered,
                                               request.section_max_bytes, rules);
        if (body.empty()) return std::nullopt;
        return agent::ContextSection{"Memory", std::move(body), ""};
    }

private:
    std::shared_ptr<MemoryRuntime> runtime_;
};

}  // namespace

OfferedMemoryTools OfferedFrom(const std::vector<std::string>& tool_keys) {
    // A permission key is the tool's name, or "<plugin>.<name>" when another
    // plugin declares that name too.
    const auto offers = [&](std::string_view plugin, std::string_view name) {
        return std::any_of(tool_keys.begin(), tool_keys.end(), [&](const std::string& key) {
            return key == name || (key.size() == plugin.size() + 1 + name.size() &&
                                   key.starts_with(plugin) && key[plugin.size()] == '.' &&
                                   key.ends_with(name));
        });
    };
    return {.read = offers(kPluginName, kMemoryReadToolName),
            .save = offers(kPluginName, kMemorySaveToolName),
            .skill = offers(kSkillsPluginName, kSkillToolName)};
}

namespace {

// One entry as the section shows it, in the order the section lists them:
// pinned facts, then fact lines, then saved skills.
struct Piece {
    enum class Kind { kPinned, kFact, kSkill } kind;
    std::string text;
    bool global = false;
};

// The sentences above the lists: each one describes what is listed below,
// and names a tool only when the session has it.
std::string Preamble(const std::vector<Piece>& shown, const OfferedMemoryTools& offered) {
    bool pinned = false, facts = false, skills = false, any_global = false;
    for (const auto& piece : shown) {
        pinned = pinned || piece.kind == Piece::Kind::kPinned;
        facts = facts || piece.kind == Piece::Kind::kFact;
        skills = skills || piece.kind == Piece::Kind::kSkill;
        // Facts and skills alike carry the (global) mark the legend explains.
        any_global = any_global || piece.global;
    }
    const bool any_facts = pinned || facts;
    std::string out = !any_facts ? "Skills saved in earlier sessions."
                      : !skills  ? "Facts saved in earlier sessions."
                                 : "Facts and skills saved in earlier sessions.";
    // No rule for pins when none is pinned, no summary line when every fact
    // is pinned.
    if (pinned) out += " Pinned facts are standing rules: follow them unless the user says otherwise.";
    if (facts) {
        out += !pinned ? " Each fact is shown as its one-line description"
                       : " Every other fact is shown as its one-line description";
        out += offered.read ? "; when one bears on what you are doing and you need its details, "
                              "read the full text with memory_read."
                            : ".";
    }
    // Whether a saved skill may load is the skills plugin's rule, not
    // memory's: its list carries the ones this session may load.
    if (skills) {
        out += " The skill tool's list describes the saved skills this session may load; load "
               "one when its description fits the task.";
    }
    if (any_global) out += " (global) marks an entry saved for every project.";
    out += "\n";
    return out;
}

// The lists, in Piece order; a list's label comes with its first member.
std::string Lists(const std::vector<Piece>& shown) {
    std::string out;
    std::optional<Piece::Kind> open;
    for (const auto& piece : shown) {
        if (open != piece.kind) {
            if (open == Piece::Kind::kSkill) out += "\n";
            out += piece.kind == Piece::Kind::kPinned ? "\nPinned facts:\n"
                   : piece.kind == Piece::Kind::kFact ? "\nFacts:\n"
                                                      : "\nSaved skills: ";
            open = piece.kind;
        } else if (piece.kind == Piece::Kind::kSkill) {
            out += ", ";
        }
        out += piece.text;
    }
    if (open == Piece::Kind::kSkill) out += "\n";
    return out;
}

// For each scope this session does not write, when it saves to the other:
// that nothing new goes there, and that the scope's listed entries are
// read-only. Asked to remember something "for every project", the model
// otherwise reaches for the scope it does not have.
std::string ReadOnlyNote(const std::vector<Entry>& shown, const ScopeRules& rules) {
    std::string out;
    for (const Scope scope : {Scope::kGlobal, Scope::kProject}) {
        if (rules.Writes(scope)) continue;
        const bool global = scope == Scope::kGlobal;
        const bool listed = std::any_of(shown.begin(), shown.end(),
                                        [scope](const Entry& e) { return e.scope == scope; });
        const char* where = global ? "for every project" : "for this project";
        if (!listed) {
            out += std::string("Nothing can be saved ") + where + " in this session.\n";
            continue;
        }
        out += std::string(global ? "Entries marked (global)"
                                  : "This project's entries (those not marked (global))") +
               " are read-only in this session, and nothing new can be saved " + where + ".\n";
    }
    return out;
}

std::string NotShown(std::size_t count, bool any_shown) {
    return std::to_string(count) + (any_shown ? " more" : "") +
           (count == 1 ? " entry not shown.\n" : " entries not shown.\n");
}

}  // namespace

std::string RenderMemorySection(MemoryRuntime& runtime, const std::filesystem::path& session_root,
                                const OfferedMemoryTools& offered, std::int64_t max_bytes,
                                const ScopeRules& rules) {
    const Locations where = runtime.LocationsFor(session_root);
    // Global hidden and the project's memory out of reach: nothing is shown
    // and nothing can be saved, yet the tools are offered for the project
    // scope. Said plainly, so the model tells the user instead of trying.
    if (!rules.Reads(Scope::kGlobal) && rules.Reads(Scope::kProject) &&
        (where.project_root.empty() || !where.project_trusted)) {
        if (!offered.read && !offered.save) return {};
        if (where.project_root.empty()) {
            return "No saved memory is available in this session: it has no project to keep "
                   "entries in.\n";
        }
        const std::size_t count = CountProjectEntries(where.project_root);
        // Saving is spoken of only where trust is all that stands in its way.
        return "No saved memory is available in this session: this project is not trusted, so " +
               (count == 0 ? std::string("its memory is not loaded")
                           : "its " + std::to_string(count) +
                                 (count == 1 ? " saved fact is" : " saved facts are") +
                                 " not loaded") +
               (rules.Writes(Scope::kProject) ? " and nothing can be saved to it" : "") +
               ". The user can run /trust-directory to change that.\n";
    }
    std::size_t not_loaded = 0;
    std::vector<Entry> entries = ScanVisible(where, rules, &not_loaded);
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
    if (!where.project_root.empty() && !where.project_trusted && rules.Reads(Scope::kProject)) {
        if (const std::size_t count = CountProjectEntries(where.project_root)) {
            untrusted = "This project has " + std::to_string(count) +
                        (count == 1 ? " saved fact that is" : " saved facts that are") +
                        " not loaded because the project is not trusted; the user can run "
                        "/trust-directory to load them.\n";
        }
    }
    // Entries past the scan's cap were never read: the budget and the lists
    // leave them out, and this says so.
    if (not_loaded > 0) {
        untrusted += std::to_string(not_loaded) +
                     (not_loaded == 1 ? " more saved entry is" : " more saved entries are") +
                     " not loaded: there are too many to read.\n";
    }
    if (entries.empty()) return untrusted;

    std::vector<Piece> pieces;
    pieces.reserve(entries.size());
    const auto collect = [&](Piece::Kind kind) {
        for (const auto& entry : entries) {
            const bool global = entry.scope == Scope::kGlobal;
            const Piece::Kind of = entry.type == EntryType::kSkill ? Piece::Kind::kSkill
                                   : entry.pinned                  ? Piece::Kind::kPinned
                                                                   : Piece::Kind::kFact;
            if (of != kind) continue;
            // A skill is marked like a fact: memory_read and memory_forget
            // take the entry's scope, and the section is where the model
            // reads it.
            pieces.push_back({kind,
                              kind == Piece::Kind::kSkill
                                  ? entry.name + (global ? " (global)" : "")
                                  : kind == Piece::Kind::kPinned ? RenderPinned(entry)
                                                                 : RenderLine(entry),
                              global});
        }
    };
    collect(Piece::Kind::kPinned);
    collect(Piece::Kind::kFact);
    collect(Piece::Kind::kSkill);

    std::string status;
    if (offered.save) {
        const int budget = runtime.Settings()->budget_tokens;
        status = "Budget: " + std::to_string(used) + " of " + std::to_string(budget) +
                 " tokens used";
        status += used > budget ? " -- over budget: a save fails until entries are forgotten, "
                                  "shortened or unpinned.\n"
                                : ".\n";
        // A scope not written: saving "there" is not an option the model
        // has, and the entries it shows are not the model's to change.
        status += ReadOnlyNote(entries, rules);
    }
    status += untrusted;

    // Over the section's byte cap, whole entries that fit and a count of the
    // rest: core would otherwise cut the section mid-entry. In list order,
    // stopping at the first that does not fit, so a pinned rule is never
    // dropped for a shorter line after it. The preamble of the whole set
    // bounds the shown subset's (its sentences only drop out).
    std::string out = Preamble(pieces, offered) + status + Lists(pieces);
    if (max_bytes <= 0 || out.size() <= static_cast<std::size_t>(max_bytes)) return out;

    const std::size_t cap = static_cast<std::size_t>(max_bytes);
    std::size_t size = Preamble(pieces, offered).size() + status.size() +
                       1 + NotShown(pieces.size(), true).size();
    std::vector<Piece> shown;
    for (const auto& piece : pieces) {
        const bool opens = shown.empty() || shown.back().kind != piece.kind;
        std::size_t add = piece.text.size();
        if (opens) {
            add += piece.kind == Piece::Kind::kPinned ? std::string_view("\nPinned facts:\n").size()
                   : piece.kind == Piece::Kind::kFact ? std::string_view("\nFacts:\n").size()
                                                      : std::string_view("\nSaved skills: \n").size();
        } else if (piece.kind == Piece::Kind::kSkill) {
            add += 2;  // ", "
        }
        if (size + add > cap) break;
        size += add;
        shown.push_back(piece);
    }
    const std::size_t hidden = pieces.size() - shown.size();
    // None fits: what the entries are and how to read them still does, if
    // it can; else the count alone (core's cap guards past that).
    if (shown.empty()) {
        std::string bare = Preamble(pieces, offered) + status + NotShown(hidden, false);
        return bare.size() <= cap ? bare : status + NotShown(hidden, false);
    }
    return Preamble(shown, offered) + status + Lists(shown) + "\n" + NotShown(hidden, true);
}

std::shared_ptr<agent::ContextContributor> MakeMemorySectionContributor(
    std::shared_ptr<MemoryRuntime> runtime) {
    return std::make_shared<MemorySectionContributor>(std::move(runtime));
}

}  // namespace minimal::memory
