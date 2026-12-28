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
             "what is in and out of scope, any limit on what it may change (its preset, "
             "not yours, decides what it can do; the brief only says what it should). "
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
          {"input",
           {{"type", "object"},
            {"description",
             "Only for a preset listed with an input schema, and required for one: the "
             "child's input, which must satisfy that schema. The child then gets this JSON "
             "instead of `task`, which only labels the run. A preset listed with an output "
             "schema answers with JSON matching it."}}},
          {"blocking",
           {{"type", "boolean"},
            {"description",
             "true (default): wait, and get the child's answer as this tool's result. "
             "false: return at once; the result arrives later as a separate "
             "<task-result> message, not as this call's result -- at your next turn if "
             "this one has ended by then; if {tool:wait_task} is among your tools, call it "
             "with the id this call returns to get the result inside "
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
        {"additionalProperties", false},
    };
    return spec;
}

namespace {

bool Allows(const std::optional<std::vector<std::string>>& allowed, const std::string& key) {
    return !allowed.has_value() ||
           std::find(allowed->begin(), allowed->end(), key) != allowed->end();
}

// One listing line's node half: the preset's schemas, compact, or a word
// that it takes JSON when the budget is spent. Empty for a plain preset.
std::string NodeLines(const node::ContractService* contracts, const nlohmann::json& tool_config,
                      std::size_t& budget) {
    if (contracts == nullptr) return {};
    const auto contract = contracts->ContractOf(tool_config);
    if (!contract || (!contract->input_schema && !contract->output_schema)) return {};
    std::string lines;
    if (contract->input_schema) lines += "\n  input schema: " + contract->input_schema->dump();
    if (contract->output_schema) lines += "\n  output schema: " + contract->output_schema->dump();
    if (lines.size() <= budget) {
        budget -= lines.size();
        return lines;
    }
    budget = 0;  // in order: a later, shorter schema is not listed past a longer one
    std::string note;
    if (contract->input_schema) {
        note = "\n  takes JSON `input` (its schema is not listed here: call without `input` "
               "and the refusal quotes it)";
    }
    if (contract->output_schema) {
        note += contract->input_schema ? "; answers in JSON" : "\n  answers in JSON";
    }
    return note;
}

}  // namespace

agent::PresetToolDefinitionBuilder MakeSpawnDefinitionBuilder(plugins::ServiceRegistry* services) {
    // The enum and the listing are driven by ONE filter -- the preset's
    // allow-list over the registry's spawnable scan -- so the description can
    // never advertise a name the input schema rejects, nor the schema accept
    // a name the tool refuses.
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

        // A list naming only presets that do not exist (and not this one):
        // every call would be refused, so the tool is not offered.
        if (listed.empty() && !Allows(allowed, ctx.preset_key)) {
            def.name.clear();
            return def;
        }

        // The default line names the preset KEY (preset_key), not the
        // frontmatter display name -- a call addresses presets by key.
        std::string description = def.description;
        if (Allows(allowed, ctx.preset_key)) {
            description += "\n\nDefault subagent preset: `" + ctx.preset_key + "`" +
                           (ctx.preset.description.empty()
                                ? ""
                                : " (" + ctx.preset.description + ")");
        } else {
            // No default exists: an omitted agent_preset means the parent's
            // own, which the tool refuses. Required, so the schema says so
            // before the call does.
            auto& property = def.input_schema["properties"]["agent_preset"];
            property["description"] =
                "Agent preset for the child, one of those listed: the narrowest one that "
                "can do the task (a read-only one for searching).";
            def.input_schema["required"].push_back("agent_preset");
        }
        if (!listed.empty()) {
            const auto* contracts =
                services != nullptr
                    ? static_cast<const node::ContractService*>(
                          services->Find(node::kContractServiceName))
                    : nullptr;
            std::size_t budget = kSchemaListingBytes;
            description += "\n\nAvailable presets:";
            nlohmann::json names = nlohmann::json::array();
            for (const agent::AgentPresetSummary* summary : listed) {
                description += "\n- `" + summary->name + "`" +
                               (summary->description.empty()
                                    ? ""
                                    : " (" + summary->description + ")") +
                               NodeLines(contracts, summary->tool_config, budget);
                names.push_back(summary->name);
            }
            def.input_schema["properties"]["agent_preset"]["enum"] = std::move(names);
        }
        def.description = std::move(description);
        return def;
    };
}

}  // namespace minimal::subagents
