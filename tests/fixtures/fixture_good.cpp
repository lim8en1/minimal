// A well-formed plugin: correct ABI tag, registers one tool and one provider kind.
#include "minimal/agent/context_contributor.hpp"
#include "minimal/agent/mention_resolver.hpp"
#include "minimal/common/config_reader.hpp"
#include "minimal/common/plugin_config_label.hpp"
#include "minimal/common/plugin_config_schema.hpp"
#include "minimal/llm/model_catalog.hpp"
#include "minimal/llm/provider.hpp"
#include "minimal/llm/provider_factory_registry.hpp"
#include "minimal/llm/variant_params.hpp"
#include "minimal/plugins/plugin_abi.h"
#include "minimal/tools/tool.hpp"
#include "minimal/tools/tool_registry.hpp"

// The module's stem, which names its plugins.d file: this source is also
// built as fixture-user (tests/fixtures/CMakeLists.txt).
#ifndef FIXTURE_GOOD_STEM
#define FIXTURE_GOOD_STEM "fixture-good"
#endif

namespace {

// Its one setting, read strictly: a plugin that reads its plugins.d file
// declares a schema, or the loader refuses every key in it.
std::string ParseEcho(const nlohmann::json& config) {
    minimal::config::Reader reader(
        config, minimal::common::PluginConfigLabel(minimal::common::kPluginConfigDirName,
                                                   FIXTURE_GOOD_STEM));
    std::string echo = reader.String("echo_value", "fixture ok");
    reader.Finish();
    return echo;
}

class FixtureContributor : public minimal::agent::ContextContributor {
public:
    std::optional<minimal::agent::ContextSection> Contribute(
        const minimal::agent::ContextRequest&) override {
        return minimal::agent::ContextSection{"Fixture", "fixture context", ""};
    }
};

class FixtureTool : public minimal::tools::Tool {
public:
    explicit FixtureTool(std::string echo) : echo_(std::move(echo)) {
        spec_.name = "fixture_tool";
        spec_.definition.name = spec_.name;
        spec_.definition.description = "a tool contributed by a test fixture plugin";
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

class FixtureProvider : public minimal::llm::LlmProvider {
public:
    minimal::llm::ChatResponse Complete(const minimal::llm::ChatRequest&) override { return {}; }
    minimal::llm::ChatResponse StreamComplete(const minimal::llm::ChatRequest&,
                                              const minimal::llm::StreamEventSink&) override {
        return {};
    }
};

class FixtureResolver : public minimal::agent::MentionResolver {
public:
    std::vector<std::string> Suggest(std::string_view, const std::filesystem::path&,
                                     int) const override {
        return {"fixture-resolved"};
    }
};

// Track N: the plugin also registers a model catalog under the SAME kind
// string, so the loader tests can observe the seam through a real dlopen.
class FixtureCatalog : public minimal::llm::ModelCatalog {
public:
    std::vector<minimal::llm::DiscoveredModel> List(
        const minimal::llm::ProviderConfig&) const override {
        return {{"fixture-model", 4321, nlohmann::json::object(), std::nullopt}};
    }
};

// The variant-params relocation seam (ARCHITECTURE.md, "Core vs. plugin
// surface"): the plugin also registers one under the SAME kind string, so
// the loader tests can observe this seam through a real dlopen too.
class FixtureVariantParams : public minimal::llm::VariantParamsProvider {
public:
    std::optional<std::pair<nlohmann::json, bool>> DeriveParameters(
        const std::string& effort_word, std::optional<int>, const nlohmann::json&,
        const minimal::llm::ProviderConfig&) const override {
        return std::pair{nlohmann::json{{"fixture_effort", effort_word}}, false};
    }
};

}  // namespace

MINIMAL_PLUGIN_CONFIG_SCHEMA(
    minimal::common::PluginConfigLabel(minimal::common::kPluginConfigDirName, FIXTURE_GOOD_STEM),
    [](const nlohmann::json& config) { (void)ParseEcho(config); })

extern "C" {
const char* minimal_plugin_abi_tag() { return minimal::common::AbiTag(); }
const char* minimal_plugin_name() { return "fixture-good"; }
const char* minimal_plugin_version() { return "1.0.0"; }

void minimal_plugin_register_tools(
    minimal::tools::ToolRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    // The plugin's own config slice, echoed back through the tool so the
    // loader tests can observe per-plugin config delivery through a real
    // dlopen -- including that a context carries ONLY this plugin's slice.
    registry.Register(std::make_unique<FixtureTool>(ParseEcho(context.config)));
}
void minimal_plugin_register_provider_factories(
    minimal::llm::ProviderFactoryRegistry& registry,
    const minimal::plugins::PluginRegistrationContext&) {
    registry.Register("fixture", [](const minimal::llm::ProviderConfig&) {
        return std::make_unique<FixtureProvider>();
    });
}
void minimal_plugin_register_mention_resolver(
    minimal::agent::MentionResolverRegistry& registry,
    const minimal::plugins::PluginRegistrationContext&) {
    registry.TrySetOverride(std::make_shared<FixtureResolver>());
}
void minimal_plugin_register_context_contributors(
    minimal::agent::ContextContributorRegistry& registry,
    const minimal::plugins::PluginRegistrationContext&) {
    registry.Register(std::make_shared<FixtureContributor>());
}
void minimal_plugin_register_model_catalogs(
    minimal::llm::ModelCatalogRegistry& registry,
    const minimal::plugins::PluginRegistrationContext&) {
    registry.Register("fixture", std::make_shared<FixtureCatalog>());
}
void minimal_plugin_register_variant_params(
    minimal::llm::VariantParamsRegistry& registry,
    const minimal::plugins::PluginRegistrationContext&) {
    registry.Register("fixture", std::make_shared<FixtureVariantParams>());
}
}
