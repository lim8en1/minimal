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
    // A list's "*": every preset allowed as the plugin's default, BELOW the
    // operator's rules -- naming no preset, it outranks none of the
    // operator's words on one.
    std::optional<PermissionMode> base_mode;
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

// A mode alone is the default; a map is {default?, targets?}; a list names
// the targets allowed, every other denied -- "*" among them: every other is
// allowed where the operator's rules do not say otherwise.
Rules ParseSlice(const nlohmann::json& slice, const std::string& where) {
    Rules rules;
    if (slice.is_null()) return rules;
    if (slice.is_string()) {
        rules.default_mode = ParseMode(slice, where);
        return rules;
    }
    if (slice.is_array()) {
        bool every = false;
        for (const auto& item : slice) {
            if (!item.is_string() || item.get_ref<const std::string&>().empty()) {
                throw std::runtime_error(where + " has an entry that is not a preset name");
            }
            const std::string& target = item.get_ref<const std::string&>();
            if (target == "*") {
                every = true;
            } else {
                rules.targets[target] = PermissionMode::AlwaysAllow;
            }
        }
        if (every) {
            rules.base_mode = PermissionMode::AlwaysAllow;
        } else {
            rules.default_mode = PermissionMode::AlwaysDeny;
        }
        return rules;
    }
    if (!slice.is_object()) throw std::runtime_error(where + " must be a mode, a map or a list");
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

// The layering: the plugin default (a preset list's "*" raises it), then the
// operator's rule, then the preset's -- a trusted preset's replaces, a
// project-local one's only narrows.
Decision Decide(const SpawnLayer* layer, const std::string& target) {
    Decision out{kDefaultSpawnMode, "starting `" + target + "`: default " +
                                        std::string(tools::mode_name(kDefaultSpawnMode))};
    if (layer == nullptr) return out;
    if (const auto base = layer->preset_rules.base_mode;
        base && (layer->preset_trusted || *base < out.mode)) {
        out = {*base, "starting `" + target + "`: the preset's subagents entry names every "
                      "preset (\"*\"): " + std::string(tools::mode_name(*base))};
    }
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

const SpawnLayer* FindSpawnLayer(const tools::PermissionModels& models) {
    for (const auto& bound : models) {
        if (bound.model != nullptr && bound.model->Claims(kSpawnToolName)) {
            return static_cast<const SpawnLayer*>(bound.layer.get());
        }
    }
    return nullptr;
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
        // Nothing sits below the operator's rules: its list's "*" is its
        // default.
        if (auto& rules = layer->operator_rules; rules.base_mode) {
            rules.default_mode = rules.base_mode;
            rules.base_mode.reset();
        }
        layer->preset_rules = ParseSlice(preset_slice, "the preset's subagents entry");
        layer->preset_trusted = preset_trusted;
        return layer;
    }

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
        const Decision decision = Decide(static_cast<const SpawnLayer*>(query.layer), target);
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
                    "a mode alone, or a list of the presets allowed (every other denied; \"*\" "
                    "in it allows every preset -- in a preset's list, only those the operator's "
                    "rules do not decide). Unset: ask. A trusted preset's `plugins:` entry's "
                    "permissions override it per target and for the default; a project-local "
                    "one's only narrows."},
            {"apply", "restart"}};
    }

    std::string Describe(const void* layer) const override {
        const auto* spawn = static_cast<const SpawnLayer*>(layer);
        std::string out = "spawn_subagent:";
        bool any = false;
        if (spawn != nullptr) {
            for (const auto& target : Targets(*spawn)) {
                out += " " + target + "=" + std::string(tools::mode_name(Decide(spawn, target).mode));
                any = true;
            }
        }
        out += std::string(any ? ", " : " ") + "other presets=" +
               std::string(tools::mode_name(Fallback(spawn)));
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
            out.entries.push_back({"`" + target + "`", Decide(spawn, target).mode, ""});
        }
        const bool has_default = spawn->operator_rules.default_mode.has_value() ||
                                 spawn->preset_rules.default_mode.has_value() ||
                                 spawn->preset_rules.base_mode.has_value();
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

    // What a target no rule names gets: the default layering with no entry
    // for it (the empty key names no preset).
    static PermissionMode Fallback(const SpawnLayer* layer) { return Decide(layer, "").mode; }
};

}  // namespace

std::shared_ptr<const tools::PermissionModel> MakeSpawnPermissionModel() {
    return std::make_shared<SpawnPermissionModel>();
}

tools::PermissionMode SpawnModeIn(const tools::PermissionModels& models,
                                  const std::string& target) {
    return Decide(FindSpawnLayer(models), target).mode;
}

std::vector<std::string> PresetSpawnTargets(const tools::PermissionModels& models) {
    std::vector<std::string> out;
    if (const auto* layer = FindSpawnLayer(models)) {
        for (const auto& [target, mode] : layer->preset_rules.targets) out.push_back(target);
    }
    return out;
}

}  // namespace minimal::subagents
