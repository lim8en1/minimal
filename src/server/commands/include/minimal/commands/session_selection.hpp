#pragma once

// The session's sticky agent-preset and model switch: the one path the wire's
// core verbs (ClientEvent SetAgentPreset / SetModel, what a client's picker
// applies) and commands-core's /agent and /model both run. Core owns it so a
// picker works whatever command plugins are loaded; a command that switches
// is a different way to reach the same switch, not a second implementation.
//
// WORKER-THREAD ONLY, as every SessionControl mutation: the caller runs at a
// turn boundary (a queued work item or a mutating command).
//
// The answer is a CommandResult because that is what the caller sends either
// way: the command returns it, and the session answers the wire verb's
// request_id with it. The wording is operator-facing and names no command.

#include <optional>
#include <string>

#include "minimal/agent/preset_extensions.hpp"
#include "minimal/commands/command.hpp"
#include "minimal/commands/command_context.hpp"
#include "minimal/common/model_ref.hpp"

namespace minimal::commands {

// Re-resolves `name` for the session's project and applies it. The session's
// model is kept: its own choice when it has one, else the model it runs now --
// a preset's own `model:` applies only to a child session. Unknown names, and
// a switch the session could not apply, are errors and change nothing.
CommandResult SelectAgentPreset(SessionControl& session, const agent::PresetCatalog& presets,
                                const std::string& name);

// Switches the session to `ref` and records it as the session's own choice,
// so a later agent switch keeps it. nullopt: back to the default model -- the
// choice is cleared, so the session follows the default from then on. A ref
// that does not resolve (or no default to go back to) is an error and changes
// nothing.
CommandResult SelectModel(SessionControl& session, const agent::PresetCatalog& presets,
                          const std::optional<common::ModelRef>& ref);

}  // namespace minimal::commands
