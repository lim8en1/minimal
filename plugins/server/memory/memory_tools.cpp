// memory_save, memory_read and memory_forget.
//
// The descriptions are prompts: they were written against the
// prompt-writing checklist (goal: later sessions act on what was saved
// without being asked; a saved entry is worth its place in the budget), and
// are reviewed as a whole with the Memory section (memory_section.cpp) and
// the skill tool's listing. Change one, re-read the others.

#include <algorithm>
#include <optional>
#include <string>
#include <system_error>

#include "memory_runtime.hpp"
#include "memory_scopes.hpp"
#include "minimal/ext/skills/skill_names.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/tools/tool.hpp"
#include "policy.hpp"

namespace minimal::memory {
namespace {

std::string Dump(const nlohmann::json& j) {
    return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}
tools::ToolResult Ok(const nlohmann::json& body) { return {false, Dump(body)}; }
tools::ToolResult Error(std::string message) { return {true, std::move(message)}; }

std::string StringField(const nlohmann::json& input, const char* key) {
    const auto it = input.find(key);
    return it != input.end() && it->is_string() ? it->get<std::string>() : std::string();
}

// `pinned` as given: required, so absent, null or a non-boolean is nullopt.
// Never json::value("pinned", false), which throws type_error on a
// non-boolean: a gated save is disclosed before execute validates it, so the
// throw replaced the tool's own error with a generic "tool failed".
std::optional<bool> PinnedField(const nlohmann::json& input) {
    const auto it = input.find("pinned");
    if (it == input.end() || !it->is_boolean()) return std::nullopt;
    return it->get<bool>();
}

bool ValidName(const std::string& name) {
    if (name.empty() || name.size() > kMaxNameChars) return false;
    if (name.front() == '-' || name.back() == '-') return false;
    char previous = 0;
    for (const char c : name) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
        if (!ok || (c == '-' && previous == '-')) return false;
        previous = c;
    }
    return true;
}

std::string OneLine(std::string_view text) {
    std::string out;
    bool space = false;
    // Every control character (an ESC, a C1 CSI) reads as a space first:
    // the line reaches a terminal as well as the model.
    for (const char c : common::FoldControls(text)) {
        if (c == ' ') {
            space = !out.empty();
            continue;
        }
        if (space) out += ' ';
        space = false;
        out += c;
    }
    return out;
}

// A name as a result echoes it: a scanned one keeps a hand-named file's
// control bytes (the entry is flagged, not renamed), a requested one is the
// model's words.
std::string ShownName(std::string_view name) {
    return common::TruncateCodePoints(OneLine(name), kMaxNameChars);
}

nlohmann::json Budget(const std::vector<Entry>& visible, int total) {
    return {{"used", TotalTokens(visible)}, {"total", total}};
}

// Capped like OverBudget's listing: hand-added entries are not bounded by
// the budget, and the error is for finding a name, not an inventory.
std::string NamesOf(const std::vector<Entry>& entries) {
    if (entries.empty()) return "nothing is saved";
    std::string out = "saved entries: ";
    const std::size_t listed = std::min(entries.size(), kOverBudgetListed);
    for (std::size_t i = 0; i < listed; ++i) out += (i ? ", " : "") + ShownName(entries[i].name);
    if (listed < entries.size()) out += " (+" + std::to_string(entries.size() - listed) + " more)";
    return out;
}

// The one entry `input` names, or the error saying why there is none. A name
// is unique within what memory_save writes, yet a global and a project entry
// can still share one (the global saved while another project was bound, or
// a hand edit): matching by name alone read -- or DELETED -- whichever the
// scan listed first. So name, scope and type are all required, and together
// they name one file.
struct Picked {
    std::size_t index = 0;
    std::string error;  // empty: `index` is the entry
};

// The scopes a call may name, as an error lists them.
std::string ScopeChoices(const std::vector<std::string>& scopes) {
    std::string out;
    for (std::size_t i = 0; i < scopes.size(); ++i) {
        out += (i == 0 ? "\"" : " or \"") + scopes[i] + "\"";
    }
    return out;
}

// `scopes`: the ones this tool may use in the session (ScopesWhere).
Picked PickNamed(const std::vector<Entry>& visible, const nlohmann::json& input,
                 const std::vector<std::string>& scopes) {
    const std::string name = StringField(input, "name");
    const std::string scope = StringField(input, "scope");
    const std::string type = StringField(input, "type");
    // "is required" for a field the call left out, "must be" for one it got
    // wrong.
    const auto lead = [&](const char* field) {
        return std::string(field) + (input.contains(field) ? " must be " : " is required: ");
    };
    if (name.empty()) return {0, lead("name") + "the entry's name as the Memory section lists it"};
    if (scope != "project" && scope != "global") {
        return {0, lead("scope") +
                       (scopes.size() > 1
                            ? std::string("\"project\", or \"global\" for an entry marked (global)")
                            : ScopeChoices(scopes))};
    }
    if (type != "fact" && type != "skill") return {0, lead("type") + "\"fact\" or \"skill\""};
    for (std::size_t i = 0; i < visible.size(); ++i) {
        const Entry& e = visible[i];
        if (e.name == name && scope == ScopeName(e.scope) && type == TypeName(e.type)) {
            return {i, {}};
        }
    }
    const std::string shown = ShownName(name);
    std::string others;
    for (const auto& e : visible) {
        if (e.name != name) continue;
        others += std::string(others.empty() ? "" : ", ") + TypeName(e.type) + " (" +
                  ScopeName(e.scope) + ")";
    }
    if (!others.empty()) {
        return {0, "no " + type + " named \"" + shown + "\" in scope " + scope +
                       "; that name is a " + others};
    }
    return {0, "no saved entry named \"" + shown + "\"; " + NamesOf(visible)};
}

// The scopes one tool may use under a preset's rules, in enum order.
std::vector<std::string> ScopesWhere(const ScopeRules& rules, bool write) {
    std::vector<std::string> out;
    for (const Scope scope : {Scope::kProject, Scope::kGlobal}) {
        if (write ? rules.Writes(scope) : rules.Reads(scope)) out.emplace_back(ScopeName(scope));
    }
    return out;
}

// memory_save's `scope` description for the scopes it may write.
std::string SaveScopeDoc(const std::vector<std::string>& scopes) {
    // Without a rule and a default, "everywhere" read as the safe choice and
    // project facts leaked into every other project.
    if (scopes.size() > 1) {
        return "project: anything about or depending on the current project -- its content, "
               "conventions, commands, decisions, people. global: only what holds wherever "
               "the user works -- their own preferences, facts about them, know-how not tied "
               "to any one project. If it names or depends on this project, it is project. "
               "When unsure, project.";
    }
    // One scope left: the rule still holds for what goes in it, so an entry
    // about this project never lands in every other one.
    if (scopes.front() == "global") {
        return "global: the only scope this session saves to; every project's sessions see "
               "it. Save only what holds wherever the user works -- their own preferences, "
               "facts about them, know-how not tied to any one project -- never anything that "
               "names or depends on this project.";
    }
    return "project: the only scope this session saves to; this project's sessions see it.";
}

// memory_read / memory_forget's input: the three fields that name one entry,
// `scope` limited to `scopes`. With one scope left the description says
// which entries that leaves, in the section's own terms.
nlohmann::json NamedEntrySchema(const std::vector<std::string>& scopes) {
    const std::string scope_doc =
        scopes.size() > 1 ? "global for an entry the Memory section marks (global), project "
                            "otherwise"
        : scopes.front() == "global"
            ? "global: only entries the Memory section marks (global) are available to this tool"
            : "project: only entries the Memory section does not mark (global) are available to "
              "this tool";
    return {{"type", "object"},
            {"properties",
             {{"name",
               {{"type", "string"}, {"description", "The entry's name as the Memory section lists it"}}},
              {"scope", {{"type", "string"}, {"enum", scopes}, {"description", scope_doc}}},
              {"type",
               {{"type", "string"},
                {"enum", {"fact", "skill"}},
                {"description", "skill for an entry the Memory section lists under skills, fact "
                                "otherwise"}}}}},
            {"required", {"name", "scope", "type"}},
            {"additionalProperties", false}};
}

// The refusal for a call naming a scope the session's preset does not let
// this tool use: the schema already leaves it out, so this is a cached
// schema or a direct call. nullopt when the scope is allowed, or is not a
// scope at all (the field's own check answers that).
std::optional<std::string> ScopeRefused(const std::string& scope, const ScopeRules& rules,
                                        bool write) {
    if (scope != "project" && scope != "global") return std::nullopt;
    const Scope asked = scope == "global" ? Scope::kGlobal : Scope::kProject;
    if (write ? rules.Writes(asked) : rules.Reads(asked)) return std::nullopt;
    // Never empty here: the caller refuses a tool with no scope first.
    const auto allowed = ScopesWhere(rules, write);
    return "scope \"" + scope + "\" is not available to this tool in this session; use " +
           ScopeChoices(allowed);
}

// The session's rules: the scopes the preset bound (ToolContext::
// preset_state). Malformed options failed the preset's resolve.
const ScopeRules& RulesOf(const tools::ToolContext& ctx) {
    return ScopeRulesOf(ctx.preset_state);
}
// A tool no scope is left for is not offered; a direct call is refused here.
constexpr const char* kNoScope = "this tool is not available in this session";

// The refusal for a name that is taken where the session cannot say by
// what: it names no scope and no file.
std::string NameTaken(const Entry& entry) {
    return std::string("a ") + TypeName(entry.type) + " named " + entry.name +
           " already exists and was not saved to memory: choose another name";
}

// Whether `entry`'s file is also a file of a scope this session may not
// write: the two scopes' directories can be one (the config directory is the
// project's .minimal/, or links to it), and then the project's file IS the
// global one. Scanned as one scope's, it would pass for that scope's own, to
// replace or delete. By directory, which a save's rename and a delete act
// in: a link to another scope's file is a file of its own there.
bool SharedWithUnwritableScope(const Entry& entry, const Locations& where,
                               const ScopeRules& rules) {
    const Scope other = entry.scope == Scope::kGlobal ? Scope::kProject : Scope::kGlobal;
    if (other == Scope::kProject && where.project_root.empty()) return false;
    // A scope the session writes lists its entries too, and the scan's
    // refusal names them: nothing there is hidden.
    if (rules.Writes(other) && (other == Scope::kGlobal || where.project_trusted)) return false;
    // By the file's own name: a scanned entry's `name` is folded for
    // display.
    const std::filesystem::path theirs =
        entry.type == EntryType::kFact
            ? FactsDir(other, where) / entry.path.filename()
            : SkillsDir(other, where) / entry.path.parent_path().filename() / "SKILL.md";
    std::error_code ec;
    if (!std::filesystem::exists(theirs, ec) || ec) return false;
    const auto mine_dir = std::filesystem::weakly_canonical(entry.path.parent_path(), ec);
    if (ec) return false;
    const auto their_dir = std::filesystem::weakly_canonical(theirs.parent_path(), ec);
    return !ec && mine_dir == their_dir;
}

// Why `entry`, a skill, may not be saved under its name: a skill already
// declared there as the session sees it -- a curated one in any root or
// scope the skills plugin reads (a project skill shadows a global one, so a
// learned one would take a curated one's place and its access rule), or a
// directory of that name memory does not own. A learned skill in a scope the
// preset does not read is no declaration of the session's (the skills
// plugin answers for `preset_states`): a refusal for it would say what lies
// there. nullopt when the name is free, or names the very learned skill
// being replaced.
std::optional<std::string> SkillNameTaken(const MemoryRuntime& rt, const Entry& entry,
                                          bool replaced,
                                          const std::filesystem::path& session_root,
                                          const config::PresetStates* preset_states) {
    const std::string taken = NameTaken(entry);
    std::error_code ec;
    // The skill's directory, not only its SKILL.md: a directory of that name
    // without one (supporting files left behind) is not memory's to write
    // into either.
    if (!replaced && (std::filesystem::exists(entry.path, ec) ||
                      std::filesystem::exists(entry.path.parent_path(), ec))) {
        return taken;
    }
    const skills::SkillNames* names = rt.SkillNames();
    if (names == nullptr) return std::nullopt;
    // The session's own root: the skills plugin walks up from it, and
    // applies project trust itself.
    const auto found = names->Find(session_root, entry.name, preset_states);
    if (!found) return std::nullopt;
    if (replaced && std::filesystem::equivalent(*found, entry.path, ec)) return std::nullopt;
    return taken;
}

// --- memory_save -----------------------------------------------------------------

// A field of a call as an approval prompt shows it, before the call is
// validated: on one line, no control characters, no longer than a name may be.
std::string DisclosedWord(const nlohmann::json& input, const char* key) {
    return common::TruncateCodePoints(OneLine(StringField(input, key)), kMaxNameChars);
}

class MemorySaveTool final : public tools::Tool {
public:
    explicit MemorySaveTool(std::shared_ptr<MemoryRuntime> runtime) : runtime_(std::move(runtime)) {
        spec_.name = kMemorySaveToolName;
        // The default rules: every scope. A preset that narrows them gets
        // its own definition (MakeScopedDefinitionBuilder).
        spec_.definition = MemorySaveDefinition(ScopeRules{});
    }

    const tools::ToolSpec& spec() const override { return spec_; }

    // The prompt shows what would be remembered, not a JSON blob.
    tools::PermissionDisclosure Disclose(const nlohmann::json& input,
                                         const tools::ToolContext& ctx) const override {
        (void)ctx;
        tools::PermissionDisclosure disclosure;
        // Before validation: the model's words, each one bounded line for a
        // terminal.
        disclosure.summary = "remember " + DisclosedWord(input, "type") + " " +
                             DisclosedWord(input, "name") + " (" + DisclosedWord(input, "scope") +
                             (PinnedField(input).value_or(false) ? ", pinned" : "") +
                             "): " +
                             common::TruncateCodePoints(OneLine(StringField(input, "description")),
                                                        kMaxDescriptionChars);
        disclosure.complete = true;
        // The text that will be saved -- a pinned fact's becomes a standing
        // rule in every later session: approving it blind approves anything.
        // Bounded like the body execute accepts: a longer one is refused.
        const auto max_body = static_cast<std::size_t>(runtime_->Settings()->max_body_bytes);
        disclosure.preview = common::FoldControls(
            common::TruncateUtf8Bytes(StringField(input, "body"), max_body),
            /*keep_newlines=*/true);
        return disclosure;
    }

    tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        auto& rt = *runtime_;
        const auto settings = rt.Settings();
        Entry entry;
        const std::string type = StringField(input, "type");
        if (type != "fact" && type != "skill") return Error("type must be \"fact\" or \"skill\"");
        entry.type = type == "skill" ? EntryType::kSkill : EntryType::kFact;
        const ScopeRules* rules = &RulesOf(ctx);
        if (!rules->WritesAny()) return Error(kNoScope);
        const std::string scope = StringField(input, "scope");
        if (scope != "project" && scope != "global") {
            return Error("scope must be " + ScopeChoices(ScopesWhere(*rules, /*write=*/true)));
        }
        if (auto refused = ScopeRefused(scope, *rules, /*write=*/true)) return Error(*refused);
        entry.scope = scope == "global" ? Scope::kGlobal : Scope::kProject;
        // Where a project save cannot go, global is the way out only where
        // this session may save there.
        const bool global_ok = rules->Writes(Scope::kGlobal);

        entry.name = StringField(input, "name");
        if (!ValidName(entry.name)) {
            return Error("name must be lowercase letters and digits in words joined by single "
                         "hyphens (e.g. deploy-staging), at most " +
                         std::to_string(kMaxNameChars) + " characters");
        }
        entry.description = OneLine(StringField(input, "description"));
        if (entry.description.empty()) return Error("description is empty");
        if (common::CountCodePoints(entry.description) > kMaxDescriptionChars) {
            return Error("description is longer than " + std::to_string(kMaxDescriptionChars) +
                         " characters -- one line; details belong in the body");
        }
        entry.body = StringField(input, "body");
        if (OneLine(entry.body).empty()) return Error("body is empty");
        if (entry.body.size() > static_cast<std::size_t>(settings->max_body_bytes)) {
            return Error("body is longer than " + std::to_string(settings->max_body_bytes) +
                         " bytes -- keep the durable point, or split it into entries");
        }
        const auto pinned = PinnedField(input);
        if (!pinned) return Error("pinned is required: true or false (false for a skill)");
        entry.pinned = *pinned;
        if (entry.pinned && entry.type == EntryType::kSkill) {
            return Error("pinned applies to facts only; a skill is loaded when needed");
        }

        const Locations where = rt.LocationsFor(ctx.project_root);
        if (entry.scope == Scope::kProject) {
            if (where.project_root.empty()) {
                return Error(global_ok
                                 ? "no project is bound to this session; use scope \"global\""
                                 : "no project is bound to this session, so nothing can be saved");
            }
            if (!where.project_trusted) {
                return Error(std::string("this project is not trusted, so its memory is not "
                                         "loaded and nothing can be saved to it. Ask the user "
                                         "to run /trust-directory") +
                             (global_ok ? ", or save it with scope \"global\" if it holds "
                                          "beyond this project"
                                        : ""));
            }
        }
        entry.path = entry.type == EntryType::kFact
                         ? FactsDir(entry.scope, where) / (entry.name + ".md")
                         : SkillsDir(entry.scope, where) / entry.name / "SKILL.md";
        if (entry.scope == Scope::kProject &&
            !InsideProject(entry.path.parent_path(), where.project_root)) {
            return Error(std::string("not saved: this project's memory directory is a link to "
                                     "a place outside the project. Tell the user") +
                         (global_ok ? ", or save it with scope \"global\"" : ""));
        }

        std::lock_guard<std::mutex> lock(rt.write_mu);
        const std::vector<Entry> visible = ScanVisible(where, *rules);
        bool replaced = false;
        for (const auto& existing : visible) {
            if (existing.name != entry.name) continue;
            if (existing.type == entry.type && existing.scope == entry.scope) {
                replaced = true;
                continue;
            }
            // Forgetting it is a way out only where this session may.
            return Error("the name " + entry.name + " is taken by a " + TypeName(existing.type) +
                         " (" + ScopeName(existing.scope) + "): choose another name" +
                         (rules->Writes(existing.scope)
                              ? ", or forget that entry first" +
                                    ctx.ResolveToolReferences(
                                        " ({tool:memory_forget}, if you have it)")
                              : std::string()));
        }
        // In words that say nothing of the other scope: one the preset does
        // not read must not learn of its file from the refusal.
        if (SharedWithUnwritableScope(entry, where, *rules)) return Error(NameTaken(entry));
        if (entry.type == EntryType::kSkill) {
            if (auto taken =
                    SkillNameTaken(rt, entry, replaced, ctx.project_root, ctx.preset_states)) {
                return Error(*taken);
            }
        }
        // Anything but a loaded entry replaced, in a folder a scan reads only
        // in part, is one more than loads: the scan keeps the first names, so
        // the new one stays out or pushes a loaded one out. The folder's
        // count takes in what memory does not own (a curated skill), so the
        // way out is worded for that.
        if (!replaced && FolderFull(entry.type, entry.scope, where)) {
            return Error(std::string("not saved: this scope's ") + TypeName(entry.type) +
                         " folder already holds as many entries as a session reads (" +
                         std::to_string(kMaxEntriesScanned) +
                         "), so a new one would not load or would push a loaded one out. "
                         "Forget a saved one first" +
                         ctx.ResolveToolReferences(" ({tool:memory_forget}, if you have it)") +
                         ", or tell the user");
        }
        if (auto over = OverBudget(visible, entry, settings->budget_tokens,
                                   ctx.ResolveToolReferences("{tool:memory_forget}"))) {
            return Error(*over);
        }

        std::string error;
        if (!WriteEntry(entry, error)) return Error("memory_save: " + error);

        std::vector<Entry> after = visible;
        after.erase(std::remove_if(after.begin(), after.end(),
                                   [&](const Entry& e) {
                                       return e.name == entry.name && e.type == entry.type &&
                                              e.scope == entry.scope;
                                   }),
                    after.end());
        after.push_back(entry);
        nlohmann::json result{{"saved", entry.name},
                              {"type", TypeName(entry.type)},
                              {"scope", ScopeName(entry.scope)},
                              {"tokens", CostTokens(entry)},
                              {"budget", Budget(after, settings->budget_tokens)}};
        if (replaced) result["replaced"] = true;
        if (entry.type == EntryType::kSkill) {
            // The skill tool's listing is fixed when the session starts.
            // Worded for a session without that tool too: which tools a
            // session has is known only when its context is built, and
            // keeping that per session is state an unnoticed end leaks.
            result["note"] = ctx.ResolveToolReferences(
                "if the {tool:skill} tool is among your tools, it can load it now where this "
                "session's rules allow saved skills; it appears in the skill list from the next "
                "session");
        }
        return Ok(result);
    }

private:
    std::shared_ptr<MemoryRuntime> runtime_;
    tools::ToolSpec spec_;
};

// --- memory_read -----------------------------------------------------------------

class MemoryReadTool final : public tools::Tool {
public:
    explicit MemoryReadTool(std::shared_ptr<MemoryRuntime> runtime) : runtime_(std::move(runtime)) {
        spec_.name = kMemoryReadToolName;
        spec_.definition = MemoryReadDefinition(ScopeRules{});
    }

    const tools::ToolSpec& spec() const override { return spec_; }

    tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        const std::string name = StringField(input, "name");
        const ScopeRules* rules = &RulesOf(ctx);
        if (!rules->ReadsAny()) return Error(kNoScope);
        if (auto refused = ScopeRefused(StringField(input, "scope"), *rules, /*write=*/false)) {
            return Error(*refused);
        }
        const auto visible = ScanVisible(runtime_->LocationsFor(ctx.project_root), *rules);
        const Picked picked = PickNamed(visible, input, ScopesWhere(*rules, /*write=*/false));
        if (!picked.error.empty()) return Error(picked.error);
        const Entry* entry = &visible[picked.index];
        if (!entry->error.empty()) {
            return Error("the entry " + ShownName(name) + " cannot be read: " + entry->error);
        }
        const auto body = ReadBody(*entry);
        if (!body) return Error("the entry " + ShownName(name) + " cannot be read");
        nlohmann::json result{{"name", entry->name},
                              {"type", TypeName(entry->type)},
                              {"scope", ScopeName(entry->scope)},
                              {"description", entry->description},
                              {"body", *body}};
        if (entry->pinned) result["pinned"] = true;
        return Ok(result);
    }

private:
    std::shared_ptr<MemoryRuntime> runtime_;
    tools::ToolSpec spec_;
};

// --- memory_forget ---------------------------------------------------------------

class MemoryForgetTool final : public tools::Tool {
public:
    explicit MemoryForgetTool(std::shared_ptr<MemoryRuntime> runtime)
        : runtime_(std::move(runtime)) {
        spec_.name = kMemoryForgetToolName;
        spec_.definition = MemoryForgetDefinition(ScopeRules{});
    }

    const tools::ToolSpec& spec() const override { return spec_; }

    tools::PermissionDisclosure Disclose(const nlohmann::json& input,
                                         const tools::ToolContext& ctx) const override {
        (void)ctx;
        tools::PermissionDisclosure disclosure;
        const std::string type = DisclosedWord(input, "type");
        const std::string scope = DisclosedWord(input, "scope");
        disclosure.summary = "forget " + (type.empty() ? std::string("entry") : type) + " " +
                             DisclosedWord(input, "name") +
                             (scope.empty() ? "" : " (" + scope + ")");
        disclosure.complete = true;
        return disclosure;
    }

    tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        auto& rt = *runtime_;
        const std::string name = StringField(input, "name");
        const ScopeRules* rules = &RulesOf(ctx);
        if (!rules->WritesAny()) return Error(kNoScope);
        if (auto refused = ScopeRefused(StringField(input, "scope"), *rules, /*write=*/true)) {
            return Error(*refused);
        }
        const Locations where = rt.LocationsFor(ctx.project_root);
        std::lock_guard<std::mutex> lock(rt.write_mu);
        std::vector<Entry> visible = ScanVisible(where, *rules);
        const Picked picked = PickNamed(visible, input, ScopesWhere(*rules, /*write=*/true));
        if (!picked.error.empty()) return Error(picked.error);
        const auto it = visible.begin() + static_cast<std::ptrdiff_t>(picked.index);
        // A file another scope shares, one this session may not write (the
        // save's guard): refused without a word of that scope.
        if (SharedWithUnwritableScope(*it, where, *rules)) {
            return Error(std::string("the ") + TypeName(it->type) + " " + ShownName(name) +
                         " cannot be forgotten in this session");
        }
        std::string error;
        if (!DeleteEntry(*it, error)) return Error("memory_forget: " + error);
        const std::string type = TypeName(it->type);
        const std::string scope = ScopeName(it->scope);
        visible.erase(it);
        return Ok({{"forgotten", name},
                   {"type", type},
                   {"scope", scope},
                   {"budget", Budget(visible, rt.Settings()->budget_tokens)}});
    }

private:
    std::shared_ptr<MemoryRuntime> runtime_;
    tools::ToolSpec spec_;
};

}  // namespace

llm::ToolDefinition MemorySaveDefinition(const ScopeRules& rules) {
    llm::ToolDefinition def;
    const auto scopes = ScopesWhere(rules, /*write=*/true);
    if (scopes.empty()) return def;  // nothing may be saved: not offered
    def.name = kMemorySaveToolName;
    def.description =
        "Save a fact or a workflow for future sessions. Saved entries share one token "
        "budget and are shown in future sessions -- global entries in every project, "
        "project entries in this project's sessions; a pinned fact as its body, any other "
        "entry as its one-line description -- so save only what a future session would "
        "otherwise get wrong or have to work out again: a decision and its reason, a "
        "preference the user stated, a non-obvious fact about the environment, a workflow "
        "that took several attempts to get right. Do not save task progress, a summary of "
        "this session, or anything the project's files, docs or git history already "
        "record. Among the entries this session can see, a name identifies one entry "
        "across types and scopes: saving under an existing entry's name replaces it when "
        "type and scope match, and is refused otherwise. Returns the saved entry's name, "
        "type, scope and token cost, and the budget used. If the entry does not fit the "
        "budget, nothing is saved and the error says what to shorten or lists the costliest "
        "saved entries: make room or tell the user.";
    // One scope left: said where the model decides, before it fills in a
    // call. The schema alone did not stop a request for "every project"
    // from being tried as global.
    if (scopes.size() == 1) {
        def.description +=
            scopes.front() == "project"
                ? " This session saves only this project's entries: asked to remember something "
                  "for every project, save it for this project and say so, or tell the user it "
                  "cannot be saved for every project here."
                : " This session saves only global entries, which every project sees: nothing "
                  "about this project can be saved here.";
    }
    def.input_schema = {
        {"type", "object"},
        {"properties",
         {{"type",
           {{"type", "string"},
            {"enum", {"fact", "skill"}},
            {"description",
             "fact: something to know. skill: a workflow -- step-by-step instructions for a "
             "task, loaded on demand with the {tool:skill} tool."}}},
          {"scope",
           {{"type", "string"}, {"enum", scopes}, {"description", SaveScopeDoc(scopes)}}},
          {"name",
           {{"type", "string"},
            {"description",
             "Lowercase letters and digits in words joined by single hyphens, e.g. "
             "deploy-staging; at most " + std::to_string(kMaxNameChars) +
                 " characters. The entry's id for {tool:memory_read}, {tool:memory_forget} "
                 "and the {tool:skill} tool."}}},
          {"description",
           {{"type", "string"},
            {"description",
             "One line of at most " + std::to_string(kMaxDescriptionChars) +
                 " characters, the part future sessions see of an unpinned fact or a "
                 "skill. For a fact: the fact itself, so the line alone is usually enough "
                 "(\"staging deploys run `make deploy-stg`, never kubectl apply\"). For a "
                 "skill: what it does and when to load it. Required for a pinned fact too, "
                 "though sessions see its body instead."}}},
          {"body",
           {{"type", "string"},
            {"description",
             "A fact's details and reasons -- at least the reason or source when its "
             "description says it all -- or a skill's steps."}}},
          {"pinned",
           {{"type", "boolean"},
            {"description",
             "true: the full body is shown in every session in place of the description "
             "line, so the body must state the rule on its own -- for standing rules and "
             "preferences that apply to most work; the whole body then counts against the "
             "budget. false for every other fact, and for every skill."}}}}},
        {"required", {"type", "scope", "name", "description", "body", "pinned"}}};
    def.input_schema["additionalProperties"] = false;
    return def;
}

llm::ToolDefinition MemoryReadDefinition(const ScopeRules& rules) {
    llm::ToolDefinition def;
    const auto scopes = ScopesWhere(rules, /*write=*/false);
    if (scopes.empty()) return def;
    def.name = kMemoryReadToolName;
    def.description =
        "The full text of a saved entry, named as the Memory section lists it. Returns JSON: "
        "name, type, scope, description, body, and pinned for a pinned fact.";
    def.input_schema = NamedEntrySchema(scopes);
    return def;
}

llm::ToolDefinition MemoryForgetDefinition(const ScopeRules& rules) {
    llm::ToolDefinition def;
    const auto scopes = ScopesWhere(rules, /*write=*/true);
    if (scopes.empty()) return def;
    def.name = kMemoryForgetToolName;
    def.description =
        "Delete a saved entry -- fact or skill -- named as the Memory section lists it: when "
        "it is wrong or outdated, or to make room in the budget. No future session will see "
        "it. Returns the forgotten entry's name, type and scope, and the budget used.";
    def.input_schema = NamedEntrySchema(scopes);
    return def;
}

std::unique_ptr<tools::Tool> MakeMemorySaveTool(std::shared_ptr<MemoryRuntime> runtime) {
    return std::make_unique<MemorySaveTool>(std::move(runtime));
}
std::unique_ptr<tools::Tool> MakeMemoryReadTool(std::shared_ptr<MemoryRuntime> runtime) {
    return std::make_unique<MemoryReadTool>(std::move(runtime));
}
std::unique_ptr<tools::Tool> MakeMemoryForgetTool(std::shared_ptr<MemoryRuntime> runtime) {
    return std::make_unique<MemoryForgetTool>(std::move(runtime));
}

}  // namespace minimal::memory
