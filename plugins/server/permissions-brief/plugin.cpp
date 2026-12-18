// permissions-brief -- an allow-only session (every `minimal -p` run) is told
// its permission rules up front, as a section of its system context: one line
// per offered tool, ask counted as deny, and how shell commands are matched
// where a shell tool is offered. Rendered once per session (creation, resume,
// subagent spawn) and frozen with the session's context. No config.
// Disabled, no section is added.

#include "minimal/agent/context_contributor.hpp"
#include "minimal/plugins/plugin_abi.h"

#include "permissions_brief.hpp"

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("permissions-brief")

void minimal_plugin_register_context_contributors(
    minimal::agent::ContextContributorRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    (void)context;
    registry.Register(minimal::permissions_brief::MakePermissionsBriefContributor());
}

}  // extern "C"
