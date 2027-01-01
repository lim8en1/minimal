// project-context -- the project's own instructions file (AGENTS.md, else
// CLAUDE.md) in every session's context, first: a context contributor at
// priority 0, read once per session from its project_root (creation, resume,
// subagent spawn alike) and frozen with the session's context tail.
//
// Repository-authored text, so it loads only for a trusted project root
// (core.project_trust, the same gate as project presets/skills/commands), and
// describe_project_content names it in the trust prompt.
//
// Config (plugins.json `config`, every key optional):
//   {"files": ["AGENTS.md", "CLAUDE.md"], "max_bytes": 262144, "search_ancestors": false}
// Disabled, no instructions file is read.

#include "minimal/agent/context_contributor.hpp"
#include "minimal/common/plugin_config_label.hpp"
#include "minimal/common/plugin_config_schema.hpp"
#include "minimal/config/project_trust.hpp"
#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/service_registry.hpp"

#include "project_context.hpp"

#include <mutex>
#include <vector>

namespace {

// describe_project_content gets no registration context: it reads the
// settings the contributor was built with, so the trust prompt counts the
// file the contributor would actually load.
std::mutex g_settings_mu;
minimal::project_context::ProjectContextSettings g_settings;

}  // namespace

MINIMAL_PLUGIN_CONFIG_SCHEMA(
    minimal::common::PluginConfigLabel(minimal::common::kPluginConfigDirName, "project-context"),
    [](const nlohmann::json& config) {
        (void)minimal::project_context::ParseProjectContextSettings(config);
    })

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("project-context")

void minimal_plugin_register_context_contributors(
    minimal::agent::ContextContributorRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    auto settings = minimal::project_context::ParseProjectContextSettings(context.config);
    const minimal::config::ProjectTrustQuery* trust = nullptr;
    if (context.services != nullptr) {
        trust = static_cast<const minimal::config::ProjectTrustQuery*>(
            context.services->Find(minimal::config::kProjectTrustServiceName));
    }
    {
        std::lock_guard<std::mutex> lock(g_settings_mu);
        g_settings = settings;
    }
    registry.Register(
        minimal::project_context::MakeProjectContextContributor(std::move(settings), trust));
}

void minimal_plugin_describe_project_content(
    const std::filesystem::path& project_root,
    std::vector<minimal::config::ProjectContentCount>& out) {
    minimal::project_context::ProjectContextSettings settings;
    {
        std::lock_guard<std::mutex> lock(g_settings_mu);
        settings = g_settings;
    }
    if (const auto found = minimal::project_context::LoadProjectContext(project_root, settings)) {
        // With search_ancestors the file may sit above the project (a
        // ~/AGENTS.md): trusting the project loads it all the same, but it is
        // not the repository's own.
        if (found->relative_path.starts_with("../")) {
            out.push_back({"instructions file in a parent directory",
                           "instructions files in a parent directory", 1});
        } else {
            out.push_back({"instructions file", "instructions files", 1});
        }
    }
}

}  // extern "C"
