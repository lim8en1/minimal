// The permission model for sdk__ tools.
//
// Operator slice (plugins.d/sdk-tools.json "permissions"):
//   {"default": mode, "toolsets": {<toolset>: mode}, "tools": {sdk__<t>__<tool>: mode}}
// Preset slice (a preset's `plugins: {sdk-tools: {permissions: {...}}}`):
//   {"toolsets": {<toolset>: mode}, "tools": {sdk__<t>__<tool>: mode}}
// Each side answers on its own -- the operator's most specific rule (tool,
// then toolset, then default), and the preset's (tool, then toolset) when it
// has one. The preset's answer wins when the preset is trusted; an untrusted
// (project-local) preset's answer applies only where it is STRICTER than the
// operator's whole answer, so it can never widen what the operator decided,
// whichever key either side named. Defaults: permission.hpp.

#include <algorithm>
#include <initializer_list>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "permission.hpp"
#include "sdk_tools.hpp"

namespace minimal::sdk_tools {

namespace {

using tools::PermissionMode;
using ModeMap = std::unordered_map<std::string, PermissionMode>;

// A rule map in name order: /permissions show lists rules as the model's
// brief does, not in hash order.
std::vector<std::pair<std::string, PermissionMode>> Sorted(const ModeMap& rules) {
    std::vector<std::pair<std::string, PermissionMode>> out(rules.begin(), rules.end());
    std::sort(out.begin(), out.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    return out;
}

PermissionMode ParseMode(const nlohmann::json& value, const std::string& where) {
    if (value.is_string()) {
        if (auto mode = tools::mode_from_name(value.get<std::string>())) return *mode;
    }
    throw std::runtime_error(where + " must be \"allow\", \"ask\" or \"deny\"");
}

bool IsComment(const std::string& key) { return key.rfind("//", 0) == 0; }

void RequireKnownKeys(const nlohmann::json& slice, std::initializer_list<std::string_view> known,
                      const std::string& where) {
    if (slice.is_null()) return;
    if (!slice.is_object()) throw std::runtime_error(where + " must be an object");
    for (const auto& [key, value] : slice.items()) {
        (void)value;
        if (IsComment(key)) continue;
        if (std::find(known.begin(), known.end(), key) == known.end()) {
            throw std::runtime_error(where + ": unknown key '" + key + "'");
        }
    }
}

// A "tools" key the gate can match: one whole sdk__<toolset>__<tool> name.
// Resolve compares keys exactly, so a glob or a typo would govern nothing
// while the permissions brief still showed it to the model as a rule.
bool IsToolKey(std::string_view key) {
    // Longer than any tool a client may declare (ParseToolsets), so no call
    // would ever meet it.
    if (key.size() > kMaxToolNameBytes) return false;
    const std::string toolset = ToolsetOf(key);
    if (toolset.empty() || !IsValidName(toolset)) return false;
    return IsValidName(key.substr(kPrefix.size() + toolset.size() + kSeparator.size()));
}

using KeyCheck = bool (*)(std::string_view);

ModeMap ParseModeMap(const nlohmann::json& slice, const char* key, const std::string& where,
                     KeyCheck valid, const char* expected) {
    ModeMap out;
    if (!slice.is_object() || !slice.contains(key)) return out;
    const auto& value = slice.at(key);
    if (!value.is_object()) throw std::runtime_error(where + " must be a map of {name: mode}");
    for (const auto& [name, mode] : value.items()) {
        if (IsComment(name)) continue;
        if (!valid(name)) {
            throw std::runtime_error(where + " '" + name + "': not " + expected +
                                     " (rules match whole names, no globs)");
        }
        out[name] = ParseMode(mode, where + " '" + name + "'");
    }
    return out;
}

struct Policy {
    PermissionMode default_mode = kDefaultToolsetMode;
    ModeMap operator_toolsets;
    ModeMap operator_tools;
    ModeMap preset_toolsets;  // verbatim: folded with the operator's answer at resolve
    ModeMap preset_tools;
    bool preset_trusted = true;
};

const PermissionMode* Find(const ModeMap& rules, const std::string& key) {
    const auto it = rules.find(key);
    return it == rules.end() ? nullptr : &it->second;
}

// The operator's answer at a toolset rule's and at a tool rule's specificity
// -- what a preset's rule for the same name is folded against.
PermissionMode OperatorToolsetMode(const Policy& policy, const std::string& toolset) {
    const auto* own = Find(policy.operator_toolsets, toolset);
    return own != nullptr ? *own : policy.default_mode;
}

PermissionMode OperatorToolMode(const Policy& policy, const std::string& key) {
    const auto* own = Find(policy.operator_tools, key);
    return own != nullptr ? *own : OperatorToolsetMode(policy, ToolsetOf(key));
}

// Resolve's fold: a trusted preset's rule wins; an untrusted one only where
// it is stricter (Deny < Ask < Allow).
PermissionMode Fold(const Policy& policy, PermissionMode own, const PermissionMode* preset) {
    return preset != nullptr && (policy.preset_trusted || *preset < own) ? *preset : own;
}

class SdkPermissionModel final : public tools::PermissionModel {
public:
    explicit SdkPermissionModel(KnownToolsetsFn known_toolsets)
        : known_toolsets_(std::move(known_toolsets)) {}

    bool Claims(std::string_view permission_key) const override {
        return !ToolsetOf(permission_key).empty();
    }

    tools::PermissionLayer BuildLayer(const nlohmann::json& operator_slice,
                                      const nlohmann::json& preset_slice,
                                      bool preset_trusted) const override {
        // Each error names the side it is written on: the operator's file or
        // the preset's sdk-tools entry.
        const std::string from_operator = "plugins.d/sdk-tools.json: permissions";
        const std::string from_preset = "plugins: sdk-tools: permissions";
        RequireKnownKeys(operator_slice, {"default", "toolsets", "tools"}, from_operator);
        RequireKnownKeys(preset_slice, {"toolsets", "tools"}, from_preset);
        Policy policy;
        if (operator_slice.is_object() && operator_slice.contains("default")) {
            policy.default_mode = ParseMode(operator_slice.at("default"), from_operator + ".default");
        }
        constexpr const char* kToolset = "a toolset name";
        constexpr const char* kTool = "an sdk__<toolset>__<tool> name";
        policy.operator_toolsets = ParseModeMap(operator_slice, "toolsets",
                                                from_operator + ".toolsets", IsValidName, kToolset);
        policy.operator_tools =
            ParseModeMap(operator_slice, "tools", from_operator + ".tools", IsToolKey, kTool);
        policy.preset_toolsets = ParseModeMap(preset_slice, "toolsets", from_preset + ".toolsets",
                                              IsValidName, kToolset);
        policy.preset_tools =
            ParseModeMap(preset_slice, "tools", from_preset + ".tools", IsToolKey, kTool);
        policy.preset_trusted = preset_trusted;
        return std::make_shared<const Policy>(std::move(policy));
    }

    tools::PermissionAnswer Resolve(const tools::PermissionQuery& query) const override {
        static const Policy kDefault;
        const auto& policy =
            query.layer != nullptr ? *static_cast<const Policy*>(query.layer) : kDefault;
        const std::string key(query.permission_key);
        const std::string toolset = ToolsetOf(key);

        // The operator's words name where each rule is written; the model's
        // only what it governs (tools::model_rule_text).
        const std::string tool_subject = "`" + key + "`";
        const std::string toolset_subject = "the `" + toolset + "` toolset";
        // The operator's whole answer.
        tools::PermissionAnswer answer{
            policy.default_mode, tools::rule_text("sdk-tools default", key, policy.default_mode),
            tools::model_rule_text(tool_subject, policy.default_mode)};
        if (const auto* mode = Find(policy.operator_tools, key)) {
            answer = {*mode, tools::rule_text("plugins.d/sdk-tools.json", key, *mode),
                      tools::model_rule_text(tool_subject, *mode)};
        } else if (const auto* set_mode = Find(policy.operator_toolsets, toolset)) {
            answer = {*set_mode,
                      tools::rule_text("plugins.d/sdk-tools.json toolset", toolset, *set_mode),
                      tools::model_rule_text(toolset_subject, *set_mode)};
        }
        // The preset's answer, when it speaks.
        std::optional<tools::PermissionAnswer> preset;
        if (const auto* mode = Find(policy.preset_tools, key)) {
            preset = tools::PermissionAnswer{*mode, tools::rule_text("preset", key, *mode),
                                             tools::model_rule_text(tool_subject, *mode)};
        } else if (const auto* set_mode = Find(policy.preset_toolsets, toolset)) {
            preset = tools::PermissionAnswer{
                *set_mode, tools::rule_text("preset sdk-tools toolset", toolset, *set_mode),
                tools::model_rule_text(toolset_subject, *set_mode)};
        }
        // Deny < Ask < Allow: an untrusted preset only ever narrows.
        if (preset && (policy.preset_trusted || preset->mode < answer.mode)) {
            if (!policy.preset_trusted) preset->why = "project preset: " + preset->why;
            return *preset;
        }
        return answer;
    }

    std::string Describe(const void* layer) const override {
        if (layer == nullptr) return {};
        const auto& policy = *static_cast<const Policy*>(layer);
        std::string out = "default=" + std::string(tools::mode_name(policy.default_mode));
        const auto list = [&out](const ModeMap& rules, std::string_view prefix) {
            for (const auto& [name, mode] : Sorted(rules)) {
                out += " " + std::string(prefix) + name + "=" + std::string(tools::mode_name(mode));
            }
        };
        list(policy.operator_toolsets, "");
        list(policy.operator_tools, "");
        // An untrusted preset's rule the gate ignores everywhere it is
        // consulted -- it would widen the operator's answer each time -- is
        // said so, not listed as if it held.
        const auto widens = [&policy](PermissionMode own, PermissionMode mode) {
            return Fold(policy, own, &mode) != mode;
        };
        // A toolset rule is consulted for every tool of the toolset the
        // preset names no tool rule for: the operator answers those with
        // the toolset's answer, or with its own tool rule.
        const auto toolset_ignored = [&](const std::string& toolset, PermissionMode mode) {
            if (!widens(OperatorToolsetMode(policy, toolset), mode)) return false;
            for (const auto& [key, own] : policy.operator_tools) {
                if (ToolsetOf(key) == toolset && Find(policy.preset_tools, key) == nullptr &&
                    !widens(own, mode)) {
                    return false;
                }
            }
            return true;
        };
        const std::string preset_prefix = policy.preset_trusted ? "preset:" : "project-preset:";
        for (const auto& [name, mode] : Sorted(policy.preset_toolsets)) {
            out += " " + preset_prefix + name + "=" + std::string(tools::mode_name(mode));
            if (toolset_ignored(name, mode)) out += " (ignored: widens)";
        }
        for (const auto& [name, mode] : Sorted(policy.preset_tools)) {
            out += " " + preset_prefix + name + "=" + std::string(tools::mode_name(mode));
            if (widens(OperatorToolMode(policy, name), mode)) out += " (ignored: widens)";
        }
        return out;
    }

    // What holds for each name either layer rules on -- Resolve's answer,
    // not which layer gave it -- as tool globs the model calls.
    tools::ModelRules DescribeForModel(const void* layer) const override {
        if (layer == nullptr) return {};
        const auto& policy = *static_cast<const Policy*>(layer);
        const std::string prefix(kPrefix);
        tools::ModelRules out;
        out.entries.push_back({"`" + prefix + "*`", policy.default_mode, {}});
        std::set<std::string> toolsets;
        for (const auto& [name, mode] : policy.operator_toolsets) toolsets.insert(name);
        for (const auto& [name, mode] : policy.preset_toolsets) toolsets.insert(name);
        for (const auto& toolset : toolsets) {
            out.entries.push_back({"`" + prefix + toolset + "__*`",
                                   Fold(policy, OperatorToolsetMode(policy, toolset),
                                        Find(policy.preset_toolsets, toolset)),
                                   {}});
        }
        std::set<std::string> keys;
        for (const auto& [name, mode] : policy.operator_tools) keys.insert(name);
        for (const auto& [name, mode] : policy.preset_tools) keys.insert(name);
        for (const auto& key : keys) {
            // BuildLayer admits whole tool names only.
            const auto* preset = Find(policy.preset_tools, key);
            if (preset == nullptr) preset = Find(policy.preset_toolsets, ToolsetOf(key));
            out.entries.push_back(
                {"`" + key + "`", Fold(policy, OperatorToolMode(policy, key), preset), {}});
        }
        return out;
    }

    // A rule naming a toolset no client has ever served here (a typo, or a
    // client not yet run) governs nothing until one does. Only once the
    // hub's memory of served toolsets is whole (read from storage): without
    // it every rule would look unknown at a cold start. Malformed slices are
    // BuildLayer's to reject.
    std::vector<std::string> LintSlices(const nlohmann::json& operator_slice,
                                        const nlohmann::json& preset_slice) const override {
        std::vector<std::string> out;
        if (!known_toolsets_) return out;
        const auto known = known_toolsets_();
        if (!known) return out;
        const std::set<std::string> served(known->begin(), known->end());
        const auto unseen = [](const std::string& toolset) {
            return "toolset '" + toolset +
                   "', which no SDK client has served on this server yet (a typo? it is "
                   "remembered once a client serves it)";
        };
        // The operator's slice is linted once, on its own; a preset's alone.
        const nlohmann::json& slice = preset_slice.is_null() ? operator_slice : preset_slice;
        if (!slice.is_object()) return out;
        if (const auto it = slice.find("toolsets"); it != slice.end() && it->is_object()) {
            for (const auto& [name, mode] : it->items()) {
                (void)mode;
                if (IsComment(name) || !IsValidName(name) || served.count(name) != 0) continue;
                out.push_back("toolset rule '" + name + "' names " + unseen(name));
            }
        }
        if (const auto it = slice.find("tools"); it != slice.end() && it->is_object()) {
            for (const auto& [key, mode] : it->items()) {
                (void)mode;
                if (IsComment(key) || !IsToolKey(key)) continue;
                const std::string toolset = ToolsetOf(key);
                if (served.count(toolset) != 0) continue;
                out.push_back("tool rule '" + key + "' names " + unseen(toolset));
            }
        }
        return out;
    }

    nlohmann::json DescribeSlice() const override {
        return nlohmann::json{
            {"path", "permissions"},
            {"type", "json"},
            {"default", {{"default", std::string(tools::mode_name(kDefaultToolsetMode))}}},
            {"doc", "SDK tools: \"default\" for a toolset no rule names, \"toolsets\": "
                    "{<toolset>: mode}, \"tools\": {sdk__<toolset>__<tool>: mode}. A preset's "
                    "sdk-tools entry sets \"toolsets\" and \"tools\" in its permissions."},
            {"apply", "restart"}};
    }

private:
    KnownToolsetsFn known_toolsets_;
};

}  // namespace

std::shared_ptr<const tools::PermissionModel> MakePermissionModel(KnownToolsetsFn known_toolsets) {
    return std::make_shared<const SdkPermissionModel>(std::move(known_toolsets));
}

}  // namespace minimal::sdk_tools
