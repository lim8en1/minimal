#include "subagents_config.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

#include "minimal/common/config_reader.hpp"
#include "minimal/common/plugin_config_label.hpp"

namespace minimal::subagents {

SubagentsConfig ParseSubagentsConfig(const nlohmann::json& config) {
    SubagentsConfig out;
    config::Reader reader(config,
                          common::PluginConfigLabel(common::kPluginConfigDirName, kPluginName));
    reader.Describe("max_concurrent",
                    {"How many children one session may have running at once.",
                     config::ApplyPolicy::kLive});
    reader.Describe("max_depth",
                    {"How deep children may nest: 1 = a subagent spawns nothing; deeper "
                     "children stay bounded by every session above them.",
                     config::ApplyPolicy::kLive});
    reader.Describe("max_per_run",
                    {"How many children may run at once under one top-level session, "
                     "enforced once max_depth is above 1.",
                     config::ApplyPolicy::kLive});
    reader.Describe("default_model",
                    {.doc = "<provider>/<model> for a child whose spawn names no model, whose "
                            "parent chose none with /subagent-model, and whose preset declares "
                            "none; empty = the parent's model then.",
                     .apply = config::ApplyPolicy::kLive,
                     .format = config::FieldFormat::kModelRef,
                     .empty_label = "the parent's model"});
    constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
    out.max_concurrent = reader.Int("max_concurrent", out.max_concurrent, 1, kMax);
    out.max_depth = reader.Int("max_depth", out.max_depth, 1, kMax);
    out.max_per_run = reader.Int("max_per_run", out.max_per_run, 1, kMax);
    const std::string model = reader.String("default_model", "");
    if (!model.empty()) {
        out.default_model = common::SplitModelRef(model);
        if (!out.default_model) {
            reader.Fail("default_model", "must be <provider>/<model>, got \"" + model + "\"");
        }
    }
    reader.Finish();
    return out;
}

std::optional<std::vector<std::string>> AllowedOfSlice(const nlohmann::json* slice) {
    if (slice == nullptr || slice->is_null()) return std::nullopt;
    if (!slice->is_object()) {
        throw std::invalid_argument("tool_config.subagents must be a map");
    }
    std::optional<std::vector<std::string>> allowed;
    for (const auto& [key, value] : slice->items()) {
        if (config::IsCommentKey(key)) continue;  // "//" notes, as in every config
        if (key != "allowed") {
            throw std::invalid_argument("tool_config.subagents: unknown key '" + key +
                                        "' (want allowed)");
        }
        if (!value.is_array()) {
            throw std::invalid_argument(
                "tool_config.subagents.allowed must be a list of preset names");
        }
        std::vector<std::string> list;
        for (const auto& item : value) {
            if (!item.is_string() || item.get_ref<const std::string&>().empty()) {
                throw std::invalid_argument(
                    "tool_config.subagents.allowed has an entry that is not a preset name");
            }
            list.push_back(item.get<std::string>());
        }
        // "*" is no restriction; an explicit EMPTY list stays empty -- no
        // spawns at all, and the tool is not offered.
        if (std::find(list.begin(), list.end(), "*") == list.end()) allowed = std::move(list);
    }
    return allowed;
}

std::optional<std::vector<std::string>> AllowedOf(const nlohmann::json& tool_config) {
    if (!tool_config.is_object()) return std::nullopt;
    const auto it = tool_config.find(kConfigNamespace);
    return it == tool_config.end() ? std::nullopt : AllowedOfSlice(&it.value());
}

}  // namespace minimal::subagents
