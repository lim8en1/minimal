#include <algorithm>

#include "minimal/common/clock.hpp"
#include "minimal/common/config_reader.hpp"
#include "minimal/common/plugin_config_label.hpp"
#include "sdk_tools.hpp"

namespace minimal::sdk_tools {

bool IsValidName(std::string_view name) {
    if (name.empty() || name.back() == '_' || name.find(kSeparator) != std::string_view::npos) {
        return false;
    }
    // What every provider accepts in a function name (with the prefix and
    // separator, which use the same alphabet).
    return std::all_of(name.begin(), name.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '_' || c == '-';
    });
}

std::string Group(std::string_view toolset) {
    std::string out(kPrefix);
    out.append(toolset);
    out.append(kSeparator);
    return out;
}

std::string ToolName(std::string_view toolset, std::string_view tool) {
    std::string out = Group(toolset);
    out.append(tool);
    return out;
}

bool FitsAToolName(std::string_view toolset) {
    return Group(toolset).size() < kMaxToolNameBytes;
}

std::string ToolsetOf(std::string_view tool_name) {
    // No longer than a published tool name can be.
    if (tool_name.size() > kMaxToolNameBytes) return {};
    if (tool_name.substr(0, kPrefix.size()) != kPrefix) return {};
    const auto rest = tool_name.substr(kPrefix.size());
    const auto separator = rest.find(kSeparator);
    if (separator == std::string_view::npos || separator == 0) return {};
    // A full tool name: a group name ("sdk__calc__") or one with a second
    // separator is none.
    const auto toolset = rest.substr(0, separator);
    if (!IsValidName(toolset) || !IsValidName(rest.substr(separator + kSeparator.size()))) {
        return {};
    }
    return std::string(toolset);
}

Settings ParseSettings(const nlohmann::json& config) {
    Settings settings;
    constexpr std::int64_t kMaxMs = common::kMaxDeadline.count();
    config::Reader reader(config,
                          common::PluginConfigLabel(common::kPluginConfigDirName, kPluginName));
    reader.Describe("call_timeout_ms",
                    {"Bound on one SDK tool call: how long a call waits for the client."});
    reader.Describe("bind_wait_ms",
                    {"How long a call from an unbound session waits for its client to bind it "
                     "when several clients serve the toolset."});
    settings.call_timeout = std::chrono::milliseconds(
        reader.Int("call_timeout_ms", settings.call_timeout.count(), 1, kMaxMs));
    settings.bind_wait = std::chrono::milliseconds(
        reader.Int("bind_wait_ms", settings.bind_wait.count(), 0, kMaxMs));
    reader.Finish();
    return settings;
}

}  // namespace minimal::sdk_tools
