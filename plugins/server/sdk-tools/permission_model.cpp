// The permission model for sdk__ tools.
//
// Operator slice (plugins.d/sdk-tools.json "permissions"):
//   {"default": mode, "toolsets": {<toolset>: mode}, "tools": {sdk__<t>__<tool>: mode}}
// Preset slice (a preset's `plugins: - sdk-tools: {...}` entry):
//   {"toolsets": {<toolset>: mode}, "tools": {sdk__<t>__<tool>: mode}}
// The most specific rule wins: tool, then toolset, then default. A preset's
// rule replaces the operator's for the same key when the preset is trusted,
// and may only narrow it otherwise. Defaults: permission.hpp.

#include <initializer_list>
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

ModeMap ParseModeMap(const nlohmann::json& slice, const char* key, const std::string& where) {
    ModeMap out;
    if (!slice.is_object() || !slice.contains(key)) return out;
    const auto& value = slice.at(key);
    if (!value.is_object()) throw std::runtime_error(where + " must be a map of {name: mode}");
    for (const auto& [name, mode] : value.items()) {
        out[name] = ParseMode(mode, where + " '" + name + "'");
    }
    return out;
}

struct Policy {
    PermissionMode default_mode = kDefaultToolsetMode;
    ModeMap toolsets;
    ModeMap tools;
};

void Overlay(ModeMap& base, const ModeMap& preset, bool trusted) {
    for (const auto& [key, mode] : preset) {
        const auto it = base.find(key);
        base[key] = trusted || it == base.end() ? mode : tools::most_restrictive(mode, it->second);
    }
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
        policy.toolsets = ParseModeMap(operator_slice, "toolsets", "sdk-tools toolsets");
        policy.tools = ParseModeMap(operator_slice, "tools", "sdk-tools tools");
        Overlay(policy.toolsets, ParseModeMap(preset_slice, "toolsets", "sdk-tools toolsets"),
                preset_trusted);
        Overlay(policy.tools, ParseModeMap(preset_slice, "tools", "sdk-tools tools"),
                preset_trusted);
        return std::make_shared<const Policy>(std::move(policy));
    }

    tools::PermissionAnswer Resolve(const tools::PermissionQuery& query) const override {
        static const Policy kDefault;
        const auto& policy =
            query.layer != nullptr ? *static_cast<const Policy*>(query.layer) : kDefault;
        const std::string key(query.permission_key);
        tools::PermissionAnswer answer;
        if (const auto tool = policy.tools.find(key); tool != policy.tools.end()) {
            answer.mode = tool->second;
            answer.why = "sdk-tools tool " + key + "=" + std::string(tools::mode_name(answer.mode));
            return answer;
        }
        const std::string toolset = ToolsetOf(key);
        if (const auto rule = policy.toolsets.find(toolset); rule != policy.toolsets.end()) {
            answer.mode = rule->second;
            answer.why =
                "sdk-tools toolset " + toolset + "=" + std::string(tools::mode_name(answer.mode));
            return answer;
        }
        answer.mode = policy.default_mode;
        answer.why = "sdk-tools default=" + std::string(tools::mode_name(answer.mode));
        return answer;
    }

    std::string Describe(const void* layer) const override {
        if (layer == nullptr) return {};
        const auto& policy = *static_cast<const Policy*>(layer);
        std::string out = "default=" + std::string(tools::mode_name(policy.default_mode));
        for (const auto& [name, mode] : policy.toolsets) {
            out += " " + name + "=" + std::string(tools::mode_name(mode));
        }
        for (const auto& [name, mode] : policy.tools) {
            out += " " + name + "=" + std::string(tools::mode_name(mode));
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
