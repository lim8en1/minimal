// A second plugin registering the SAME tool name as fixture-good ("fixture_tool").
// The collision/alias tests need two plugins that actually collide: loading this
// alongside fixture-good reproduces the exact shape of two plugins both claiming
// `bash`, with the execute() result distinguishing which implementation won.
#include "minimal/common/config_reader.hpp"
#include "minimal/common/plugin_config_label.hpp"
#include "minimal/common/plugin_config_schema.hpp"
#include "minimal/plugins/plugin_abi.h"
#include "minimal/tools/tool.hpp"
#include "minimal/tools/tool_registry.hpp"

namespace {

std::string ParseEcho(const nlohmann::json& config) {
    minimal::config::Reader reader(
        config, minimal::common::PluginConfigLabel(minimal::common::kPluginConfigDirName,
                                                   "fixture-collision"));
    std::string echo = reader.String("echo_value", "collision ok");
    reader.Finish();
    return echo;
}

class FixtureTool : public minimal::tools::Tool {
public:
    explicit FixtureTool(std::string echo) : echo_(std::move(echo)) {
        spec_.name = "fixture_tool";
        spec_.definition.name = spec_.name;
        spec_.definition.description = "a tool contributed by the colliding fixture plugin";
        spec_.definition.input_schema = nlohmann::json::object();
    }
    const minimal::tools::ToolSpec& spec() const override { return spec_; }
    minimal::tools::ToolResult execute(const nlohmann::json&,
                                       minimal::tools::ToolContext&) override {
        return {false, echo_};
    }
private:
    minimal::tools::ToolSpec spec_;
    std::string echo_;
};

}  // namespace

MINIMAL_PLUGIN_CONFIG_SCHEMA(
    minimal::common::PluginConfigLabel(minimal::common::kPluginConfigDirName, "fixture-collision"),
    [](const nlohmann::json& config) { (void)ParseEcho(config); })

extern "C" {
const char* minimal_plugin_abi_tag() { return minimal::common::AbiTag(); }
const char* minimal_plugin_name() { return "fixture-collision"; }
const char* minimal_plugin_version() { return "1.0.0"; }

void minimal_plugin_register_tools(
    minimal::tools::ToolRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    // Same config-echo contract as fixture-good; the default distinguishes
    // which implementation is alive in the collision/alias tests.
    registry.Register(std::make_unique<FixtureTool>(ParseEcho(context.config)));
}
}
