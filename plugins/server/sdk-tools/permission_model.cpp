// The permission model for sdk__ tools.
//
// Operator slice (plugins.d/sdk-tools.json "permissions"):
//   {"default": mode, "toolsets": {<toolset>: mode}, "tools": {sdk__<t>__<tool>: mode}}
// Preset slice (a preset's `plugins: - sdk-tools: {...}` entry):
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
#include <unordered_map>

#include "permission.hpp"
#include "sdk_tools.hpp"

namespace minimal::sdk_tools {

namespace {

using tools::PermissionMode;
using ModeMap = std::unordered_map<std::string, PermissionMode>;

PermissionMode ParseMode(const nlohmann::json& value, const std::string& where) {
    if (value.is_string()) {
        if (auto mode = tools::mode_from_name(value.get<std::string>())) return *mode;
    }
    throw std::runtime_error(where + " must be \"allow\", \"ask\" or \"deny\"");
}

void RequireKnownKeys(const nlohmann::json& slice, std::initializer_list<std::string_view> known,
                      const std::string& where) {
    if (slice.is_null()) return;
    if (!slice.is_object()) throw std::runtime_error(where + " must be an object");
    for (const auto& [key, value] : slice.items()) {
        (void)value;
        if (key.rfind("//", 0) == 0) continue;
        if (std::find(known.begin(), known.end(), key) == known.end()) {
            throw std::runtime_error(where + ": unknown key '" + key + "'");
        }
    }
}

// A "tools" key the gate can match: one whole sdk__<toolset>__<tool> name.
// Resolve compares keys exactly, so a glob or a typo would govern nothing
// while the permissions brief still showed it to the model as a rule.
bool IsToolKey(std::string_view key) {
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
        if (name.rfind("//", 0) == 0) continue;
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

class SdkPermissionModel final : public tools::PermissionModel {
public:
    bool Claims(std::string_view permission_key) const override {
        return !ToolsetOf(permission_key).empty();
    }

    tools::PermissionLayer BuildLayer(const nlohmann::json& operator_slice,
                                      const nlohmann::json& preset_slice,
                                      bool preset_trusted) const override {
        RequireKnownKeys(operator_slice, {"default", "toolsets", "tools"},
                         "plugins.d/sdk-tools.json: permissions");
        RequireKnownKeys(preset_slice, {"toolsets", "tools"}, "plugins: sdk-tools");
        Policy policy;
        if (operator_slice.is_object() && operator_slice.contains("default")) {
            policy.default_mode = ParseMode(operator_slice.at("default"), "sdk-tools default");
        }
        constexpr const char* kToolset = "a toolset name";
        constexpr const char* kTool = "an sdk__<toolset>__<tool> name";
        policy.operator_toolsets =
            ParseModeMap(operator_slice, "toolsets", "sdk-tools toolsets", IsValidName, kToolset);
        policy.operator_tools =
            ParseModeMap(operator_slice, "tools", "sdk-tools tools", IsToolKey, kTool);
        policy.preset_toolsets =
            ParseModeMap(preset_slice, "toolsets", "sdk-tools toolsets", IsValidName, kToolset);
        policy.preset_tools = ParseModeMap(preset_slice, "tools", "sdk-tools tools", IsToolKey, kTool);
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
            for (const auto& [name, mode] : rules) {
                out += " " + std::string(prefix) + name + "=" + std::string(tools::mode_name(mode));
            }
        };
        list(policy.operator_toolsets, "");
        list(policy.operator_tools, "");
        list(policy.preset_toolsets, policy.preset_trusted ? "preset:" : "project-preset:");
        list(policy.preset_tools, policy.preset_trusted ? "preset:" : "project-preset:");
        return out;
    }

    // What holds for each name either layer rules on -- Resolve's answer,
    // not which layer gave it -- as tool globs the model calls.
    tools::ModelRules DescribeForModel(const void* layer) const override {
        if (layer == nullptr) return {};
        const auto& policy = *static_cast<const Policy*>(layer);
        const auto fold = [&policy](PermissionMode own, const PermissionMode* preset) {
            return preset != nullptr && (policy.preset_trusted || *preset < own) ? *preset : own;
        };
        const std::string prefix(kPrefix);
        tools::ModelRules out;
        out.entries.push_back({"`" + prefix + "*`", policy.default_mode, {}});
        std::set<std::string> toolsets;
        for (const auto& [name, mode] : policy.operator_toolsets) toolsets.insert(name);
        for (const auto& [name, mode] : policy.preset_toolsets) toolsets.insert(name);
        for (const auto& toolset : toolsets) {
            const auto* own = Find(policy.operator_toolsets, toolset);
            out.entries.push_back({"`" + prefix + toolset + "__*`",
                                   fold(own != nullptr ? *own : policy.default_mode,
                                        Find(policy.preset_toolsets, toolset)),
                                   {}});
        }
        std::set<std::string> keys;
        for (const auto& [name, mode] : policy.operator_tools) keys.insert(name);
        for (const auto& [name, mode] : policy.preset_tools) keys.insert(name);
        for (const auto& key : keys) {
            // BuildLayer admits whole tool names only.
            const std::string toolset = ToolsetOf(key);
            const auto* own = Find(policy.operator_tools, key);
            if (own == nullptr) own = Find(policy.operator_toolsets, toolset);
            const auto* preset = Find(policy.preset_tools, key);
            if (preset == nullptr) preset = Find(policy.preset_toolsets, toolset);
            out.entries.push_back(
                {"`" + key + "`", fold(own != nullptr ? *own : policy.default_mode, preset), {}});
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
                    "`plugins:` entry sets \"toolsets\" and \"tools\"."},
            {"apply", "restart"}};
    }
};

}  // namespace

std::shared_ptr<const tools::PermissionModel> MakePermissionModel() {
    return std::make_shared<const SdkPermissionModel>();
}

}  // namespace minimal::sdk_tools
