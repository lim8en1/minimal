#include "skill_tool.hpp"

#include "skills_preset.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

namespace minimal::skills {

using tools::PermissionDisclosure;
using tools::ToolContext;
using tools::ToolResult;

namespace {

ToolResult Error(std::string message) { return ToolResult{true, std::move(message)}; }

}  // namespace

llm::ToolDefinition MakeSkillToolDefinition(SkillMode saved_skills) {
    llm::ToolDefinition def;
    def.name = kSkillToolName;
    // How to open the skill's sibling files is said once, in the result
    // header next to the directory it applies to.
    def.description =
        "Load a skill's full instructions by name. The result names the skill's "
        "directory, then gives the instructions.";
    // A skill saved mid-session is loadable at once but listed only from the
    // next session (the listing sits in the cached prefix), so the model
    // learns of it here -- and only where the gate would let it load.
    std::string name_doc = "A skill name listed in this tool's description";
    if (saved_skills == SkillMode::Allow) {
        name_doc += ", or the name of a skill saved during this session";
    } else if (saved_skills == SkillMode::Ask) {
        name_doc += ", or the name of a skill saved during this session (it asks before loading)";
    }
    def.input_schema = {
        {"type", "object"},
        {"properties", {{"name", {{"type", "string"}, {"description", std::move(name_doc)}}}}},
        {"required", nlohmann::json::array({"name"})}};
    def.input_schema["additionalProperties"] = false;
    return def;
}

SkillTool::SkillTool(const SkillRegistry& registry, const plugins::ServiceRegistry* services)
    : registry_(registry), services_(services) {
    spec_.name = kSkillToolName;
    spec_.definition = MakeSkillToolDefinition();
}

ToolResult SkillTool::execute(const nlohmann::json& input, ToolContext& ctx) {
    if (!input.contains("name") || !input.at("name").is_string() ||
        input.at("name").get<std::string>().empty()) {
        return Error("missing required string field: name");
    }
    const std::string name = input.at("name").get<std::string>();

    // Unknown first, then load status: a skill that failed to load is
    // unusable by every preset, and its reason (a config problem) is what the
    // operator needs to see. The session's project root scopes the lookup: a
    // project's skills/ (and its Claude-compatible overlays) shadow and extend
    // the global library, the same view the preset's listing in this tool's
    // description was built from. A learned skill in a memory scope the
    // preset does not read is not the session's: refused as a name no skill
    // has, so the answer says nothing of what lies in that scope -- asked
    // before the load status, so a broken one's error is not said either.
    const auto meta = FindSeen(registry_, services_, ctx.project_root, name, ctx.preset_states);
    if (!meta) {
        return Error("unknown skill: " + name);
    }
    if (!meta->loaded) {
        return Error("skill '" + name + "' is not loaded: " + meta->load_error);
    }

    // Access was settled at the gate (the skills permission model): a call
    // reaching here is allowed, or an ask the operator answered.
    // The declaration FindSeen chose: a nearer one the preset does not see
    // may share its name.
    const auto body = SkillRegistry::LoadBodyOf(*meta);
    if (!body) {
        return Error("failed to read skill body: " + name);
    }
    // Surface the skill's directory so the body can point at sibling files
    // ("in that case load additional.md") and the model can open them. Most
    // skills are single-file; the line is unconditional so the model never has
    // to guess whether the directory exists. Opening one is conditional and
    // names no tool: the preset may grant no file tool, or one this plugin
    // does not know. A global skill's directory lies outside the project, but
    // it is a read root this plugin registers (plugin.cpp): reading there is
    // not judged as reaching outside the project, so the line warns of no ask
    // (a deny rule may still refuse a file). Canonicalized so global and
    // project-overlay skills report the same form (the global scan keeps the
    // config dir as given; the overlay canonicalizes its root), and the read
    // tool's confinement canonicalizes too.
    std::error_code ec;
    const std::filesystem::path dir = std::filesystem::weakly_canonical(meta->body_path.parent_path(), ec);
    const std::string header = "skill directory: " + (ec ? meta->body_path.parent_path() : dir).string() +
                               "\nFiles this skill references are in this directory. If you have a "
                               "tool that reads files, open one by its absolute path.\n\n";
    return ToolResult{false, header + *body, nlohmann::json{{"kind", "markdown"}}};
}

PermissionDisclosure SkillTool::Disclose(const nlohmann::json& input,
                                         const ToolContext& ctx) const {
    (void)ctx;
    PermissionDisclosure disclosure;
    disclosure.summary = "load skill";
    if (input.is_object() && input.contains("name") && input.at("name").is_string()) {
        const std::string name = input.at("name").get<std::string>();
        disclosure.summary = "load skill: " + name;
        // The stable, per-skill grant key: "always" on this offer silences every
        // later load of THIS skill for the session, and cannot cover another.
        disclosure.grants.push_back(tools::GrantOffer{"skill:" + name, "skill " + name});
    }
    disclosure.complete = true;
    return disclosure;
}

}  // namespace minimal::skills
