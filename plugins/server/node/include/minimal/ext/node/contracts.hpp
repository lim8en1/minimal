#pragma once

// The node plugin's contracts, for another plugin: what a node preset takes
// and returns (the input_schema and output_schema in its node options), and
// the check an input must pass -- the same one the node's own input gate
// runs on a `minimal run` prompt. The subagents plugin is the first consumer:
// it lists a node preset's schemas beside it and validates a child's input
// before the child starts (a child's seed turn is not a user prompt, so the
// input gate does not see it).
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

#include "minimal/config/preset_plugins.hpp"

namespace minimal::node {

inline constexpr std::string_view kContractServiceName = "node.contracts";

// A node preset's schemas, verbatim from its frontmatter. Either may be
// absent: a node with no input_schema takes any prompt, one with no
// output_schema answers in prose.
struct NodeContract {
    std::optional<nlohmann::json> input_schema;
    std::optional<nlohmann::json> output_schema;
};

class ContractService {
public:
    virtual ~ContractService() = default;

    // The contract a preset's plugins map (AgentPreset::plugins,
    // AgentPresetSummary::plugins) declares in its node entry's options;
    // nullopt when it gives none, or ones the node plugin cannot read (that
    // preset fails to resolve anyway, with the node plugin's own error).
    virtual std::optional<NodeContract> ContractOf(const config::PresetPlugins& plugins) const = 0;

    // `input` checked against `schema` (an input_schema from ContractOf):
    // "" when it satisfies it, else the violations as "path: message" lines,
    // capped the way the node plugin caps them for a rejected prompt. A
    // schema that is not a valid draft-7 schema reports that instead.
    virtual std::string CheckInput(const nlohmann::json& schema,
                                   const nlohmann::json& input) const = 0;
};

}  // namespace minimal::node
