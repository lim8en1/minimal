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

nlohmann::json Budget(const std::vector<Entry>& visible, int total) {
    return {{"used", TotalTokens(visible)}, {"total", total}};
}

// Capped like OverBudget's listing: hand-added entries are not bounded by
// the budget, and the error is for finding a name, not an inventory.
std::string NamesOf(const std::vector<Entry>& entries) {
    if (entries.empty()) return "nothing is saved";
    std::string out = "saved entries: ";
    const std::size_t listed = std::min(entries.size(), kOverBudgetListed);
    for (std::size_t i = 0; i < listed; ++i) out += (i ? ", " : "") + entries[i].name;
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

Picked PickNamed(const std::vector<Entry>& visible, const nlohmann::json& input) {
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
        return {0, lead("scope") + "\"project\", or \"global\" for an entry marked (global)"};
    }
    if (type != "fact" && type != "skill") return {0, lead("type") + "\"fact\" or \"skill\""};
    for (std::size_t i = 0; i < visible.size(); ++i) {
        const Entry& e = visible[i];
        if (e.name == name && scope == ScopeName(e.scope) && type == TypeName(e.type)) {
            return {i, {}};
        }
    }
    std::string others;
    for (const auto& e : visible) {
        if (e.name != name) continue;
        others += std::string(others.empty() ? "" : ", ") + TypeName(e.type) + " (" +
                  ScopeName(e.scope) + ")";
    }
    if (!others.empty()) {
        return {0, "no " + type + " named \"" + name + "\" in scope " + scope + "; that name is a " +
                       others};
    }
    return {0, "no saved entry named \"" + name + "\"; " + NamesOf(visible)};
}

// memory_read / memory_forget's input: the three fields that name one entry.
nlohmann::json NamedEntrySchema() {
    return {{"type", "object"},
            {"properties",
             {{"name",
               {{"type", "string"}, {"description", "The entry's name as the Memory section lists it"}}},
              {"scope",
               {{"type", "string"},
                {"enum", {"project", "global"}},
                {"description", "global for an entry the Memory section marks (global), "
                                "project otherwise"}}},
              {"type",
               {{"type", "string"},
                {"enum", {"fact", "skill"}},
                {"description", "skill for an entry the Memory section lists under skills, fact "
                                "otherwise"}}}}},
            {"required", {"name", "scope", "type"}},
            {"additionalProperties", false}};
}

// Why `entry`, a skill, may not be saved under its name: a skill already
// declared there -- a curated one in any root or scope the skills plugin
// reads (a project skill shadows a global one, so a learned one would take
// a curated one's place and its access rule), or a directory of that name
// memory does not own. nullopt when the name is free, or names the very
// learned skill being replaced.
std::optional<std::string> SkillNameTaken(const MemoryRuntime& rt, const Entry& entry,
                                          bool replaced,
                                          const std::filesystem::path& session_root) {
    const std::string taken = "a skill named " + entry.name +
                              " already exists and was not saved to memory: choose another name";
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
    const auto found = names->Find(session_root, entry.name);
    if (!found) return std::nullopt;
    if (replaced && std::filesystem::equivalent(*found, entry.path, ec)) return std::nullopt;
    return taken;
}

// --- memory_save -----------------------------------------------------------------

class MemorySaveTool final : public tools::Tool {
public:
    explicit MemorySaveTool(std::shared_ptr<MemoryRuntime> runtime) : runtime_(std::move(runtime)) {
        spec_.name = kMemorySaveToolName;
        spec_.definition.name = spec_.name;
        spec_.definition.description =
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
        spec_.definition.input_schema = {
            {"type", "object"},
            {"properties",
             {{"type",
               {{"type", "string"},
                {"enum", {"fact", "skill"}},
                {"description",
                 "fact: something to know. skill: a workflow -- step-by-step instructions for a "
                 "task, loaded on demand with the {tool:skill} tool."}}},
              {"scope",
               {{"type", "string"},
                {"enum", {"project", "global"}},
                // Without a rule and a default, "everywhere" read as the safe
                // choice and project facts leaked into every other project.
                {"description",
                 "project: anything about or depending on the current project -- its content, "
                 "conventions, commands, decisions, people. global: only what holds wherever "
                 "the user works -- their own preferences, facts about them, know-how not "
                 "tied to any one project. If it names or depends on this project, it is "
                 "project. When unsure, project."}}},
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
        spec_.definition.input_schema["additionalProperties"] = false;
    }

    const tools::ToolSpec& spec() const override { return spec_; }

    // The prompt shows what would be remembered, not a JSON blob.
    tools::PermissionDisclosure Disclose(const nlohmann::json& input,
                                         const tools::ToolContext& ctx) const override {
        (void)ctx;
        tools::PermissionDisclosure disclosure;
        disclosure.summary = "remember " + StringField(input, "type") + " " +
                             StringField(input, "name") + " (" + StringField(input, "scope") +
                             (PinnedField(input).value_or(false) ? ", pinned" : "") +
                             "): " +
                             common::TruncateCodePoints(OneLine(StringField(input, "description")),
                                                        kMaxDescriptionChars);
        disclosure.complete = true;
        // The text that will be saved -- a pinned fact's becomes a standing
        // rule in every later session: approving it blind approves anything.
        // Bounded like the body execute accepts: a longer one is refused.
        disclosure.preview = common::TruncateUtf8Bytes(
            StringField(input, "body"),
            static_cast<std::size_t>(runtime_->Settings()->max_body_bytes));
        return disclosure;
    }

    tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        auto& rt = *runtime_;
        const auto settings = rt.Settings();
        Entry entry;
        const std::string type = StringField(input, "type");
        if (type != "fact" && type != "skill") return Error("type must be \"fact\" or \"skill\"");
        entry.type = type == "skill" ? EntryType::kSkill : EntryType::kFact;
        const std::string scope = StringField(input, "scope");
        if (scope != "project" && scope != "global") {
            return Error("scope must be \"project\" or \"global\"");
        }
        entry.scope = scope == "global" ? Scope::kGlobal : Scope::kProject;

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
                return Error("no project is bound to this session; use scope \"global\"");
            }
            if (!where.project_trusted) {
                return Error("this project is not trusted, so its memory is not loaded and "
                             "nothing can be saved to it. Ask the user to run /trust-directory, "
                             "or save it with scope \"global\" if it holds beyond this project");
            }
        }
        entry.path = entry.type == EntryType::kFact
                         ? FactsDir(entry.scope, where) / (entry.name + ".md")
                         : SkillsDir(entry.scope, where) / entry.name / "SKILL.md";
        if (entry.scope == Scope::kProject &&
            !InsideProject(entry.path.parent_path(), where.project_root)) {
            return Error("not saved: this project's memory directory is a link to a place "
                         "outside the project. Tell the user, or save it with scope \"global\"");
        }

        std::lock_guard<std::mutex> lock(rt.write_mu);
        const std::vector<Entry> visible = ScanVisible(where);
        bool replaced = false;
        for (const auto& existing : visible) {
            if (existing.name != entry.name) continue;
            if (existing.type == entry.type && existing.scope == entry.scope) {
                replaced = true;
                continue;
            }
            return Error("the name " + entry.name + " is taken by a " + TypeName(existing.type) +
                         " (" + ScopeName(existing.scope) +
                         "): choose another name, or forget that entry first" +
                         ctx.ResolveToolReferences(" ({tool:memory_forget}, if you have it)"));
        }
        if (entry.type == EntryType::kSkill) {
            if (auto taken = SkillNameTaken(rt, entry, replaced, ctx.project_root)) {
                return Error(*taken);
            }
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
        spec_.definition.name = spec_.name;
        spec_.definition.description =
            "The full text of a saved entry, named as the Memory section lists it. Returns JSON: "
            "name, type, scope, description, body, and pinned for a pinned fact.";
        spec_.definition.input_schema = NamedEntrySchema();
    }

    const tools::ToolSpec& spec() const override { return spec_; }

    tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        const std::string name = StringField(input, "name");
        const auto visible = ScanVisible(runtime_->LocationsFor(ctx.project_root));
        const Picked picked = PickNamed(visible, input);
        if (!picked.error.empty()) return Error(picked.error);
        const Entry* entry = &visible[picked.index];
        if (!entry->error.empty()) {
            return Error("the entry " + name + " cannot be read: " + entry->error);
        }
        nlohmann::json result{{"name", entry->name},
                              {"type", TypeName(entry->type)},
                              {"scope", ScopeName(entry->scope)},
                              {"description", entry->description},
                              {"body", entry->body}};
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
        spec_.name = "memory_forget";
        spec_.definition.name = spec_.name;
        spec_.definition.description =
            "Delete a saved entry -- fact or skill -- named as the Memory section lists it: when "
            "it is wrong or outdated, or to make room in the budget. No future session will see "
            "it. Returns the forgotten entry's name, type and scope, and the budget used.";
        spec_.definition.input_schema = NamedEntrySchema();
    }

    const tools::ToolSpec& spec() const override { return spec_; }

    tools::PermissionDisclosure Disclose(const nlohmann::json& input,
                                         const tools::ToolContext& ctx) const override {
        (void)ctx;
        tools::PermissionDisclosure disclosure;
        const std::string type = StringField(input, "type");
        const std::string scope = StringField(input, "scope");
        disclosure.summary = "forget " + (type.empty() ? std::string("entry") : type) + " " +
                             StringField(input, "name") + (scope.empty() ? "" : " (" + scope + ")");
        disclosure.complete = true;
        return disclosure;
    }

    tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        auto& rt = *runtime_;
        const std::string name = StringField(input, "name");
        const Locations where = rt.LocationsFor(ctx.project_root);
        std::lock_guard<std::mutex> lock(rt.write_mu);
        std::vector<Entry> visible = ScanVisible(where);
        const Picked picked = PickNamed(visible, input);
        if (!picked.error.empty()) return Error(picked.error);
        const auto it = visible.begin() + static_cast<std::ptrdiff_t>(picked.index);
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
