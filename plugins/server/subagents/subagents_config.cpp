#include "subagents_config.hpp"

#include <limits>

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

}  // namespace minimal::subagents
