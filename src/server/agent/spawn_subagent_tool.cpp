#include "minimal/agent/spawn_subagent_tool.hpp"

#include <algorithm>
#include <utility>

#include "minimal/agent/agent_preset.hpp"
#include "minimal/agent/policy.hpp"
#include "minimal/common/utf8.hpp"

namespace minimal::agent {
namespace {

tools::ToolSpec MakeSpec() {
    tools::ToolSpec spec;
    spec.name = kSpawnSubagentToolName;
    spec.definition.name = kSpawnSubagentToolName;
    spec.definition.description =
        "Run a task in a child agent with a fresh context; only its answer comes back "
        "to you. Delegate work that is independent of yours, or that would fill your "
        "context with material you only need the conclusion of. The answer is the child's "
        "claim: verify what you will act on.";
    spec.definition.input_schema = nlohmann::json{
        {"type", "object"},
        {"properties",
         {{"task",
           {{"type", "string"},
            {"description",
             "The child's whole brief; it sees nothing else of yours. Cover: GOAL -- why "
             "you need this and what you will do with the result. TASK -- one deliverable, "
             "what is in and out of scope, any limit on what it may change (its preset "
             "sets its tools, within your own; the brief can only narrow their use). "
             "CONTEXT -- the paths, names and facts it needs, and what you already know "
             "or ruled out; point to files rather than pasting them. OUTPUT -- the exact "
             "shape of its answer (e.g. file:line list, verified kept apart from "
             "inferred). "
             "DONE -- when to stop, and that \"not found\" or a partial answer is a valid "
             "result."}}},
          {"agent_preset",
           {{"type", "string"},
            {"description",
             "Agent preset for the child: the narrowest one that can do the task (a "
             "read-only one for searching). Omitted: your own preset."}}},
          {"blocking",
           {{"type", "boolean"},
            {"description",
             "true (default): wait, and get the child's answer as this tool's result. "
             "false: return at once; the result arrives later as a separate "
             "<task-result> message, not as this call's result -- at your next turn if "
             "this one has ended by then; if {tool:wait_tasks} is among your tools, calling it "
             "with mode \"task:<id>\", the id this call returns, returns the result inside "
             "this turn instead."}}},
          {"max_turns",
            {{"type", "integer"},
             {"description",
              "Bound on the child's rounds. It can lower the preset's own bound, never "
              "raise it; 0 (default) keeps the preset's bound, or none. On its last round "
              "the child is told to answer from what it has; an answer cut short by the "
              "bound is labelled as possibly incomplete."}}},
           {"model",
            {{"type", "string"},
             {"description",
              "Model for the child as \"<provider>/<model>\". Omitted: the subagent "
              "model the user set for this session, else the child preset's own model, "
              "else the configured default subagent model, else your model. A child "
              "starts with a fresh context, so this switches models without re-reading "
              "your whole history."}}}}},
         {"required", nlohmann::json::array({"task"})},
    };
    return spec;
}

}  // namespace

PresetToolDefinitionBuilder MakeSpawnDefinitionBuilder() {
    // The enum and the listing are driven by ONE filter -- the preset's
    // resolved allowed_subagents over the registry's spawnable scan -- so the
    // description can never advertise a name the input schema rejects, nor
    // the schema accept a name enforcement refuses. nullopt (field absent or
    // "*") filters nothing.
    return [](const PresetToolContext& ctx) {
        llm::ToolDefinition def = MakeSpec().definition;

        std::vector<const AgentPresetSummary*> allowed;
        for (const auto& summary : ctx.env.available_agents) {
            if (!ctx.preset.allowed_subagents.has_value() ||
                std::find(ctx.preset.allowed_subagents->begin(),
                          ctx.preset.allowed_subagents->end(),
                          summary.name) != ctx.preset.allowed_subagents->end()) {
                allowed.push_back(&summary);
            }
        }

        // The default line names the preset KEY (preset_key), not the
        // frontmatter display name -- spawn requests address presets by key,
        // and a display name that differs would send the model calling with
        // an enum value that does not exist.
        const bool self_spawnable =
            !ctx.preset.allowed_subagents.has_value() ||
            std::find(ctx.preset.allowed_subagents->begin(),
                      ctx.preset.allowed_subagents->end(),
                      ctx.preset_key) != ctx.preset.allowed_subagents->end();
        std::string description = def.description;
        if (self_spawnable) {
            description += "\n\nDefault subagent preset: `" + ctx.preset_key + "`" +
                           (ctx.preset.description.empty()
                                ? ""
                                : " (" + ctx.preset.description + ")");
        } else {
            // No default exists: an omitted agent_preset means the parent's
            // own, which the manager refuses. Required, so the schema says so
            // before the call does.
            auto& property = def.input_schema["properties"]["agent_preset"];
            property["description"] =
                "Agent preset for the child, one of those listed: the narrowest one that "
                "can do the task (a read-only one for searching).";
            def.input_schema["required"].push_back("agent_preset");
        }
        if (!allowed.empty()) {
            description += "\n\nAvailable presets:";
            for (const AgentPresetSummary* summary : allowed) {
                description += "\n- `" + summary->name + "`" +
                               (summary->description.empty()
                                    ? ""
                                    : " (" + summary->description + ")");
            }
            nlohmann::json names = nlohmann::json::array();
            for (const AgentPresetSummary* summary : allowed) {
                names.push_back(summary->name);
            }
            def.input_schema["properties"]["agent_preset"]["enum"] = std::move(names);
        }
        def.description = std::move(description);
        return def;
    };
}

SpawnSubagentTool::SpawnSubagentTool(Runner runner)
    : runner_(std::move(runner)), spec_(MakeSpec()) {}

tools::ToolResult SpawnSubagentTool::execute(const nlohmann::json& input,
                                             tools::ToolContext& ctx) {
    SubagentRequest request;

    if (!input.is_object() || !input.contains("task") || !input.at("task").is_string()) {
        return {true, "spawn_subagent requires \"task\" as a string"};
    }
    request.task = input.at("task").get<std::string>();
    if (request.task.find_first_not_of(" \t\r\n") == std::string::npos) {
        return {true, "spawn_subagent requires a non-empty \"task\""};
    }

    if (input.contains("agent_preset")) {
        if (!input.at("agent_preset").is_string()) {
            return {true, "spawn_subagent \"agent_preset\" must be a string"};
        }
        request.agent_preset = input.at("agent_preset").get<std::string>();
    }
    if (input.contains("blocking")) {
        if (!input.at("blocking").is_boolean()) {
            return {true, "spawn_subagent \"blocking\" must be a boolean"};
        }
        request.blocking = input.at("blocking").get<bool>();
    }
    if (input.contains("max_turns")) {
        const auto& value = input.at("max_turns");
        if (!value.is_number_integer() || value.get<int>() < 0) {
            return {true, "spawn_subagent \"max_turns\" must be a non-negative integer"};
        }
        request.max_turns = value.get<int>();
    }
    if (input.contains("model")) {
        if (!input.at("model").is_string()) {
            return {true, "spawn_subagent \"model\" must be a \"<provider>/<model>\" string"};
        }
        auto model = common::SplitModelRef(input.at("model").get<std::string>());
        if (!model) {
            return {true, "spawn_subagent \"model\" must be \"<provider>/<model>\" (got \"" +
                              input.at("model").get<std::string>() + "\")"};
        }
        request.model = std::move(*model);
    }

    const SubagentOutcome outcome = runner_(request, ctx);
    switch (outcome.kind) {
        case SubagentOutcome::Kind::kCompleted:
            // The child's whole result is its final text. Empty is reported as
            // such rather than passed through: a silent empty block would read
            // like success.
            if (outcome.final_text.empty()) {
                return {true, "subagent finished without producing any text"};
            }
            return {false, outcome.final_text};
        case SubagentOutcome::Kind::kStarted:
            return {false, "subagent " + outcome.child_session_id +
                               " started; when it finishes, its result arrives as a "
                               "separate <task-result> message -- at your next turn if "
                               "this one has ended by then. " +
                               ctx.ResolveToolReferences("If {tool:wait_tasks} is among your "
                                                         "tools, calling it (mode task:") +
                               outcome.child_session_id +
                               ") returns the result inside this turn instead."};
        case SubagentOutcome::Kind::kError:
            return {true, outcome.error};
    }
    return {true, "subagent spawn failed"};
}

tools::PermissionDisclosure SpawnSubagentTool::Disclose(const nlohmann::json& input,
                                                        const tools::ToolContext& ctx) const {
    (void)ctx;  // nothing session-dependent to disclose: a spawn names no paths
    tools::PermissionDisclosure disclosure;
    std::string task;
    if (input.is_object() && input.contains("task") && input.at("task").is_string()) {
        task = input.at("task").get<std::string>();
    }
    // One line of the task: enough to judge the spawn, and a prompt cannot
    // carry the whole thing anyway.
    // Either cut is marked: an approval of a task that reads complete but is
    // not would be an approval of something else.
    const auto newline = task.find_first_of("\r\n");
    const bool more_lines = newline != std::string::npos &&
                            task.find_first_not_of(" \t\r\n", newline) != std::string::npos;
    if (newline != std::string::npos) task.resize(newline);
    if (common::CountCodePoints(task) > kPermissionPreviewChars) {
        task = common::TruncateCodePoints(task, kPermissionPreviewChars) + "...";
    } else if (more_lines) {
        task += "...";
    }

    disclosure.summary = std::string("spawn subagent") + (task.empty() ? "" : ": " + task);
    disclosure.complete = true;
    return disclosure;
}

}  // namespace minimal::agent
