#include "spawn_permission_model.hpp"

#include <algorithm>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "minimal/common/config_reader.hpp"
#include "minimal/tools/tool.hpp"
#include "permission.hpp"
#include "subagents_config.hpp"

namespace minimal::subagents {
namespace {

using tools::PermissionMode;

struct Rules {
    std::map<std::string, PermissionMode> targets;
    std::optional<PermissionMode> default_mode;
};

struct SpawnLayer {
    Rules operator_rules;
    Rules preset_rules;
    bool preset_trusted = true;
};

PermissionMode ParseMode(const nlohmann::json& value, const std::string& where) {
    if (value.is_string()) {
        if (auto mode = tools::mode_from_name(value.get<std::string>())) return *mode;
    }
    throw std::runtime_error(where + " must be \"allow\", \"ask\" or \"deny\"");
}

// A mode alone is the default; a map is {default?, targets?}.
Rules ParseSlice(const nlohmann::json& slice, const std::string& where) {
    Rules rules;
    if (slice.is_null()) return rules;
    if (slice.is_string()) {
        rules.default_mode = ParseMode(slice, where);
        return rules;
    }
    if (!slice.is_object()) throw std::runtime_error(where + " must be a mode or a map");
    for (const auto& [key, value] : slice.items()) {
        if (key == "default") {
            rules.default_mode = ParseMode(value, where + ".default");
        } else if (key == "targets") {
            if (!value.is_object()) {
                throw std::runtime_error(where + ".targets must be {preset: mode}");
            }
            for (const auto& [target, mode] : value.items()) {
                if (config::IsCommentKey(target)) continue;
                if (target.empty()) throw std::runtime_error(where + ": empty target preset");
                if (target == "*") {
                    throw std::runtime_error(where + ".targets: \"*\" is not a preset key -- "
                                             "every preset is \"default\"");
                }
                rules.targets[target] = ParseMode(mode, where + ".targets." + target);
            }
        } else if (!config::IsCommentKey(key)) {
            throw std::runtime_error(where + ": unknown key '" + key + "' (want default, targets)");
        }
    }
    return rules;
}

// A rule's answer for `target`: its own entry, else its default.
std::optional<PermissionMode> Lookup(const Rules& rules, const std::string& target,
                                     std::string& which) {
    if (const auto it = rules.targets.find(target); it != rules.targets.end()) {
        which = "targets." + target;
        return it->second;
    }
    if (rules.default_mode) {
        which = "default";
        return rules.default_mode;
    }
    return std::nullopt;
}

struct Decision {
    PermissionMode mode;
    std::string why;
};

// The layering, for a target the allow-list does not refuse: the plugin
// default -- allow only where a trusted preset's explicit list names the
// target (`listed`) -- then the operator's rule, then the preset's: a trusted
// preset's replaces, a project-local one's only narrows.
Decision Decide(const SpawnLayer* layer, const std::string& target, bool listed) {
    const bool trusted = layer == nullptr || layer->preset_trusted;
    Decision out{!trusted ? kUntrustedSpawnMode
                 : listed ? kTrustedSpawnMode
                          : kUnnamedSpawnMode,
                 ""};
    out.why = std::string(!trusted ? "a project-local preset"
                          : listed ? "a trusted preset's allow-list"
                                   : "a trusted preset with no allow-list") +
              " starting `" + target + "`: default " + std::string(tools::mode_name(out.mode));
    if (layer == nullptr) return out;
    std::string which;
    if (const auto mode = Lookup(layer->operator_rules, target, which)) {
        out = {*mode, tools::rule_text("plugins.d/subagents.json permissions", which, *mode)};
    }
    if (const auto mode = Lookup(layer->preset_rules, target, which)) {
        if (layer->preset_trusted || *mode < out.mode) {
            out = {*mode, tools::rule_text("the preset's subagents entry", which, *mode)};
        }
    }
    return out;
}

std::string TargetOf(const tools::PermissionQuery& query) {
    if (query.input.is_object()) {
        const auto it = query.input.find("agent_preset");
        if (it != query.input.end() && it->is_string() && !it->get_ref<const std::string&>().empty()) {
            return it->get<std::string>();
        }
    }
    // No target named: the tool refuses the call (the preset is required),
    // and a rule has nothing to vouch for.
    return {};
}

class SpawnPermissionModel final : public tools::PermissionModel {
public:
    // The permission key is the tool's original name, or
    // "subagents.spawn_subagent" when another plugin also provides that name
    // (name resolution).
    bool Claims(std::string_view permission_key) const override {
        return permission_key == kSpawnToolName ||
               permission_key == std::string(kPluginName) + "." + kSpawnToolName;
    }

    tools::PermissionLayer BuildLayer(const nlohmann::json& operator_slice,
                                      const nlohmann::json& preset_slice,
                                      bool preset_trusted) const override {
        auto layer = std::make_shared<SpawnLayer>();
        layer->operator_rules = ParseSlice(operator_slice, "plugins.d/subagents.json permissions");
        layer->preset_rules = ParseSlice(preset_slice, "the preset's subagents entry");
        layer->preset_trusted = preset_trusted;
        return layer;
    }

    // Throws on a malformed allow-list: core answers Deny, and the tool's own
    // read of it logs why.
    tools::PermissionAnswer Resolve(const tools::PermissionQuery& query) const override {
        const std::string target = TargetOf(query);
        if (target.empty()) {
            // A call that names no preset starts nothing: the tool refuses
            // it (agent_preset is required), so no one is asked to approve
            // a start that cannot happen.
            return {tools::PermissionMode::AlwaysAllow,
                    "the spawn names no target preset; the tool refuses it",
                    tools::model_rule_text("a call naming no preset, which the tool refuses",
                                           tools::PermissionMode::AlwaysAllow)};
        }
        const nlohmann::json* options = query.ctx.options;
        // Explicit: the preset wrote `allowed` (["*"] included). Absent, it
        // vouches for no target, and every start asks.
        const bool explicit_list =
            options != nullptr && options->is_object() && options->contains("allowed");
        const auto allowed = AllowedOf(options);
        if (allowed && std::find(allowed->begin(), allowed->end(), target) == allowed->end()) {
            return {kUnlistedSpawnMode,
                    "`" + target + "` is not on the preset's subagents allow-list (options.allowed)",
                    // The tool's own refusal, word for word.
                    "agent preset '" + target +
                        "' is not one this agent may spawn -- use one this tool's description "
                        "lists"};
        }
        const Decision decision =
            Decide(static_cast<const SpawnLayer*>(query.layer), target, explicit_list);
        return {decision.mode, decision.why,
                tools::model_rule_text("starting a `" + target + "` subagent", decision.mode)};
    }

    nlohmann::json DescribeSlice() const override {
        return nlohmann::json{
            {"path", "permissions"},
            {"type", "json"},
            {"default", nlohmann::json::object()},
            {"doc", "Whether spawn_subagent may start a preset, per target preset key: "
                    "{\"default\": allow|ask|deny, \"targets\": {\"<preset>\": allow|ask|deny}}, "
                    "or a mode alone. Unset: allow for a target a trusted preset's "
                    "subagents options.allowed names explicitly, ask from a preset with no "
                    "allow-list and from a project-local preset; a target an allow-list does "
                    "not name is denied whatever this says. A "
                    "trusted preset's `plugins:` entry's permissions override it per target; a "
                    "project-local one's only narrows."},
            {"apply", "restart"}};
    }

    std::string Describe(const void* layer) const override {
        const auto* spawn = static_cast<const SpawnLayer*>(layer);
        std::string out = "spawn_subagent:";
        bool any = false;
        if (spawn != nullptr) {
            for (const auto& target : Targets(*spawn)) {
                out += " " + target + "=" +
                       std::string(tools::mode_name(Decide(spawn, target, true).mode));
                any = true;
            }
        }
        const PermissionMode fallback = Fallback(spawn);
        out += std::string(any ? ", " : " ") + "other listed presets=" +
               std::string(tools::mode_name(fallback));
        // A preset with no allow-list vouches for no target: its starts take
        // the unlisted default, which is not the listed one.
        out += ", from a preset with no allow-list=" +
               std::string(tools::mode_name(Decide(spawn, "", false).mode));
        return out;
    }

    // By the preset keys the model passes as agent_preset. Only what a rule
    // names: the plain default is in the tool's description already (the
    // presets it lists are the ones it may start).
    tools::ModelRules DescribeForModel(const void* layer) const override {
        const auto* spawn = static_cast<const SpawnLayer*>(layer);
        if (spawn == nullptr) return {};
        tools::ModelRules out;
        out.scope = "`" + std::string(kSpawnToolName) + "`, by preset";
        for (const auto& target : Targets(*spawn)) {
            out.entries.push_back({"`" + target + "`", Decide(spawn, target, true).mode, ""});
        }
        const bool has_default =
            spawn->operator_rules.default_mode.has_value() || spawn->preset_rules.default_mode.has_value();
        if (has_default) out.entries.push_back({"other presets", Fallback(spawn), ""});
        return out;
    }

private:
    static std::vector<std::string> Targets(const SpawnLayer& layer) {
        std::map<std::string, bool> names;
        for (const auto& [name, mode] : layer.operator_rules.targets) names[name] = true;
        for (const auto& [name, mode] : layer.preset_rules.targets) names[name] = true;
        std::vector<std::string> out;
        for (const auto& [name, unused] : names) out.push_back(name);
        return out;
    }

    // What a listed target no rule names gets: the default layering with no
    // entry for it (the empty key names no preset).
    static PermissionMode Fallback(const SpawnLayer* layer) { return Decide(layer, "", true).mode; }
};

}  // namespace

std::shared_ptr<const tools::PermissionModel> MakeSpawnPermissionModel() {
    return std::make_shared<SpawnPermissionModel>();
}

}  // namespace minimal::subagents
