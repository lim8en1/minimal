#pragma once

// The node plugin's contracts, for another plugin: what a node preset takes
// and returns (the input_schema and output_schema its node options declare,
// as the node plugin bound them when the preset resolved), the check an
// input must pass, and the prompt an input becomes -- the same the node's own
// input gate does for a `minimal run` prompt. The subagents plugin is the
// first consumer: it lists a node preset's schemas beside it, validates a
// child's input before the child starts and seeds the child with its prompt
// (a child's seed turn is not a user prompt, so the input gate does not see
// it).
//
// A consumer builds with `minimal_add_plugin(... USES node)` and finds the
// service lazily, per use: ServiceRegistry::Find(kContractServiceName). Null
// means the node plugin is not loaded -- then no preset is a node, and a
// consumer treats every preset as plain.
//
// Abstract and header-only (docs/PLUGINS.md, "Extending another plugin"):
// the object lives in node's .so, reached only through virtual calls. Every
// method is const and safe from any thread.

#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "minimal/config/preset_state.hpp"

namespace minimal::node {

inline constexpr std::string_view kContractServiceName = "node.contracts";

// A node preset's schemas, verbatim from its frontmatter. Either may be
// absent: a node with no input_schema takes any prompt, one with no
// output_schema answers in prose.
struct NodeContract {
    std::optional<nlohmann::json> input_schema;
    std::optional<nlohmann::json> output_schema;
};

// The prompt a node input becomes (ContractService::PromptFor).
struct NodePrompt {
    // The input rendered through the preset's input template; nullopt when
    // it declares none (the input, as JSON, is the prompt) or `error` is set.
    std::optional<std::string> text;
    // Why the input does not render, for the caller to report as an input
    // error; "" when it rendered or nothing renders it.
    std::string error;
};

class ContractService {
public:
    virtual ~ContractService() = default;

    // The contract a preset declares, from its plugin states
    // (AgentPreset::plugin_states, AgentPresetSummary::states): the node
    // plugin picks out the state it bound from the preset's node options
    // (config/preset_state.hpp) -- the caller never reads those. nullopt
    // when the preset is no node.
    virtual std::optional<NodeContract> ContractOf(const config::PresetStates& states) const = 0;

    // `input` checked against `schema` (an input_schema from ContractOf):
    // "" when it satisfies it, else the violations as "path: message" lines,
    // capped the way the node plugin caps them for a rejected prompt. A
    // schema that is not a valid draft-7 schema reports that instead.
    virtual std::string CheckInput(const nlohmann::json& schema,
                                   const nlohmann::json& input) const = 0;

    // The prompt a run of the preset (its plugin states, as for ContractOf)
    // receives for `input`, which CheckInput has passed: the input rendered
    // through the preset's input template, if it declares one.
    virtual NodePrompt PromptFor(const config::PresetStates& states,
                                 const nlohmann::json& input) const = 0;
};

}  // namespace minimal::node
