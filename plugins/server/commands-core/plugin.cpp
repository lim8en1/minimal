// commands-core -- the built-in /-commands, as one plugin.
//
// Deliberately does NOT include /restart-shell: it resets tools-bash's
// per-session state, so it belongs to tools-bash. (The state is reachable from
// outside now via the BashSessionStateService, but reachability is about
// services; command placement is about ownership.)

#include "core_commands.hpp"

#include "minimal/commands/command_registry.hpp"
#include "minimal/common/abi_tag.hpp"
#include "minimal/plugins/plugin_abi.h"

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("commands-core")

void minimal_plugin_register_commands(
    minimal::commands::CommandRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    // The services pointer, not a lookup: /secret import finds the importers
    // when it runs, so a plugin loading after this one still provides one.
    for (auto& command : minimal::commands_core::MakeCoreCommands(context.services)) {
        registry.Register(std::move(command));
    }
    // Last, and holding a reference to the registry: /help lists what is
    // registered when it RUNS, so a plugin loading after this one still appears.
    registry.Register(minimal::commands_core::MakeHelpCommand(registry));
}

}  // extern "C"
