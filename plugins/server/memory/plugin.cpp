// memory -- facts and workflows the model saves for later sessions, kept as
// markdown files under one token budget (memory_files.hpp). Everything saved
// is in every session's context -- pinned facts in full, the rest as one
// line -- so recall never depends on the model thinking to look.
//
//   register_tools                memory_save, memory_read, memory_forget, and
//                                 the entries' directories as read roots
//   register_commands             /memory (opens the memory view)
//   register_context_contributors the Memory section
//   register_preset_extensions    a preset's scopes, bound from its options
//                                 (memory_scopes.hpp), and each tool's
//                                 definition for them
//   register_services             "memory.endpoint" for the memory-view client plugin,
//                                 and "memory.learned_visibility" for the skills plugin
//   describe_project_content      a project's saved facts, for the trust prompt
//
// Learned skills are SKILL.md files the skills plugin loads; that plugin's
// `@learned` access selector is what lets them through.

#include <memory>
#include <mutex>
#include <string>

#include "memory_runtime.hpp"
#include "memory_scopes.hpp"

#include "minimal/agent/context_contributor.hpp"
#include "minimal/agent/preset_extensions.hpp"
#include "minimal/commands/command_registry.hpp"
#include "minimal/common/config_paths.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/plugin_config_label.hpp"
#include "minimal/common/plugin_config_schema.hpp"
#include "minimal/config/project_trust.hpp"
#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/plugin_endpoint.hpp"
#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/tool_registry.hpp"

#include "minimal/ext/skills/learned_visibility.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "permission.hpp"

namespace {

// One runtime per process, built by whichever registration hook runs first.
// Registration is single-threaded; the mutex only makes that assumption cheap
// to keep. A failed build is remembered, so it is attempted and reported once.
std::mutex g_runtime_mu;
bool g_built = false;
std::shared_ptr<minimal::memory::MemoryRuntime> g_runtime;
std::string g_error;
// Process lifetime: the service registry hands out a raw pointer.
std::unique_ptr<minimal::plugins::PluginEndpoint> g_endpoint;
std::shared_ptr<minimal::skills::LearnedVisibility> g_learned_visibility;

std::shared_ptr<minimal::memory::MemoryRuntime> Runtime(
    const minimal::plugins::PluginRegistrationContext& context) {
    std::lock_guard<std::mutex> lock(g_runtime_mu);
    if (g_built) return g_runtime;
    g_built = true;
    try {
        auto runtime = std::make_shared<minimal::memory::MemoryRuntime>();
        runtime->live = std::make_shared<minimal::common::LiveValue<minimal::memory::MemorySettings>>(
            minimal::memory::ParseMemorySettings(context.config));
        runtime->config_dir = minimal::common::ConfigDir();
        if (context.services != nullptr) {
            if (void* trust = context.services->Find(minimal::config::kProjectTrustServiceName)) {
                runtime->trust = static_cast<const minimal::config::ProjectTrustQuery*>(trust);
            }
        }
        runtime->services = context.services;
        g_runtime = std::move(runtime);
    } catch (const std::exception& error) {
        g_error = error.what();
        minimal::common::DefaultLogger().warn("memory: disabled for this run: {}", g_error);
    }
    return g_runtime;
}

}  // namespace

MINIMAL_PLUGIN_CONFIG_SCHEMA(
    minimal::common::PluginConfigLabel(minimal::common::kPluginConfigDirName, "memory"),
    [](const nlohmann::json& config) { (void)minimal::memory::ParseMemorySettings(config); })

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS(minimal::memory::kPluginName)

// Every field is read per use, so swapping the parsed struct is enough.
bool minimal_plugin_reconfigure(const nlohmann::json& config, std::string& error) {
    std::shared_ptr<minimal::memory::MemoryRuntime> runtime;
    {
        std::lock_guard<std::mutex> lock(g_runtime_mu);
        runtime = g_runtime;
    }
    if (runtime == nullptr) {
        error = g_error.empty() ? "memory is not running" : "memory is disabled: " + g_error;
        return false;
    }
    try {
        runtime->live->Set(minimal::memory::ParseMemorySettings(config));
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}

void minimal_plugin_register_tools(minimal::tools::ToolRegistry& registry,
                                   const minimal::plugins::PluginRegistrationContext& context) {
    auto runtime = Runtime(context);
    if (runtime == nullptr) return;
    registry.Register(minimal::memory::MakeMemorySaveTool(runtime));
    registry.Register(minimal::memory::MakeMemoryReadTool(runtime));
    registry.Register(minimal::memory::MakeMemoryForgetTool(runtime));
    // Where entries are read from, as read roots: a saved entry's file is
    // the model's own memory, not a reach outside the project. Per project,
    // not per preset (the registry asks by root alone): a scope a preset
    // turns off stays readable by path, which only a file tool can do.
    registry.AddReadRoots([runtime](const std::filesystem::path& project_root) {
        return minimal::memory::ReadRoots(runtime->LocationsFor(project_root));
    });
}

void minimal_plugin_register_commands(minimal::commands::CommandRegistry& registry,
                                      const minimal::plugins::PluginRegistrationContext& context) {
    auto runtime = Runtime(context);
    if (runtime == nullptr) {
        registry.Register(minimal::memory::MakeMemoryUnavailableCommand(g_error));
        return;
    }
    registry.Register(minimal::memory::MakeMemoryCommand(runtime));
}

void minimal_plugin_register_context_contributors(
    minimal::agent::ContextContributorRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    auto runtime = Runtime(context);
    if (runtime == nullptr) return;
    registry.Register(minimal::memory::MakeMemorySectionContributor(runtime));
}

// A preset's scopes, bound once from its options for this plugin (malformed
// ones fail the preset), shape each tool's `scope` enum, and withhold a tool
// no scope is left for.
void minimal_plugin_register_preset_extensions(
    minimal::agent::PresetExtensionRegistry& extensions,
    const minimal::plugins::PluginRegistrationContext& context) {
    if (Runtime(context) == nullptr) return;
    extensions.SetStateBinder(minimal::memory::MakeScopesBinder());
    extensions.AddDefinitionBuilder(
        minimal::memory::kMemorySaveToolName,
        minimal::memory::MakeScopedDefinitionBuilder(&minimal::memory::MemorySaveDefinition));
    extensions.AddDefinitionBuilder(
        minimal::memory::kMemoryReadToolName,
        minimal::memory::MakeScopedDefinitionBuilder(&minimal::memory::MemoryReadDefinition));
    extensions.AddDefinitionBuilder(
        minimal::memory::kMemoryForgetToolName,
        minimal::memory::MakeScopedDefinitionBuilder(&minimal::memory::MemoryForgetDefinition));
}

void minimal_plugin_register_services(minimal::plugins::ServiceRegistry& registry,
                                      const minimal::plugins::PluginRegistrationContext& context) {
    auto runtime = Runtime(context);
    if (runtime == nullptr) return;
    g_endpoint = minimal::memory::MakeMemoryEndpoint(runtime);
    registry.Provide(minimal::plugins::PluginEndpointServiceName("memory"), g_endpoint.get());
    // The skills plugin lists and loads a learned skill only where the
    // preset reads its scope (minimal/ext/skills/learned_visibility.hpp).
    g_learned_visibility = minimal::memory::MakeLearnedVisibility(runtime);
    registry.Provide(std::string(minimal::skills::kLearnedVisibilityServiceName),
                     static_cast<minimal::skills::LearnedVisibility*>(g_learned_visibility.get()));
}

void minimal_plugin_describe_project_content(
    const std::filesystem::path& project_root,
    std::vector<minimal::config::ProjectContentCount>& out) {
    // Facts only: a learned skill is a SKILL.md the skills plugin already
    // counts as a skill, and counting it here too would list it twice.
    // Counted, not read: the hook runs before the project is trusted.
    const std::size_t facts =
        minimal::memory::CountProjectEntries(minimal::memory::WorktreeRoot(project_root));
    out.push_back({"saved fact", "saved facts", facts});
}

// The permissions of this plugin's tools (permission.hpp).
void minimal_plugin_register_permission_models(
    minimal::tools::PermissionModelRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    // A config memory refuses disables the plugin (Runtime), and then it has
    // no tools to govern.
    if (Runtime(context) == nullptr) return;
    registry.RegisterSpec(minimal::memory::MakePermissionSpec());
}

}  // extern "C"
