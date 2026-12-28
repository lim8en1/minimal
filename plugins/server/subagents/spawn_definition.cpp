// spawn_subagent's definition: the static schema, and the per-preset builder
// that names what this preset may spawn (spawn_tool.hpp).

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "minimal/agent/agent_preset.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/ext/node/contracts.hpp"
#include "spawn_tool.hpp"

namespace minimal::subagents {

tools::ToolSpec SpawnSpec() {
    tools::ToolSpec spec;
    spec.name = kSpawnToolName;
    spec.definition.name = kSpawnToolName;
    spec.definition.description =
        "Run a task in a child agent on the preset you name, with a fresh context; only its "
        "answer comes back to you. Delegate work that is independent of yours, or that would "
        "fill your context with material you only need the conclusion of. With `session_id`, "
        "continue a child you (or a child of yours) started instead: it keeps its context. The "
        "answer is the child's claim: verify what you will act on.";
    spec.definition.input_schema = nlohmann::json{
        {"type", "object"},
        {"properties",
         {{"agent_preset",
           {{"type", "string"},
            {"description",
             "The preset that runs this task: the narrowest one that can do it (a read-only "
             "one for searching). Continuing a child under another preset switches the child "
             "to it, in the same context."}}},
          {"task",
           {{"type", "string"},
            {"description",
             "The child's whole brief; it sees nothing else of yours. Cover: GOAL -- why "
             "you need this and what you will do with the result. TASK -- one deliverable, "
             "what is in and out of scope, any limit on what it may change (its preset, "
             "not yours, decides what it can do; the brief only says what it should). "
             "CONTEXT -- the paths, names and facts it needs, and what you already know "
             "or ruled out; point to files rather than pasting them. OUTPUT -- the exact "
             "shape of its answer (e.g. file:line list, verified kept apart from "
             "inferred). "
             "DONE -- when to stop, and that \"not found\" or a partial answer is a valid "
             "result. A continued child already knows its earlier work: say what is next."}}},
          {"session_id",
           {{"type", "string"},
            {"description",
             "Continue this child instead of starting one: its id, which ends a blocking "
             "call's answer and opens a non-blocking call's acknowledgement. Omitted: a new "
             "child."}}},
          {"blocking",
           {{"type", "boolean"},
            {"description",
             "true (default): wait, and get the child's answer as this tool's result. "
             "false: return at once with the child's id and a task id; the answer arrives "
             "later as a separate <task-result> message, not as this call's result -- at your "
             "next turn if this one has ended by then, or inside this turn by waiting on that "
             "task id with {tool:wait_task}, if you have it."}}},
          {"max_turns",
           {{"type", "integer"},
            {"description",
             "Bound on the child's rounds for this task. It can lower the preset's own "
             "bound, never raise it; 0 (default) keeps the preset's bound, or none. On its "
             "last round the child is told to answer from what it has; an answer cut short "
             "by the bound is labelled as possibly incomplete."}}},
          {"model",
           {{"type", "string"},
            {"description",
             "Model for the task as \"<provider>/<model>\"; a continued child switches to "
             "it. Omitted: the default model for subagents."}}}}},
        {"required", nlohmann::json::array({"agent_preset", "task"})},
        {"additionalProperties", false},
    };
    return spec;
}

namespace {

bool IsObjectSchema(const nlohmann::json& schema) {
    if (!schema.is_object()) return false;
    const auto type = schema.find("type");
    return type != schema.end() && type->is_string() && *type == "object";
}

bool HasRef(const nlohmann::json& schema) {
    if (schema.is_object()) {
        if (schema.contains("$ref")) return true;
        return std::any_of(schema.begin(), schema.end(),
                           [](const nlohmann::json& value) { return HasRef(value); });
    }
    if (schema.is_array()) {
        return std::any_of(schema.begin(), schema.end(),
                           [](const nlohmann::json& value) { return HasRef(value); });
    }
    return false;
}

bool Allows(const std::optional<std::vector<std::string>>& allowed, const std::string& key) {
    return !allowed.has_value() ||
           std::find(allowed->begin(), allowed->end(), key) != allowed->end();
}

}  // namespace

agent::PresetToolDefinitionBuilder MakeSpawnDefinitionBuilder(plugins::ServiceRegistry* services) {
    // The enum, the listing and the task's forms are driven by ONE filter --
    // the preset's allow-list over the registry's spawnable scan -- so the
    // description can never advertise a name the input schema rejects, nor
    // the schema accept a name the tool refuses.
    return [services](const agent::PresetToolContext& ctx) {
        llm::ToolDefinition def = SpawnSpec().definition;
        // Throws for a malformed slice: the preset then fails to resolve,
        // with the problem named.
        const auto allowed = AllowedOf(ctx.preset.tool_config);
        if (allowed.has_value() && allowed->empty()) {
            def.name.clear();  // spawns nothing: not offered at all
            return def;
        }

        std::vector<const agent::AgentPresetSummary*> listed;
        for (const auto& summary : ctx.env.available_agents) {
            if (Allows(allowed, summary.name)) listed.push_back(&summary);
        }
        // An allow-list entry naming no preset: a spawn of it could never
        // start anyway, but saying so at load points at the FILE.
        if (allowed.has_value()) {
            for (const auto& entry : *allowed) {
                const bool known = std::any_of(
                    ctx.env.available_agents.begin(), ctx.env.available_agents.end(),
                    [&entry](const agent::AgentPresetSummary& summary) {
                        return summary.name == entry;
                    });
                if (!known) {
                    common::DefaultLogger().warn(
                        "agent preset '{}': tool_config.subagents.allowed entry '{}' matches "
                        "no agent preset",
                        ctx.preset_key, entry);
                }
            }
        }
        // A list naming only presets that do not exist: every call would be
        // refused, so the tool is not offered.
        if (listed.empty()) {
            def.name.clear();
            return def;
        }

        const auto* contracts =
            services != nullptr ? static_cast<const node::ContractService*>(
                                      services->Find(node::kContractServiceName))
                                : nullptr;
        // A node preset's task is its input: JSON matching its input schema,
        // one `task` form per such preset, titled with its name. The forms
        // ride the schema, not the description, so a model writes the object
        // the way it writes any argument; past the budget a preset is named
        // as taking JSON, and a call that does not match is refused with its
        // schema quoted.
        std::size_t budget = kSchemaListingBytes;
        nlohmann::json forms = nlohmann::json::array();
        bool text_only = false;  // a JSON-task preset with no form of its own
        std::string description = def.description + "\n\nAvailable presets:";
        nlohmann::json names = nlohmann::json::array();
        for (const agent::AgentPresetSummary* summary : listed) {
            description += "\n- `" + summary->name + "`";
            if (!summary->description.empty()) description += ": " + summary->description;
            const auto contract =
                contracts != nullptr ? contracts->ContractOf(summary->tool_config) : std::nullopt;
            if (contract && contract->input_schema) {
                nlohmann::json form = *contract->input_schema;
                // Only an object schema is a form: the task is text or an
                // object. A local $ref would resolve against the tool's
                // schema, not this one, so such a schema is not inlined.
                const bool formable = IsObjectSchema(form) && !HasRef(form);
                if (formable) form["title"] = summary->name;
                const std::size_t size = formable ? form.dump().size() : 0;
                const bool fits = formable && size <= budget;
                if (fits) {
                    budget -= size;
                    forms.push_back(std::move(form));
                } else if (formable) {
                    budget = 0;  // in order: a later, shorter schema is not listed past a longer one
                }
                if (!fits) text_only = true;
                description += fits ? " [JSON task: the `task` schema titled `" + summary->name +
                                          "`]"
                                    : " [JSON task, as text: a call that does not match is "
                                      "answered with its schema]";
            }
            if (contract && contract->output_schema) description += " [answers in JSON]";
            names.push_back(summary->name);
        }
        def.input_schema["properties"]["agent_preset"]["enum"] = std::move(names);
        if (!forms.empty() || text_only) {
            auto& task_text = def.input_schema["properties"]["task"]["description"];
            task_text = task_text.get<std::string>() +
                        (forms.empty()
                             ? " For a preset marked JSON task, the task is a JSON object's text "
                               "instead of a brief."
                             : " For a preset marked JSON task, the task is a JSON object instead "
                               "of a brief: the object, or its JSON as text.");
        }
        if (!forms.empty()) {
            // anyOf ON THE PROPERTY, never at the schema's root: a provider
            // takes a tool's parameters as one object schema.
            auto& task = def.input_schema["properties"]["task"];
            nlohmann::json any_of = nlohmann::json::array({{{"type", "string"}}});
            for (auto& form : forms) any_of.push_back(std::move(form));
            task.erase("type");
            task["anyOf"] = std::move(any_of);
        }
        def.description = std::move(description);
        return def;
    };
}

}  // namespace minimal::subagents
